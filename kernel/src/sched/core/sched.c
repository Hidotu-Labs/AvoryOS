#include "sched_internal.h"

static inline uint32_t sched_calc_eff_weight(struct thread *t) {
  int effective = sched_pol_se_critical_depth(&t->se) ? -20 : t->se.nice_value;
  uint32_t base_w = nice_to_weight(effective);
  return cgroupfs_effective_cpu_weight(t, base_w);
}

/* Bitmask of CPUs with >= 2 runnable tasks and at least one migratable
 * task, plus a monotonic sequence bumped on false->true transitions. Both are
 * updated only when a CPU's overload state flips, avoiding per-enqueue atomic
 * contention while letting idle CPUs skip empty peer scans and wake from
 * backoff promptly on new imbalance. */
uint64_t sched_steal_donor_mask __attribute__((aligned(64))) = 0;

void ipi_reschedule_handler(struct registers *regs) {
  (void)regs;
  /* An IPI is a request, not a scheduler entry.  Switching here would
   * suspend the handler before the common ISR path has completed EOI and
   * LinuxKPI irq-exit bookkeeping.  The common ISR epilogue services this
   * after those steps, including when returning to preemptible kernel code. */
  struct cpu_info *cpu = cpu_get_current();
  struct thread *running = cpu ? cpu->current_thread : NULL;
  if (running)
    __atomic_store_n(&running->need_resched, true, __ATOMIC_RELEASE);
  if (cpu && cpu == cpu_get_bsp())
    sched_rearm_signal_timers();
}

/* Timed waiters live in a per-CPU red-black tree ordered by due time, so
 * parking a poll/nanosleep and waking a sleeper are O(log n) under queue_lock
 * instead of walking a sorted list of every sleeper on the CPU. The cached
 * leftmost node is the earliest deadline, which keeps timer arming and expiry
 * O(1) for the common no-op case. All helpers require cpu->queue_lock. */
void sched_deadline_remove_locked(struct cpu_info *cpu,
                                  struct thread *t) {
  if (!t->deadline_queued)
    return;

  if (cpu->deadline_leftmost == &t->deadline_node)
    cpu->deadline_leftmost = rb_next(&t->deadline_node);
  rb_erase(&t->deadline_node, &cpu->deadline_tree);
  t->deadline_node.__rb_parent_color = 0;
  t->deadline_node.rb_left = NULL;
  t->deadline_node.rb_right = NULL;
  t->deadline_queued = false;
}

void sched_deadline_insert_locked(struct cpu_info *cpu,
                                  struct thread *t) {
  if (!t->wakeup_ticks)
    return;
  if (t->deadline_queued)
    sched_deadline_remove_locked(cpu, t);

  uint64_t due_ns = sched_wakeup_due_ns(t);
  struct rb_node **link = &cpu->deadline_tree.rb_node;
  struct rb_node *parent = NULL;
  bool leftmost = true;
  while (*link) {
    parent = *link;
    struct thread *owner = rb_entry(parent, struct thread, deadline_node);
    if (due_ns < owner->deadline_ns) {
      link = &parent->rb_left;
    } else {
      /* Equal deadlines go right; membership is tracked per thread, not by
       * key lookup, so duplicates need no tie-breaker. */
      link = &parent->rb_right;
      leftmost = false;
    }
  }

  t->deadline_ns = due_ns;
  rb_link_node(&t->deadline_node, parent, link);
  rb_insert_color(&t->deadline_node, &cpu->deadline_tree);
  if (leftmost || !cpu->deadline_leftmost)
    cpu->deadline_leftmost = &t->deadline_node;
  t->deadline_queued = true;
}

/* A sleep of @t ended on @cpu, whose queue_lock is held. If @cpu already has
 * something to run, find an idle CPU for @t and return it with its queue_lock
 * held too. Without this, threads that went to sleep on one CPU all wake there
 * while the others stay halted: a halted CPU looks for work to steal only on
 * its own slow tick. A whole idle core is preferred, and is also worth leaving
 * an idle @cpu for when its core is busy. The second lock is only tried, never waited for, because
 * the usual cpu_id lock order cannot be followed with @cpu already locked. */
static struct cpu_info *sched_timer_wake_idle_cpu(struct cpu_info *cpu,
                                                  struct thread *t) {
  struct thread *curr = cpu->current_thread;
  uint32_t load = __atomic_load_n(&cpu->runnable_count, __ATOMIC_RELAXED);
  /* A current thread that is on its way to sleep is still counted. */
  if (load && curr && !curr->is_idle && curr->state != THREAD_RUNNING &&
      curr->state != THREAD_READY)
    load--;
  if ((!load && sched_core_quiet(cpu)) ||
      sched_pol_se_critical_depth(&t->se) > 0 ||
      __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&t->cpu_index, __ATOMIC_RELAXED) != cpu->cpu_id)
    return NULL;

  uint64_t affinity = __atomic_load_n(&t->cpu_affinity, __ATOMIC_RELAXED);
  uint32_t count = cpu_get_count();
  /* First round: whole idle cores. Second: any idle CPU, if @cpu is busy. */
  uint32_t steps = (load ? 2 : 1) * count;
  for (uint32_t step = 1; step < steps; step++) {
    uint32_t i = (cpu->cpu_id + step) % count;
    if (i == cpu->cpu_id ||
        (affinity && (i >= 64 || !(affinity & (1ULL << i)))))
      continue;
    struct cpu_info *c = cpu_get_info(i);
    if (!c || __atomic_load_n(&c->runnable_count, __ATOMIC_RELAXED) ||
        !sched_cpu_accepting_work(c) ||
        (step < count && !sched_core_quiet(c)) ||
        !spinlock_try_acquire(&c->queue_lock))
      continue;
    struct thread *running = c->current_thread;
    if (running && running->is_idle && sched_cpu_accepting_work(c) &&
        !__atomic_load_n(&c->runnable_count, __ATOMIC_RELAXED))
      return c;
    spinlock_release(&c->queue_lock);
  }
  return NULL;
}

