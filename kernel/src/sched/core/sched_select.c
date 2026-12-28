#include "sched_internal.h"

#define SCHED_STEAL_SAMPLE_WIDTH 4U
#define SCHED_STEAL_EMPTY_MIN_MS 1U
#define SCHED_STEAL_EMPTY_MAX_MS 8U
#define SCHED_STEAL_CAND_MIN_MS 1U
#define SCHED_STEAL_CAND_MAX_MS 4U
#define SCHED_SMT_MOVE_MS 4U
uint32_t sched_steal_overload_seq __attribute__((aligned(64))) = 0;

static inline void sched_steal_arm_backoff(struct cpu_info *cpu,
                                           uint64_t now_ms, uint32_t min_ms,
                                           uint32_t max_ms) {
  uint32_t next_bo = cpu->steal_backoff_ms ? cpu->steal_backoff_ms * 2U : min_ms;
  if (next_bo < min_ms)
    next_bo = min_ms;
  if (next_bo > max_ms)
    next_bo = max_ms;
  cpu->steal_backoff_ms = next_bo;
  cpu->steal_next_ms = now_ms + next_bo;
}

/* True when t must leave cpu because its affinity mask excludes it and an
 * allowed CPU can take it. A thread holding a priority-ceiling kernel lock or
 * queued on the deadline tree is never evicted: the drain below cannot move
 * either, so setting it aside would strand it. The common case costs one
 * load and a bit test; the online scan only runs for an excluded thread. */
bool sched_affinity_must_evict(struct thread *t, struct cpu_info *cpu) {
  uint64_t aff = __atomic_load_n(&t->cpu_affinity, __ATOMIC_RELAXED);
  bool smt = t == cpu->smt_move_thread; /* see sched_smt_move_due() */
  if (__builtin_expect(!smt && (!aff || cpu->cpu_id >= 64 ||
                                (aff & (1ULL << cpu->cpu_id))), 1))
    return false;
  if (t->is_idle || t->deadline_queued ||
      sched_pol_se_critical_depth(&t->se) > 0)
    return false;
  if (smt)
    return true;
  uint32_t count = cpu_get_count();
  for (uint32_t i = 0; i < count && i < 64; i++) {
    if ((aff & (1ULL << i)) && sched_cpu_accepting_work(cpu_get_info(i)))
      return true;
  }
  return false;
}

uint32_t sched_cpu_load(struct cpu_info *cpu) {
  if (!cpu)
    return UINT32_MAX;
  uint32_t load = sched_runnable_snapshot(cpu);
  struct thread *curr = __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
  if (curr && !curr->is_idle && load == 0) {
    load = 1;
  }
  return load;
}

/* An idle CPU on a core with nothing else to do, or NULL. */
struct cpu_info *sched_find_quiet_core(uint64_t affinity) {
  uint32_t count = cpu_get_count();
  for (uint32_t i = 0; i < count && i < 64; i++) {
    struct cpu_info *cpu = cpu_get_info(i);
    if ((affinity & (1ULL << i)) && sched_cpu_accepting_work(cpu) &&
        sched_cpu_load(cpu) == 0 && sched_core_quiet(cpu))
      return cpu;
  }
  return NULL;
}

