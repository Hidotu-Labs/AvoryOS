#include "sched_internal.h"
#define SCHED_BALANCE_MS 4U

/* Acquire the queue_lock of whichever CPU currently owns `t`, retrying if a
 * concurrent wakeup or work-steal migrated `t->cpu_index` while we waited. */
static struct cpu_info *sched_lock_task_rq(struct thread *t,
                                           hal_irq_state_t *flags_out) {
  for (;;) {
    uint32_t idx = __atomic_load_n(&t->cpu_index, __ATOMIC_ACQUIRE);
    struct cpu_info *cpu = cpu_get_info(idx);
    if (!cpu || cpu->status == CPU_STATUS_OFFLINE)
      cpu = cpu_get_bsp();
    if (!cpu || cpu->status == CPU_STATUS_OFFLINE)
      return NULL;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&cpu->queue_lock);
    if (__atomic_load_n(&t->cpu_index, __ATOMIC_RELAXED) == cpu->cpu_id) {
      *flags_out = flags;
      return cpu;
    }
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(flags);
  }
}

/* Idle CPUs steal, but two busy CPUs with queues of different length would
 * keep them: tasks sharing the longer one then get a smaller share for as long
 * as they run. So a busy CPU looks every SCHED_BALANCE_MS for one that has at
 * least two more runnable tasks. With a difference of one, moving a task only
 * swaps the two CPUs. The imbalance has to be there on two looks in a row,
 * since a short burst of wakeups goes away without any help.
 * Called from this CPU's tick with its queue_lock held. */
static bool sched_balance_due(struct cpu_info *cpu, uint64_t now_ms) {
  if (now_ms < cpu->balance_next_ms)
    return false;
  cpu->balance_next_ms = now_ms + SCHED_BALANCE_MS;

  uint64_t donors = __atomic_load_n(&sched_steal_donor_mask, __ATOMIC_RELAXED);
  if (cpu->cpu_id < 64)
    donors &= ~(1ULL << cpu->cpu_id);
  uint32_t enough = sched_runnable_snapshot(cpu) + 2;
  bool found = false;
  for (; donors && !found; donors &= donors - 1)
    found = sched_runnable_snapshot(
                cpu_get_info((uint32_t)__builtin_ctzll(donors))) >= enough;
  bool due = found && cpu->balance_pending;
  cpu->balance_pending = found && !due;
  return due;
}

static uint32_t active_itimer_count = 0;
static uint64_t earliest_itimer_deadline = 0;

/* setitimer(), alarm() and timer_settime() signals are delivered by the BSP's
 * tick only. Runs on the BSP: make sure that a tick comes in time. */
void sched_rearm_signal_timers(void) {
  if (__atomic_load_n(&active_itimer_count, __ATOMIC_ACQUIRE) > 0) {
    uint64_t next = __atomic_load_n(&earliest_itimer_deadline, __ATOMIC_ACQUIRE);
    if (next)
      lapic_timer_rearm_if_earlier(next);
  }
  uint64_t next = posix_timer_next_ms();
  if (next)
    lapic_timer_rearm_if_earlier(next);
}

/* A signal timer became the next one to expire. An idle BSP can be halted for
 * two more seconds, and arming the timer of this CPU does not help. */
void sched_signal_timer_changed(void) {
  struct cpu_info *bsp = cpu_get_bsp();
  hal_irq_state_t flags = hal_irq_save();
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (!bsp || cpu_get_current() == bsp)
    sched_rearm_signal_timers();
  else
    lapic_send_ipi(bsp->apic_id, IPI_VECTOR_RESCHEDULE);
  hal_irq_restore(flags);
}

void sched_itimer_arm(struct thread *t, uint64_t next_ms, uint64_t interval_ms, uint64_t value_ms) {
  if (!t)
    return;
  bool was_active = (t->it_real_next != 0);
  t->it_real_value = value_ms;
  t->it_real_interval = interval_ms;
  t->it_real_next = next_ms;

  if (next_ms != 0) {
    if (!was_active)
      __atomic_add_fetch(&active_itimer_count, 1, __ATOMIC_RELAXED);
    uint64_t cur = __atomic_load_n(&earliest_itimer_deadline, __ATOMIC_RELAXED);
    /* A time that has passed can be left from a timer that was cancelled. */
    if (cur == 0 || next_ms < cur || cur <= lapic_timer_get_ms()) {
      if (cur == 0 || next_ms < cur)
        __atomic_store_n(&earliest_itimer_deadline, next_ms, __ATOMIC_RELAXED);
      sched_signal_timer_changed();
    }
  } else if (was_active) {
    sched_itimer_disarm(t);
  }
}