void sched_deadline_expire_locked(struct cpu_info *cpu, uint64_t now,
                                  uint64_t now_ns) {
  while (cpu->deadline_leftmost &&
         rb_entry(cpu->deadline_leftmost, struct thread, deadline_node)
             ->deadline_ns <= now_ns) {
    struct thread *t =
        rb_entry(cpu->deadline_leftmost, struct thread, deadline_node);
    sched_deadline_remove_locked(cpu, t);

    if (sched_thread_killed(t)) {
      if (t->state != THREAD_ZOMBIE)
        __atomic_store_n(&t->state, sched_dead_state(t), __ATOMIC_RELEASE);
      t->wakeup_ticks = 0;
    } else if (t->state == THREAD_SLEEPING || t->state == THREAD_BLOCKED) {
      bool still_current = cpu->current_thread == t;
      t->state = still_current ? THREAD_RUNNING : THREAD_READY;
      t->wakeup_ticks = 0;
      t->ready_since_ms = still_current ? 0 : now;
      if (!still_current) {
        /* The runqueue that receives the thread is the one whose deadline
         * queue it was just popped from, but a concurrent sched_wakeup() may
         * have re-targeted it to another CPU.  Pin cpu_index to the runqueue
         * it actually lands in, otherwise a later remove_from_runqueue() /
         * sched_set_priority() operates on the wrong CPU's tree.
         * Also never insert an entity a racing wakeup already linked: a
         * second rb_insert turns the runqueue tree into a cycle. */
        if (!sched_pol_se_on_rq(&t->se)) {
          struct cpu_info *idle = sched_timer_wake_idle_cpu(cpu, t);
          struct cpu_info *dest = idle ? idle : cpu;
          __atomic_store_n(&t->cpu_index, dest->cpu_id, __ATOMIC_RELEASE);
          sched_sync_cgroup_weight(t);
          sched_pol_wake(&dest->sched_rq, &t->se);
          sched_pol_enqueue(&dest->sched_rq, &t->se);
          t->on_runqueue = true;
          sched_inc_runnable_locked(dest, t);
          if (idle) {
            bool notify = !sched_idle_poll_wake_locked(idle);
            spinlock_release(&idle->queue_lock);
            if (notify)
              sched_notify_runnable(idle);
          }
        }
      }
    } else {
      t->wakeup_ticks = 0;
    }
  }
}

#if SCHED_HRTICK
/* Never program a quantum interrupt closer than this: a tick that lands a
 * few ns before the policy sees the slice as spent would otherwise rearm for
 * the leftover sliver again and again. */
#define SCHED_HRTICK_MIN_NS 50000ULL
#endif

void sched_arm_next_deadline(struct cpu_info *cpu,
                             struct thread *next_t) {
  uint64_t now = lapic_timer_get_ms();
#if SCHED_HRTICK
  /* Sub-millisecond quantum: arm the exact end of the remaining physical
   * slice (PULSE's 250 us boost quantum would otherwise round up to 1 ms). */
  uint64_t now_ns = lapic_timer_get_ns();
  uint64_t deadline_ns = 0;
  if (next_t && !next_t->is_idle) {
    uint64_t remaining_ns =
        sched_pol_remaining_quantum_ns(&cpu->sched_rq, &next_t->se, now_ns);
    if (remaining_ns < SCHED_HRTICK_MIN_NS)
      remaining_ns = SCHED_HRTICK_MIN_NS;
    deadline_ns = now_ns + remaining_ns;
    cpu->quantum_deadline_ms = (deadline_ns + 999999ULL) / 1000000ULL;
  } else {
    cpu->quantum_deadline_ms = 0;
  }
  if (cpu->deadline_leftmost) {
    uint64_t earliest_ns =
        rb_entry(cpu->deadline_leftmost, struct thread, deadline_node)
             ->deadline_ns;
    if (!deadline_ns || earliest_ns < deadline_ns)
      deadline_ns = earliest_ns;
  }
  (void)now;
  if (deadline_ns) lapic_timer_arm_sched_ns(deadline_ns);
#else
  uint64_t deadline_ns = 0;
  if (next_t && !next_t->is_idle) {
    uint64_t remaining_ns = sched_pol_remaining_quantum_ns(
        &cpu->sched_rq, &next_t->se, lapic_timer_get_ns());
    /* Re-arm the remaining budget, not another full slice on every timer
     * interrupt. Keep the existing millisecond timer resolution. */
    uint64_t slice_ms = (remaining_ns + 999999ULL) / 1000000ULL;
    if (slice_ms < 1) slice_ms = 1;
    cpu->quantum_deadline_ms = now + slice_ms;
    deadline_ns = cpu->quantum_deadline_ms * 1000000ULL;
  } else {
    cpu->quantum_deadline_ms = 0;
  }
  if (cpu->deadline_leftmost) {
    uint64_t earliest_ns =
        rb_entry(cpu->deadline_leftmost, struct thread, deadline_node)
             ->deadline_ns;
    if (!deadline_ns || earliest_ns < deadline_ns)
      deadline_ns = earliest_ns;
  }
  if (deadline_ns) lapic_timer_arm_sched_ns(deadline_ns);
#endif
}