struct cpu_info *sched_least_loaded_cpu(uint64_t affinity,
                                                int preferred_node,
                                                uint32_t *load_out) {
  static volatile uint32_t sched_rr_seed = 0;
  uint32_t count = cpu_get_count();
  if (count == 0) {
    if (load_out)
      *load_out = UINT32_MAX;
    return NULL;
  }

  // 1. Try CPUs in preferred NUMA node first if valid and completely idle
  if (preferred_node >= 0 && preferred_node < MAX_NUMA_NODES) {
    struct numa_node *pnode = numa_get_node(preferred_node);
    if (pnode && pnode->online && pnode->cpu_mask) {
      uint64_t node_affinity = affinity & pnode->cpu_mask;
      if (node_affinity) {
        struct cpu_info *idle = NULL;
        for (uint32_t i = 0; i < count; i++) {
          if (!(node_affinity & (1ULL << i)))
            continue;
          struct cpu_info *cpu = cpu_get_info(i);
          if (!sched_cpu_accepting_work(cpu))
            continue;
          if (sched_cpu_load(cpu) == 0) {
            bool quiet = sched_core_quiet(cpu);
            if (!idle || quiet)
              idle = cpu;
            if (quiet)
              break;
          }
        }
        if (idle) {
          if (load_out)
            *load_out = 0;
          return idle;
        }
      }
    }
  }

  // 2. Global search
  struct cpu_info *best = NULL;
  uint32_t best_load = UINT32_MAX;
  bool best_quiet = false;
  uint32_t start =
      __atomic_fetch_add(&sched_rr_seed, 1, __ATOMIC_RELAXED) % count;

  for (uint32_t step = 0; step < count; step++) {
    uint32_t i = (start + step) % count;
    struct cpu_info *cpu = cpu_get_info(i);
    if (!sched_cpu_accepting_work(cpu) || !(affinity & (1ULL << i)))
      continue;
    uint32_t load = sched_cpu_load(cpu);
    if (load > best_load)
      continue;
    /* Among equals, one whose core does nothing else runs faster. */
    bool quiet = sched_core_quiet(cpu);
    if (load < best_load || (quiet && !best_quiet)) {
      best_load = load;
      best_quiet = quiet;
      best = cpu;
      if (best_load == 0 && quiet) {
        /* Completely idle core found; distribute immediately */
        break;
      }
    }
  }
  if (load_out)
    *load_out = best_load;
  return best;
}

void sched_init(void) {
  kstack_cache_init();

  // We expect this to be called after cpu_init() which populates the CPU list
  uint32_t count = cpu_get_count();

  for (uint32_t i = 0; i < count; i++) {
    struct cpu_info *cpu = cpu_get_info(i);
    if (!cpu)
      continue;

    spinlock_init(&cpu->queue_lock);
    sched_pol_rq_init(&cpu->sched_rq);
    cpu->deadline_tree.rb_node = NULL;
    cpu->deadline_leftmost = NULL;
    cpu->stats_user_cycles = 0;
    cpu->stats_system_cycles = 0;
    cpu->stats_idle_cycles = 0;
    sched_cputime_reset_locked(cpu);
    cpu->steal_scans = 0;
    cpu->steal_skipped_backoff = 0;
    cpu->steal_no_donor = 0;
    cpu->steal_failed_candidate = 0;
    cpu->steal_candidates_checked = 0;
    cpu->steal_successes = 0;
    cpu->steal_scan_cycles = 0;
    cpu->steal_next_ms = 0;
    cpu->steal_backoff_ms = 0;
    cpu->steal_scan_cursor = (count > 1) ? ((i + 1) % count) : 0;
    cpu->steal_seen_seq = 0;
    cpu->steal_overload_announced = false;
    cpu->steal_has_migratable = false;

    // Register reschedule IPI handler once on BSP
    if (i == 0) {
      register_interrupt_handler(IPI_VECTOR_RESCHEDULE, ipi_reschedule_handler);
    }

    // Create the idle thread for this specific CPU
    struct thread *idle_thread = kmalloc(THREAD_ALLOC_SIZE);
    memset(idle_thread, 0, THREAD_ALLOC_SIZE);
    mempolicy_init(&idle_thread->numa_policy);
    idle_thread->cwd_path[0] = '/';
    idle_thread->cwd_node = fs_root;
    if (fs_root)
      vfs_open(fs_root);

    // Assign a dedicated TID in a high range so PID 1 is reserved for userspace init
    idle_thread->tid = 0x7FFFFFF0 + i;
    idle_thread->tgid = idle_thread->tid;
    idle_thread->ss_flags = SS_DISABLE;
    idle_thread->is_idle = true;
    idle_thread->is_kthread = true;
    idle_thread->pgid = idle_thread->tid;
    idle_thread->state = THREAD_RUNNING;

    // Idle thread initialized with nice 19 (lowest priority)
    sched_pol_entity_init(&idle_thread->se, 19, EEVDF_MAX_SLICE_NS);
    idle_thread->priority = SCHED_PRIORITY_IDLE;
    idle_thread->static_priority = SCHED_PRIORITY_IDLE;
    idle_thread->nice_value = 19;
    idle_thread->time_slice = 100;
    idle_thread->runtime_total = 0;
    idle_thread->runtime_burst = 0;
    strcpy(idle_thread->comm, "idle");

    idle_thread->mm = kmalloc(sizeof(struct mm_struct));
    if (idle_thread->mm) {
      memset(idle_thread->mm, 0, sizeof(struct mm_struct));
      vma_list_init(&idle_thread->mm->vmas);
      idle_thread->mm->ref_count = 1;
      spinlock_init(&idle_thread->mm->lock);
    }

    idle_thread->stack_size = CPU_STACK_SIZE;
    idle_thread->stack_base = cpu->stack_top - CPU_STACK_SIZE;
    idle_thread->stack_canary = cpu->stack_canary;
    idle_thread->parent = NULL;
    fpu_init_thread(idle_thread);

    spinlock_acquire(&tid_lock);
    idle_thread->global_next = global_thread_list;
    idle_thread->global_prev = NULL;
    if (global_thread_list) {
      global_thread_list->global_prev = idle_thread;
    }
    global_thread_list = idle_thread;
    __atomic_add_fetch(&global_thread_count, 1, __ATOMIC_RELAXED);
    cpu->idle_thread = idle_thread;
    __atomic_store_n(&cpu->current_thread, idle_thread, __ATOMIC_RELEASE);
    __atomic_store_n(&idle_thread->on_cpu, true, __ATOMIC_RELEASE);
    idle_thread->cpu_affinity = (1ULL << count) - 1;
    if (count == 64)
      idle_thread->cpu_affinity = ~0ULL;
    spinlock_release(&tid_lock);
  }
  fpu_init_cpu();
}