void sched_itimer_disarm(struct thread *t) {
  if (!t)
    return;
  if (t->it_real_next != 0) {
    t->it_real_next = 0;
    t->it_real_value = 0;
    t->it_real_interval = 0;
    if (__atomic_load_n(&active_itimer_count, __ATOMIC_RELAXED) > 0)
      __atomic_sub_fetch(&active_itimer_count, 1, __ATOMIC_RELAXED);
  }
}

/* ITIMER_REAL / alarm() is per-process (TGID) in POSIX/Linux, not per-thread.
 * Disarm any sibling thread's timer before arming the new deadline so an
 * alarm(0) or reset from another thread cancels the whole group's timer. */
void sched_itimer_set_group(struct thread *caller, uint64_t now_ms,
                            uint64_t value_ms, uint64_t interval_ms,
                            uint64_t *old_remaining_ms,
                            uint64_t *old_interval_ms) {
  uint64_t prev_rem = 0;
  uint64_t prev_int = 0;
  if (!caller) {
    if (old_remaining_ms) *old_remaining_ms = 0;
    if (old_interval_ms) *old_interval_ms = 0;
    return;
  }

  extern spinlock_t tid_lock;
  spinlock_acquire(&tid_lock);

  uint32_t tgid = caller->tgid ? caller->tgid : caller->tid;
  struct thread *target = caller;
  bool found_old = false;

  for (struct thread *p = global_thread_list; p; p = p->global_next) {
    uint32_t p_tgid = p->tgid ? p->tgid : p->tid;
    if (p_tgid != tgid)
      continue;
    if (p->tid == tgid && p->state != THREAD_ZOMBIE && p->state != THREAD_DEAD)
      target = p;
    if (p->it_real_next != 0) {
      if (!found_old) {
        prev_rem = p->it_real_next > now_ms ? p->it_real_next - now_ms : 0;
        prev_int = p->it_real_interval;
        found_old = true;
      }
      sched_itimer_disarm(p);
    }
  }

  if (value_ms)
    sched_itimer_arm(target, now_ms + value_ms, interval_ms, value_ms);

  spinlock_release(&tid_lock);

  if (old_remaining_ms) *old_remaining_ms = prev_rem;
  if (old_interval_ms) *old_interval_ms = prev_int;
}

__attribute__((optimize("O3"))) void sched_tick(struct registers *regs) {
  struct cpu_info *cpu = cpu_get_current();
  struct thread *curr = cpu->current_thread;
  if (curr) {
    uint64_t now = lapic_timer_get_ms();
    uint64_t now_ns = lapic_timer_get_ns();
    cpu->ticks = now;

    if (cpu == cpu_get_bsp()) {
      extern void posix_timer_tick(void);
      posix_timer_tick();
      psi_tick(now_ns);
      /* Skip tid_lock and thread list traversal entirely when no itimers are
       * active or when the earliest deadline has not arrived yet. */
      if (__atomic_load_n(&active_itimer_count, __ATOMIC_RELAXED) > 0) {
        uint64_t earliest = __atomic_load_n(&earliest_itimer_deadline, __ATOMIC_RELAXED);
        if (earliest && now < earliest) {
          /* This tick used up the request made when the timer was set. */
          lapic_timer_rearm_if_earlier(earliest);
        } else {
          extern spinlock_t tid_lock;
          /* Same snapshot-then-wake order as posix_timer_tick/signal_send_pgid:
           * queue the bit under tid_lock, wake after releasing it. Waking
           * takes runqueue/wait-queue locks and must never run with tid_lock
           * held (sys_kill hung this way). No kmalloc in tick context. */
          struct thread *itimer_notify[64];
          uint32_t itimer_notify_count = 0;
          spinlock_acquire(&tid_lock);
          uint64_t next_earliest = 0;
          struct thread *t = global_thread_list;
          while (t) {
            if (t->it_real_next) {
              if (now >= t->it_real_next) {
                uint64_t bit = 1ULL << (SIGALRM - 1);
                __atomic_or_fetch(&t->pending_signals, bit, __ATOMIC_SEQ_CST);
                /* signal_send() records sender as current; in tick context
                 * there is no sender, keep any existing SI_USER info. */
                if (itimer_notify_count < 64)
                  itimer_notify[itimer_notify_count++] = t;
                if (t->it_real_interval) {
                  t->it_real_next = now + t->it_real_interval;
                  lapic_timer_rearm_if_earlier(t->it_real_next);
                } else {
                  t->it_real_next = 0;
                  t->it_real_value = 0;
                  if (__atomic_load_n(&active_itimer_count, __ATOMIC_RELAXED) > 0)
                    __atomic_sub_fetch(&active_itimer_count, 1, __ATOMIC_RELAXED);
                }
              }
              if (t->it_real_next) {
                if (next_earliest == 0 || t->it_real_next < next_earliest)
                  next_earliest = t->it_real_next;
              }
            }
            t = t->global_next;
          }
          __atomic_store_n(&earliest_itimer_deadline, next_earliest, __ATOMIC_RELAXED);
          if (next_earliest)
            lapic_timer_rearm_if_earlier(next_earliest);
          spinlock_release(&tid_lock);
          for (uint32_t k = 0; k < itimer_notify_count; k++)
            signal_notify_thread(itimer_notify[k], SIGALRM);
        }
      }
    }

    sched_drain_affinity_evictions(cpu);

    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&cpu->queue_lock);

    sched_cputime_account_locked(cpu, sched_cputime_tick_point(curr, regs));

    sched_deadline_expire_locked(cpu, now, now_ns);

    if (!curr->is_idle) {
      sched_pol_account_curr(&cpu->sched_rq, now_ns);
      curr->runtime_total = sched_pol_se_sum_exec_ns(&curr->se) / 1000000ULL;
    }

    bool preempt = false;
    if (curr->is_idle && sched_pol_rq_nr_running(&cpu->sched_rq) == 0 &&
        sched_should_try_steal(cpu, now)) {
      spinlock_release(&cpu->queue_lock);
      sched_steal_one_task(cpu, false);
      spinlock_acquire(&cpu->queue_lock);
    } else if (!curr->is_idle && sched_balance_due(cpu, now)) {
      spinlock_release(&cpu->queue_lock);
      sched_steal_one_task(cpu, true);
      spinlock_acquire(&cpu->queue_lock);
    }

    if (curr->is_idle && sched_pol_rq_nr_running(&cpu->sched_rq) > 0) {
      preempt = true;
    } else if (!curr->is_idle && sched_smt_move_due(cpu, curr, now)) {
      preempt = true;
    } else if (!curr->is_idle &&
               cgroupfs_is_throttled_or_frozen(curr, now_ns)) {
      preempt = true;
    } else if (!curr->is_idle && sched_affinity_must_evict(curr, cpu)) {
      preempt = true;
    } else if (!curr->is_idle && sched_pol_rq_nr_running(&cpu->sched_rq) > 0) {
      preempt = sched_pol_tick_needs_preempt(&cpu->sched_rq, &curr->se, now_ns);
    }

    if (!preempt) {
      if (!curr->is_idle)
        sched_pol_single_task_tick(&cpu->sched_rq, &curr->se);
      sched_arm_next_deadline(cpu, curr);
    }
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(flags);

    if (preempt) {
      /* Never switch away from a KPI thread in an atomic section: rearm so
       * the request is retried on the next tick (or serviced earlier by
       * preempt_enable_resched()). */
      extern bool linuxkpi_preempt_allowed(void) __attribute__((weak));
      if (linuxkpi_preempt_allowed && !linuxkpi_preempt_allowed()) {
        lapic_timer_rearm_if_earlier(lapic_timer_get_ms() + 1);
        return;
      }
      sched_schedule(false);
    }
  }
}

bool sched_validate_runqueues(struct cpu_info *cpu) {
  if (!cpu) return false;
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&cpu->queue_lock);
  bool valid = sched_pol_validate_rq(&cpu->sched_rq);
  spinlock_release(&cpu->queue_lock);
  hal_irq_restore(flags);
  return valid;
}