/* Placement prefers whole idle cores, but two threads that both keep running
 * can still end up on one core while another core falls idle, and nothing
 * would part them: neither is waiting, so there is nothing to steal. The
 * tick then marks the running thread for the same set-aside-and-move path that
 * affinity changes use. As above, it takes two looks in a row. The shared
 * stamp lets one thread move at a time, or both would go to the same core.
 * Called from this CPU's tick with its queue_lock held. */
bool sched_smt_move_due(struct cpu_info *cpu, struct thread *curr,
                               uint64_t now_ms) {
  static uint64_t last_move_ms;
  if (!cpu->smt_siblings || now_ms < cpu->smt_next_ms)
    return false;
  cpu->smt_next_ms = now_ms + SCHED_SMT_MOVE_MS;
  cpu->smt_move_thread = NULL;

  uint64_t aff = __atomic_load_n(&curr->cpu_affinity, __ATOMIC_RELAXED);
  bool found = curr->state == THREAD_RUNNING &&
               sched_pol_rq_nr_running(&cpu->sched_rq) == 0 &&
               sched_pol_se_critical_depth(&curr->se) == 0 &&
               !sched_core_quiet(cpu) && sched_find_quiet_core(aff ? aff : ~0ULL);
  bool due = found && cpu->smt_pending;
  cpu->smt_pending = found && !due;
  if (!due)
    return false;

  uint64_t last = __atomic_load_n(&last_move_ms, __ATOMIC_RELAXED);
  if (now_ms < last + SCHED_SMT_MOVE_MS ||
      !__atomic_compare_exchange_n(&last_move_ms, &last, now_ms, false,
                                   __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    return false;
  cpu->smt_move_thread = curr;
  return true;
}

/* Pull one runnable, off-CPU task from the busiest runqueue in a bounded
 * rotating sample onto `dst_cpu`. An idle CPU takes any task that waits; with
 * `balance` a busy one takes a task only from a CPU with two more than it has.
 * Caller holds NO queue_locks and has interrupts disabled. */
bool sched_steal_one_task(struct cpu_info *dst_cpu, bool balance) {
  if (!sched_cpu_accepting_work(dst_cpu))
    return false;

  uint32_t count = cpu_get_count();
  if (count <= 1)
    return false;

  uint64_t scan_t0 = rdtsc();
  uint64_t now_ms = lapic_timer_get_ms();
  __atomic_add_fetch(&dst_cpu->steal_scans, 1, __ATOMIC_RELAXED);

  /* Snapshot the overload sequence before scanning so a concurrent enqueue of
   * a migratable task on a busy core is noticed on the next check instead of
   * sleeping for the backoff window. */
  dst_cpu->steal_seen_seq =
      __atomic_load_n(&sched_steal_overload_seq, __ATOMIC_ACQUIRE);

  uint32_t sample_limit = count - 1;
  if (!balance && sample_limit > SCHED_STEAL_SAMPLE_WIDTH)
    sample_limit = SCHED_STEAL_SAMPLE_WIDTH;

  uint32_t start = dst_cpu->steal_scan_cursor % count;
  uint32_t sampled = 0;
  uint32_t step = 0;
  struct cpu_info *busiest = NULL;
  /* Need at least 2 runnable tasks on donor to steal */
  uint32_t max_load = balance ? sched_runnable_snapshot(dst_cpu) + 1 : 1;

  uint64_t donor_mask =
      __atomic_load_n(&sched_steal_donor_mask, __ATOMIC_ACQUIRE);
  if (dst_cpu->cpu_id < 64)
    donor_mask &= ~(1ULL << dst_cpu->cpu_id);

  if (donor_mask) {
    while (step < count && sampled < sample_limit) {
      uint32_t idx = (start + step) % count;
      step++;
      if (idx < 64 && !(donor_mask & (1ULL << idx)))
        continue;
      struct cpu_info *c = cpu_get_info(idx);
      if (!c || c == dst_cpu || !sched_cpu_accepting_work(c))
        continue;
      sampled++;
      uint32_t load = sched_runnable_snapshot(c);
      if (load > max_load) {
        max_load = load;
        busiest = c;
      }
    }
    dst_cpu->steal_scan_cursor = (start + step) % count;
  }

  if (!busiest) {
    __atomic_add_fetch(&dst_cpu->steal_no_donor, 1, __ATOMIC_RELAXED);
    if (!balance)
      sched_steal_arm_backoff(dst_cpu, now_ms, SCHED_STEAL_EMPTY_MIN_MS,
                              SCHED_STEAL_EMPTY_MAX_MS);
    __atomic_add_fetch(&dst_cpu->steal_scan_cycles, rdtsc() - scan_t0,
                       __ATOMIC_RELAXED);
    return false;
  }

  sched_lock_two_rq(dst_cpu, busiest);

  bool stolen = false;
  /* Both queues are locked, so these counts are final. */
  bool dst_got_work = !balance && sched_pol_rq_nr_running(&dst_cpu->sched_rq) > 0;
  uint32_t donor_min = balance ? sched_runnable_snapshot(dst_cpu) + 2 : 2;
  uint64_t checked = 0;
  if (!dst_got_work &&
      sched_cpu_accepting_work(dst_cpu) &&
      sched_cpu_accepting_work(busiest) &&
      sched_pol_rq_nr_running(&busiest->sched_rq) >= 1 &&
      __atomic_load_n(&busiest->runnable_count, __ATOMIC_RELAXED) >= donor_min) {
    sched_pol_iter_t it;
    for (sched_entity_t *se = sched_pol_iter_begin(&busiest->sched_rq, &it); se;
         se = sched_pol_iter_next(&it)) {
      checked++;
      struct thread *cand = rb_entry(se, struct thread, se);

      if (cand->is_idle || cand == busiest->current_thread)
        continue;
      if (__atomic_load_n(&cand->on_cpu, __ATOMIC_ACQUIRE))
        continue;
      if (__atomic_load_n(&cand->state, __ATOMIC_ACQUIRE) != THREAD_READY)
        continue;
      if (cand->deadline_queued || sched_pol_se_critical_depth(&cand->se) > 0)
        continue;
      uint64_t aff = __atomic_load_n(&cand->cpu_affinity, __ATOMIC_RELAXED);
      if (aff && !(aff & (1ULL << dst_cpu->cpu_id)))
        continue;

      /* Migrate `cand` from `busiest` to `dst_cpu` */
      sched_pol_migrate_queued(&busiest->sched_rq, &dst_cpu->sched_rq, &cand->se);
      cand->on_runqueue = false;
      sched_dec_runnable_locked(busiest);

      __atomic_store_n(&cand->cpu_index, dst_cpu->cpu_id, __ATOMIC_RELEASE);
      sched_pol_enqueue(&dst_cpu->sched_rq, &cand->se);
      cand->on_runqueue = true;
      sched_inc_runnable_locked(dst_cpu, cand);
      stolen = true;
      break;
    }
  }

  sched_unlock_two_rq(dst_cpu, busiest);
  if (checked)
    __atomic_add_fetch(&dst_cpu->steal_candidates_checked, checked,
                       __ATOMIC_RELAXED);
  if (stolen || dst_got_work) {
    if (stolen)
      __atomic_add_fetch(&dst_cpu->steal_successes, 1, __ATOMIC_RELAXED);
    dst_cpu->steal_backoff_ms = 0;
    dst_cpu->steal_next_ms = 0;
  } else {
    __atomic_add_fetch(&dst_cpu->steal_failed_candidate, 1, __ATOMIC_RELAXED);
    if (!balance)
      sched_steal_arm_backoff(dst_cpu, now_ms, SCHED_STEAL_CAND_MIN_MS,
                              SCHED_STEAL_CAND_MAX_MS);
  }
  __atomic_add_fetch(&dst_cpu->steal_scan_cycles, rdtsc() - scan_t0,
                     __ATOMIC_RELAXED);
  return stolen;
}

void sched_try_idle_steal(void) {
  if (__atomic_load_n(&sched_steal_donor_mask, __ATOMIC_RELAXED) == 0)
    return;

  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  bool got_work = false;
  if (cpu && sched_cpu_accepting_work(cpu) && cpu->current_thread &&
      cpu->current_thread->is_idle &&
      sched_pol_rq_nr_running(&cpu->sched_rq) == 0 &&
      sched_should_try_steal(cpu, lapic_timer_get_ms())) {
    got_work = sched_steal_one_task(cpu, false);
  }
  hal_irq_restore(flags);
  if (got_work)
    sched_yield();
}

/* Moves queued threads whose affinity excludes `src` to an allowed CPU. The
 * pick loop sets such threads aside and raises affinity_evict_pending; this
 * runs after the switch (when switch.asm has cleared the outgoing thread's
 * on_cpu) and from the tick. Called with IRQs masked and no runqueue lock
 * held. The victim pointer is only dereferenced again after it is found on
 * src's runqueue under both locks, so a thread reaped in between is never
 * touched. Bounded: at most SCHED_AFFINITY_EVICT_BATCH moves per call. */
#define SCHED_AFFINITY_EVICT_BATCH 8
void sched_drain_affinity_evictions(struct cpu_info *src) {
  if (__builtin_expect(
          !src || !__atomic_load_n(&src->affinity_evict_pending, __ATOMIC_RELAXED),
          1))
    return;

  for (uint32_t budget = SCHED_AFFINITY_EVICT_BATCH;; budget--) {
    spinlock_acquire(&src->queue_lock);
    __atomic_store_n(&src->affinity_evict_pending, false, __ATOMIC_RELAXED);
    struct thread *victim = NULL;
    uint64_t aff = 0;
    int pref_node = -1;
    bool retry_later = false;
    bool smt = false;
    sched_pol_iter_t it;
    for (sched_entity_t *se = sched_pol_iter_begin(&src->sched_rq, &it); se;
         se = sched_pol_iter_next(&it)) {
      struct thread *cand = rb_entry(se, struct thread, se);
      if (cand == src->current_thread || !sched_affinity_must_evict(cand, src))
        continue;
      if (__atomic_load_n(&cand->on_cpu, __ATOMIC_ACQUIRE) ||
          __atomic_load_n(&cand->state, __ATOMIC_ACQUIRE) != THREAD_READY) {
        retry_later = true;
        continue;
      }
      victim = cand;
      aff = __atomic_load_n(&cand->cpu_affinity, __ATOMIC_RELAXED);
      /* A move off a shared core is only an improvement, so it is tried once;
       * the thread may stay where it is. */
      smt = !aff || src->cpu_id >= 64 || (aff & (1ULL << src->cpu_id));
      if (smt && !aff)
        aff = ~0ULL;
      if (cand->numa_policy.mode != MPOL_DEFAULT)
        pref_node = mempolicy_select_node(&cand->numa_policy, 0);
      break;
    }
    if (!retry_later && (!victim || smt))
      src->smt_move_thread = NULL;
    if (retry_later || (victim && !budget))
      __atomic_store_n(&src->affinity_evict_pending, true, __ATOMIC_RELAXED);
    spinlock_release(&src->queue_lock);
    if (!victim || !budget)
      break;

    struct cpu_info *dest = smt ? sched_find_quiet_core(aff)
                                : sched_least_loaded_cpu(aff, pref_node, NULL);
    if (smt && (!dest || dest == src)) {
      /* No idle core any more. This CPU switched away from the thread, so
       * make it look at its queue again. */
      __atomic_store_n(&src->current_thread->need_resched, true,
                       __ATOMIC_RELEASE);
      lapic_timer_rearm_if_earlier(lapic_timer_get_ms() + 1);
      break;
    }
    if (!sched_cpu_accepting_work(dest) || dest == src) {
      __atomic_store_n(&src->affinity_evict_pending, true, __ATOMIC_RELAXED);
      break;
    }

    sched_lock_two_rq(src, dest);
    bool migrated = false;
    bool present = false;
    for (sched_entity_t *se = sched_pol_iter_begin(&src->sched_rq, &it); se;
         se = sched_pol_iter_next(&it)) {
      if (se == &victim->se) {
        present = true;
        break;
      }
    }
    if (present && sched_cpu_accepting_work(dest) &&
        __atomic_load_n(&victim->cpu_index, __ATOMIC_RELAXED) == src->cpu_id &&
        !__atomic_load_n(&victim->on_cpu, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&victim->state, __ATOMIC_ACQUIRE) == THREAD_READY &&
        (smt || sched_affinity_must_evict(victim, src))) {
      uint64_t now_aff = __atomic_load_n(&victim->cpu_affinity, __ATOMIC_RELAXED);
      if (!now_aff)
        now_aff = ~0ULL;
      if (now_aff & (1ULL << dest->cpu_id)) {
        sched_pol_migrate_queued(&src->sched_rq, &dest->sched_rq, &victim->se);
        victim->on_runqueue = false;
        sched_dec_runnable_locked(src);
        __atomic_store_n(&victim->cpu_index, dest->cpu_id, __ATOMIC_RELEASE);
        sched_sync_cgroup_weight(victim);
        sched_pol_enqueue(&dest->sched_rq, &victim->se);
        victim->on_runqueue = true;
        sched_inc_runnable_locked(dest, victim);
        migrated = true;
      }
    }
    if (present && !migrated)
      __atomic_store_n(&src->affinity_evict_pending, true, __ATOMIC_RELAXED);
    sched_unlock_two_rq(src, dest);
    if (migrated && lapic_is_ready())
      lapic_send_ipi(dest->apic_id, IPI_VECTOR_RESCHEDULE);
    if (!migrated)
      break;
  }

  /* Anything left (deferred, failed move, batch exhausted) is retried from
   * the next tick on this CPU; make sure one is coming. */
  if (__atomic_load_n(&src->affinity_evict_pending, __ATOMIC_RELAXED) &&
      src == cpu_get_current())
    lapic_timer_rearm_if_earlier(lapic_timer_get_ms() + 1);
}

/* A halted CPU needs an interrupt to notice a wakeup, and both the halt and the
 * interrupt are expensive, most of all in a virtual machine. When this CPU's
 * idle periods have been ending within a few microseconds (two tasks passing
 * messages between CPUs), wait for the next wakeup by watching need_resched
 * instead. The wait doubles while wakeups keep coming that fast, and one long
 * idle period turns it off again, so a quiet CPU still halts at once. */
#define IDLE_POLL_MIN_NS 4000u
#define IDLE_POLL_MAX_NS 16000u
#define IDLE_POLL_SHORT_NS 32000u

bool sched_idle_poll(struct cpu_info *cpu) {
  struct thread *idle = cpu->idle_thread;
  if (cpu->idle_poll_expired) {
    /* The loop has rechecked everything since the wait ran out: halt now. */
    cpu->idle_poll_expired = false;
    return false;
  }
  uint64_t start = lapic_timer_get_ns();
  uint64_t last =
      __atomic_exchange_n(&cpu->idle_ended_ns, UINT64_MAX, __ATOMIC_RELAXED);
  __atomic_store_n(&cpu->idle_since_ns, start, __ATOMIC_RELAXED);
  if (last > IDLE_POLL_SHORT_NS)
    cpu->idle_poll_ns = 0;
  else if (cpu->idle_poll_ns < IDLE_POLL_MIN_NS)
    cpu->idle_poll_ns = IDLE_POLL_MIN_NS;
  else if (cpu->idle_poll_ns < IDLE_POLL_MAX_NS)
    cpu->idle_poll_ns *= 2;
  if (!cpu->idle_poll_ns || !idle || cpu->current_thread != idle ||
      !hal_irq_enabled())
    return false;

  __atomic_store_n(&cpu->idle_polling, true, __ATOMIC_SEQ_CST);
  bool woken;
  while (!(woken = __atomic_load_n(&idle->need_resched, __ATOMIC_ACQUIRE)) &&
         lapic_timer_get_ns() - start < cpu->idle_poll_ns)
    hal_cpu_relax();
  __atomic_store_n(&cpu->idle_polling, false, __ATOMIC_SEQ_CST);
  /* Pairs with sched_idle_poll_wake_locked(): either it saw idle_polling
   * false and sends an interrupt, or this load sees its request. */
  if (woken || __atomic_load_n(&idle->need_resched, __ATOMIC_SEQ_CST))
    sched_check_resched(false);
  else
    cpu->idle_poll_expired = true;
  return true;
}

/* A thread was just queued on @cpu, whose queue_lock is still held. Returns
 * true when @cpu is polling and needs no interrupt. If it leaves the idle
 * thread by another route first, that switch takes queue_lock and finds the
 * thread by itself. */
bool sched_idle_poll_wake_locked(struct cpu_info *cpu) {
  struct thread *idle = cpu->idle_thread;
  if (!idle || cpu->current_thread != idle)
    return false;
  uint64_t since = __atomic_load_n(&cpu->idle_since_ns, __ATOMIC_RELAXED);
  uint64_t now = lapic_timer_get_ns();
  __atomic_store_n(&cpu->idle_ended_ns, now > since ? now - since : 0,
                   __ATOMIC_RELAXED);
  if (cpu == cpu_get_current() ||
      !__atomic_load_n(&cpu->idle_polling, __ATOMIC_RELAXED))
    return false;
  __atomic_store_n(&idle->need_resched, true, __ATOMIC_SEQ_CST);
  return __atomic_load_n(&cpu->idle_polling, __ATOMIC_SEQ_CST);
}

/* Called after releasing runqueue locks, with local IRQs still masked.
 * A local task-context wake has no IRQ epilogue of its own. Queue a self IPI
 * so it reaches the same guarded scheduling boundary as a remote wake, rather
 * than waiting for the one-millisecond timer backstop. */
void sched_notify_runnable(struct cpu_info *target) {
  if (!lapic_is_ready())
    return;
  struct cpu_info *self = cpu_get_current();
  if (target == self) {
    struct thread *running = self->current_thread;
    if (running)
      __atomic_store_n(&running->need_resched, true, __ATOMIC_RELEASE);
    lapic_timer_rearm_if_earlier(lapic_timer_get_ms() + 1);
    /* Syscall and hardirq exit paths already call sched_check_resched()
     * before returning, so a hardware self-IPI is redundant. */
    return;
  }
  lapic_send_ipi(target->apic_id, IPI_VECTOR_RESCHEDULE);
}