static bool sched_update_priority(struct thread *t, uint8_t priority,
                                  int8_t nice_value, int policy,
                                  uint8_t rt_priority, bool reset_on_fork) {
  if (!t || t->is_idle) return false;
  hal_irq_state_t flags;
  struct cpu_info *cpu = sched_lock_task_rq(t, &flags);
  if (!cpu) return false;
  t->static_priority = priority;
  t->priority = priority;
  t->nice_value = nice_value;
  bool queued = sched_pol_se_on_rq(&t->se);
  if (sched_pol_rq_is_curr(&cpu->sched_rq, &t->se))
    sched_pol_account_curr(&cpu->sched_rq, lapic_timer_get_ns());
  if (queued)
    sched_pol_dequeue(&cpu->sched_rq, &t->se);
  if (policy >= 0) {
    t->sched_policy = (uint8_t)policy;
    t->sched_rt_priority = rt_priority;
    t->sched_reset_on_fork = reset_on_fork;
    t->se.custom_slice = false;
  }
  sched_pol_set_nice(&t->se, (int)nice_value);
  if (policy == 1 || policy == 2)
    sched_pol_set_slice(&t->se, EEVDF_LATENCY_SLICE_NS);
  else if (policy == 3)
    sched_pol_set_slice(&t->se, EEVDF_BATCH_SLICE_NS);
  else if (policy == 5)
    sched_pol_set_slice(&t->se, EEVDF_MAX_SLICE_NS);
  sched_sync_cgroup_weight(t);
  if (queued)
    sched_pol_enqueue(&cpu->sched_rq, &t->se);
  spinlock_release(&cpu->queue_lock);
  hal_irq_restore(flags);
  return true;
}

bool sched_set_slice(struct thread *t, uint64_t slice_ns) {
  if (!t || t->is_idle) return false;
  hal_irq_state_t flags;
  struct cpu_info *cpu = sched_lock_task_rq(t, &flags);
  if (!cpu) return false;
  if (sched_pol_rq_is_curr(&cpu->sched_rq, &t->se))
    sched_pol_account_curr(&cpu->sched_rq, lapic_timer_get_ns());
  bool queued = sched_pol_se_on_rq(&t->se);
  if (queued)
    sched_pol_dequeue(&cpu->sched_rq, &t->se);
  sched_pol_set_slice(&t->se, slice_ns);
  if (queued)
    sched_pol_enqueue(&cpu->sched_rq, &t->se);
  spinlock_release(&cpu->queue_lock);
  hal_irq_restore(flags);
  return true;
}

bool sched_set_priority(struct thread *t, uint8_t priority, int8_t nice_value) {
  return sched_update_priority(t, priority, nice_value, -1, 0, false);
}

bool sched_set_attributes(struct thread *t, uint8_t priority, int8_t nice_value,
                          uint8_t policy, uint8_t rt_priority, bool reset_on_fork) {
  return sched_update_priority(t, priority, nice_value, policy, rt_priority,
                               reset_on_fork);
}

void sched_print_tasks(void) {
  console_puts("TID  CPU  NICE  WEIGHT  VRUNTIME(ms)  DEADLINE(ms)  STATE       COMM\n");
  for (uint32_t i = 0; i < cpu_get_count(); i++) {
    struct cpu_info *cpu = cpu_get_info(i);
    if (!cpu || cpu->status == CPU_STATUS_OFFLINE)
      continue;

    hal_irq_state_t irq_flags = hal_irq_save();
    spinlock_acquire(&cpu->queue_lock);

    sched_pol_iter_t it;
    sched_entity_t *se = sched_pol_iter_begin(&cpu->sched_rq, &it);
    while (se) {
      struct thread *curr = rb_entry(se, struct thread, se);

      kprintf("%s", ("TID: "));
      kprintf("%llu", (unsigned long long)(curr->tid));
      kprintf("%s", (" CPU: "));
      kprintf("%llu", (unsigned long long)(cpu->cpu_id));
      kprintf("%s", (" Nice: "));
      if (curr->nice_value < 0) {
        kprintf("%s", ("-"));
        kprintf("%llu", (unsigned long long)((uint64_t)(-curr->nice_value)));
      } else {
        kprintf("%llu", (unsigned long long)((uint64_t)curr->nice_value));
      }
      kprintf("%s", (" W: "));
      kprintf("%llu", (unsigned long long)(sched_pol_se_weight(&curr->se)));
      kprintf("%s", (" V: "));
      kprintf("%llu", (unsigned long long)(sched_pol_se_service(&curr->se) / 1000000ULL));
      kprintf("%s", (" D: "));
      kprintf("%llu", (unsigned long long)(sched_pol_se_deadline(&curr->se) / 1000000ULL));
      kprintf("%s", (" State: "));
      kprintf("%s", (curr->state == THREAD_RUNNING ? "RUN " : "RDY "));
      kprintf("%s", (" Comm: "));
      kprintf("%s", (curr->comm));
      kprintf("%s", ("\n"));

      se = sched_pol_iter_next(&it);
    }
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(irq_flags);
  }
}

// Helper: remove thread from its CPU's runqueue.
void remove_from_runqueue(struct thread *t) {
  if (!t) return;
  hal_irq_state_t flags;
  struct cpu_info *cpu_local = sched_lock_task_rq(t, &flags);
  if (!cpu_local) return;
  sched_deadline_remove_locked(cpu_local, t);
  if (sched_pol_se_on_rq(&t->se)) {
    sched_pol_dequeue(&cpu_local->sched_rq, &t->se);
    t->on_runqueue = false;
    sched_dec_runnable_locked(cpu_local);
  }
  sched_pol_clear_curr_if(&cpu_local->sched_rq, &t->se);
  spinlock_release(&cpu_local->queue_lock);
  hal_irq_restore(flags);
}

/* A lockless "not current" check is not sufficient for reclamation: another
 * CPU can select the runnable thread immediately after the check, while the
 * reaper frees its stack. Serialize the final eligibility check and dequeue
 * with dispatch on the owning runqueue. A false return means the thread is
 * still executing / crossing stacks, or its terminal state is not stable;
 * the reaper leaves it queued for a later pass. */
bool sched_prepare_thread_reap(struct thread *t) {
  if (!t || t->is_idle)
    return false;

  hal_irq_state_t irq_flags;
  struct cpu_info *cpu = sched_lock_task_rq(t, &irq_flags);
  if (!cpu)
    return false;

  uint8_t state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
  if (sched_thread_killed(t) && state != THREAD_ZOMBIE && state != THREAD_DEAD) {
    __atomic_store_n(&t->state, sched_dead_state(t), __ATOMIC_RELEASE);
    state = sched_dead_state(t);
  }
  if (__atomic_load_n(&t->killed, __ATOMIC_ACQUIRE) && state != THREAD_ZOMBIE &&
      state != THREAD_DEAD && t->file_hold && !t->file_hold_expired) {
    /* Interrupt its sleep, unless that is a disk request. */
    bool expired = lapic_timer_get_ms() - t->killed_ms >= FILE_HOLD_LIMIT_MS;
    bool wake = !t->kernel_hold &&
                (state == THREAD_BLOCKED || state == THREAD_SLEEPING);
    if (expired)
      __atomic_store_n(&t->file_hold_expired, true, __ATOMIC_SEQ_CST);
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(irq_flags);
    if (expired)
      kprintf("[EXIT] tid=%u comm=%s syscall=%llu state=%u did not finish its "
              "file call, killing it there\n", t->tid, t->comm,
              (unsigned long long)t->last_syscall_num, state);
    else if (wake)
      sched_wakeup(t);
    return false;
  }
  if ((state != THREAD_DEAD && state != THREAD_ZOMBIE) ||
      __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t ||
      __atomic_load_n(&cpu->switching_from, __ATOMIC_ACQUIRE) == t) {
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(irq_flags);
    return false;
  }

  sched_deadline_remove_locked(cpu, t);
  if (sched_pol_se_on_rq(&t->se)) {
    sched_pol_dequeue(&cpu->sched_rq, &t->se);
    t->on_runqueue = false;
    sched_dec_runnable_locked(cpu);
  }
  sched_pol_clear_curr_if(&cpu->sched_rq, &t->se);

  spinlock_release(&cpu->queue_lock);
  hal_irq_restore(irq_flags);
  return true;
}

__attribute__((optimize("O3"))) static void sched_wakeup_impl(struct thread *t, bool parallel) {
  if (!t || t->is_idle || t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
    return;
  /* The blocked-state publication and wake decision must share queue_lock.
   * A runnable check here races a waiter which already consumed its wake
   * flag but has not yet stored BLOCKED/SLEEPING under that lock. */

  hal_irq_state_t rflags = hal_irq_save();

  struct cpu_info *self = cpu_get_current();
  uint32_t prev_idx = __atomic_load_n(&t->cpu_index, __ATOMIC_ACQUIRE);
  struct cpu_info *prev_cpu = cpu_get_info(prev_idx);
  if (!sched_cpu_accepting_work(prev_cpu))
    prev_cpu = cpu_get_bsp();

  uint64_t affinity = __atomic_load_n(&t->cpu_affinity, __ATOMIC_RELAXED);
  if (!affinity)
    affinity = ~0ULL;

  struct cpu_info *target = NULL;

  /* If t is still on a CPU (e.g. wakeup raced the tail of sched_schedule()
   * before switch_context cleared t->on_cpu), keep it on that CPU. */
  if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
    uint32_t count = cpu_get_count();
    for (uint32_t i = 0; i < count; i++) {
      struct cpu_info *c = cpu_get_info(i);
      if (!c || c->status == CPU_STATUS_OFFLINE)
        continue;
      if (__atomic_load_n(&c->current_thread, __ATOMIC_ACQUIRE) == t ||
          __atomic_load_n(&c->switching_from, __ATOMIC_ACQUIRE) == t) {
        target = c;
        break;
      }
    }
    if (!target)
      target = prev_cpu;
  } else {
    /* Off-CPU wakeup load balancing:
     * 1. Keep cache/TLB locality on prev_cpu if it is allowed and either
     *    completely idle (load == 0, and no whole core is idle while
     *    this one shares its core with a busy CPU) or has no queued tasks waiting behind
     *    the currently running task (nr_running == 0), or if t holds a
     *    priority-ceiling kernel lock (critical_depth > 0).
     * 2. Otherwise, if the waker's own CPU (`self`) is allowed and idle, wake
     *    locally for warm IPC/pipe cache locality without IPI overhead.
     * 3. Otherwise, select the least-loaded allowed CPU across the system. */
    bool prev_allowed = prev_cpu && (affinity & (1ULL << prev_cpu->cpu_id));
    uint32_t prev_load = prev_allowed ? sched_cpu_load(prev_cpu) : UINT32_MAX;
    if (prev_allowed &&
        (sched_pol_se_critical_depth(&t->se) > 0 ||
         (prev_load == 0 &&
          (sched_core_quiet(prev_cpu) || !sched_find_quiet_core(affinity))) ||
         (prev_load != 0 && !parallel && !sched_find_quiet_core(affinity) &&
          ((prev_cpu == self && prev_load <= 1) ||
           sched_pol_rq_nr_running(&prev_cpu->sched_rq) == 0)))) {
      target = prev_cpu;
    } else if (self && sched_cpu_accepting_work(self) &&
               (affinity & (1ULL << self->cpu_id)) &&
               sched_cpu_load(self) == 0 &&
               (sched_core_quiet(self) || !sched_find_quiet_core(affinity))) {
      target = self;
    } else {
      int pref_node = -1;
      if (t->numa_policy.mode != MPOL_DEFAULT)
        pref_node = mempolicy_select_node(&t->numa_policy, 0);
      uint32_t best_load = UINT32_MAX;
      struct cpu_info *best =
          sched_least_loaded_cpu(affinity, pref_node, &best_load);
      if (prev_allowed && best && best != prev_cpu && prev_load <= best_load &&
          (prev_load || sched_core_quiet(prev_cpu) || !sched_core_quiet(best))) {
        target = prev_cpu;
      } else {
        target = best;
      }
    }
  }

  if (!sched_cpu_accepting_work(target)) {
    if (self && sched_cpu_accepting_work(self) &&
        (affinity & (1ULL << self->cpu_id))) {
      target = self;
    } else {
      target = prev_cpu ? prev_cpu : cpu_get_bsp();
    }
  }

  if (target && target->status != CPU_STATUS_OFFLINE) {
    bool notify = false;

    /* Lock both prev_cpu and target in deterministic cpu_id order so we can
     * safely inspect t->on_cpu, unlink any deadline timer on prev_cpu, and
     * enqueue on target atomically.  Also verify that if t->on_cpu is true,
     * prev_cpu is the core actually running/switching t (in case a prior
     * wakeup migrated t->cpu_index while t was still running on its old core). */
    for (;;) {
      uint32_t cur_idx = __atomic_load_n(&t->cpu_index, __ATOMIC_ACQUIRE);
      prev_cpu = cpu_get_info(cur_idx);
      if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
        uint32_t count = cpu_get_count();
        for (uint32_t i = 0; i < count; i++) {
          struct cpu_info *c = cpu_get_info(i);
          if (c && c->status != CPU_STATUS_OFFLINE &&
              (__atomic_load_n(&c->current_thread, __ATOMIC_ACQUIRE) == t ||
               __atomic_load_n(&c->switching_from, __ATOMIC_ACQUIRE) == t)) {
            prev_cpu = c;
            target = c;
            break;
          }
        }
      }
      if (!prev_cpu || prev_cpu->status == CPU_STATUS_OFFLINE)
        prev_cpu = target;
      sched_lock_two_rq(prev_cpu, target);
      bool idx_ok = (__atomic_load_n(&t->cpu_index, __ATOMIC_RELAXED) ==
                     prev_cpu->cpu_id);
      bool on_prev =
          (__atomic_load_n(&prev_cpu->current_thread, __ATOMIC_RELAXED) == t ||
           __atomic_load_n(&prev_cpu->switching_from, __ATOMIC_RELAXED) == t);
      if (on_prev || (idx_ok && !__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE))) {
        break;
      }
      sched_unlock_two_rq(prev_cpu, target);
    }

    /* If t is still on prev_cpu's stack (wakeup raced the outgoing schedule
     * before switch.asm cleared on_cpu), do not migrate it across CPUs; wake
     * it in place on prev_cpu instead. */
    struct cpu_info *dest = target;
    if (dest != prev_cpu &&
        (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&prev_cpu->current_thread, __ATOMIC_ACQUIRE) == t ||
         __atomic_load_n(&prev_cpu->switching_from, __ATOMIC_ACQUIRE) == t)) {
      dest = prev_cpu;
    }

    uint8_t cur_state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (sched_thread_killed(t)) {
      if (cur_state != THREAD_ZOMBIE && cur_state != THREAD_DEAD)
        __atomic_store_n(&t->state, sched_dead_state(t), __ATOMIC_RELEASE);
    } else if (cur_state == THREAD_BLOCKED || cur_state == THREAD_SLEEPING) {
      bool still_current =
          __atomic_load_n(&dest->current_thread, __ATOMIC_ACQUIRE) == t;
      sched_deadline_remove_locked(prev_cpu, t);
      if (dest != prev_cpu)
        sched_deadline_remove_locked(dest, t);
      __atomic_store_n(&t->state,
                       still_current ? THREAD_RUNNING : THREAD_READY,
                       __ATOMIC_RELEASE);
      t->wakeup_ticks = 0;
      /* Timestamp the transition, including a waiter already linked by a
       * racing deadline expiry. Repeated wakeups must not erase its age. */
      if (still_current)
        t->ready_since_ms = 0;
      else if (!t->ready_since_ms)
        t->ready_since_ms = lapic_timer_get_ms();
      if (!still_current && !sched_pol_se_on_rq(&t->se)) {
        __atomic_store_n(&t->cpu_index, dest->cpu_id, __ATOMIC_RELEASE);
        sched_sync_cgroup_weight(t);
        sched_pol_wake(&dest->sched_rq, &t->se);
        sched_pol_enqueue(&dest->sched_rq, &t->se);
        t->on_runqueue = true;
        sched_inc_runnable_locked(dest, t);

        struct thread *running = dest->current_thread;
        bool should_kick =
            !running || running->is_idle || running == dest->idle_thread ||
            sched_pol_should_preempt(&dest->sched_rq, &running->se, &t->se,
                                     lapic_timer_get_ns());

        notify = should_kick && !sched_idle_poll_wake_locked(dest);
      }
    } else {
      /* A timeout, signal, or earlier wake may have made the thread runnable
       * while it was still linked on an external wait queue. Wakeups are
       * idempotent: do not turn a live RUNNING thread into READY and enqueue
       * its active stack a second time. */
    }
    sched_unlock_two_rq(prev_cpu, target);

    if (notify)
      sched_notify_runnable(dest);
  } else {
    uint8_t cur_state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (sched_thread_killed(t)) {
      if (cur_state != THREAD_ZOMBIE && cur_state != THREAD_DEAD)
        __atomic_store_n(&t->state, sched_dead_state(t), __ATOMIC_RELEASE);
    } else if (cur_state == THREAD_BLOCKED || cur_state == THREAD_SLEEPING) {
      t->state = THREAD_READY;
      t->wakeup_ticks = 0;
      sched_enqueue_thread(t, cpu_get_current());
    }
  }

  hal_irq_restore(rflags);
}

void sched_wakeup(struct thread *t) {
  sched_wakeup_impl(t, false);
}

/* After exec the child has independent work to do. Give the spawning
 * parent an idle CPU when possible instead of waiting for work stealing. */
void sched_wakeup_after_exec(struct thread *t) {
  sched_wakeup_impl(t, true);
}

void sched_enforce_affinity(struct thread *t) {
  if (!t || t->is_idle)
    return;

  uint64_t affinity = __atomic_load_n(&t->cpu_affinity, __ATOMIC_ACQUIRE);
  if (!affinity)
    return;

  uint32_t cur_idx = __atomic_load_n(&t->cpu_index, __ATOMIC_ACQUIRE);
  if (affinity & (1ULL << cur_idx)) {
    /* Affinity may have just been widened to allow other CPUs to steal queued
     * tasks from this CPU; wake steal backoff if it already has >= 2 runnable. */
    struct cpu_info *cur_cpu = cpu_get_info(cur_idx);
    if (cur_cpu &&
        __atomic_load_n(&cur_cpu->runnable_count, __ATOMIC_RELAXED) >= 2 &&
        !__atomic_load_n(&cur_cpu->steal_overload_announced, __ATOMIC_RELAXED) &&
        (affinity & ~(1ULL << cur_idx)) != 0) {
      hal_irq_state_t flags = hal_irq_save();
      spinlock_acquire(&cur_cpu->queue_lock);
      cur_cpu->steal_has_migratable = true;
      sched_announce_overload_locked(cur_cpu);
      spinlock_release(&cur_cpu->queue_lock);
      hal_irq_restore(flags);
    }
    return;
  }

  int pref_node = -1;
  if (t->numa_policy.mode != MPOL_DEFAULT)
    pref_node = mempolicy_select_node(&t->numa_policy, 0);
  struct cpu_info *dest = sched_least_loaded_cpu(affinity, pref_node, NULL);
  if (!sched_cpu_accepting_work(dest))
    return;

  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *src = cpu_get_info(cur_idx);
  if (!src || src->status == CPU_STATUS_OFFLINE || src == dest) {
    hal_irq_restore(flags);
    return;
  }

  sched_lock_two_rq(src, dest);
  bool migrated = false;
  bool kick_src = false;

  if (__atomic_load_n(&t->cpu_index, __ATOMIC_RELAXED) == src->cpu_id) {
    if (!__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_READY &&
        sched_pol_se_on_rq(&t->se) && !t->deadline_queued) {
      sched_pol_migrate_queued(&src->sched_rq, &dest->sched_rq, &t->se);
      t->on_runqueue = false;
      sched_dec_runnable_locked(src);

      __atomic_store_n(&t->cpu_index, dest->cpu_id, __ATOMIC_RELEASE);
      sched_pol_enqueue(&dest->sched_rq, &t->se);
      t->on_runqueue = true;
      sched_inc_runnable_locked(dest, t);
      migrated = true;
    } else if (__atomic_load_n(&src->current_thread, __ATOMIC_ACQUIRE) == t) {
      __atomic_store_n(&t->need_resched, true, __ATOMIC_RELEASE);
      kick_src = true;
    }
  }

  sched_unlock_two_rq(src, dest);
  hal_irq_restore(flags);

  if (migrated && lapic_is_ready()) {
    struct cpu_info *self = cpu_get_current();
    if (dest != self)
      lapic_send_ipi(dest->apic_id, IPI_VECTOR_RESCHEDULE);
  } else if (kick_src) {
    struct cpu_info *self = cpu_get_current();
    if (src == self) {
      sched_yield();
    } else if (lapic_is_ready()) {
      lapic_send_ipi(src->apic_id, IPI_VECTOR_RESCHEDULE);
    }
  }
}
