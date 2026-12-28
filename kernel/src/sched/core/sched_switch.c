#include "sched_internal.h"
static struct thread *sched_power_freeze_owner;

__attribute__((optimize("O3"))) void sched_enqueue_thread(struct thread *t, struct cpu_info *explicit_cpu) {
  if (!t || t->is_idle || t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE ||
      sched_thread_killed(t))
    return;

  uint64_t affinity = __atomic_load_n(&t->cpu_affinity, __ATOMIC_RELAXED);
  if (!affinity)
    affinity = ~0ULL;

  struct cpu_info *target_cpu = NULL;
  if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
    target_cpu = cpu_get_info(__atomic_load_n(&t->cpu_index, __ATOMIC_ACQUIRE));
  } else if (explicit_cpu && sched_cpu_accepting_work(explicit_cpu) &&
             (affinity & (1ULL << explicit_cpu->cpu_id))) {
    target_cpu = explicit_cpu;
  } else {
    int pref_node = -1;
    if (t->numa_policy.mode != MPOL_DEFAULT) {
      pref_node = mempolicy_select_node(&t->numa_policy, 0);
    }
    target_cpu = sched_least_loaded_cpu(affinity, pref_node, NULL);
  }

  if (!sched_cpu_accepting_work(target_cpu)) {
    target_cpu = cpu_get_bsp();
  }

  hal_irq_state_t irq_flags = hal_irq_save();
  spinlock_acquire(&target_cpu->queue_lock);

  // A CPU can be taken offline for a system sleep transition after placement
  // selected it but before this queue lock was acquired. Recheck under the
  // lock and redirect the task instead of leaving work on a parked runqueue.
  if (!sched_cpu_accepting_work(target_cpu)) {
    spinlock_release(&target_cpu->queue_lock);
    target_cpu = cpu_get_bsp();
    if (!sched_cpu_accepting_work(target_cpu)) {
      hal_irq_restore(irq_flags);
      return;
    }
    spinlock_acquire(&target_cpu->queue_lock);
  }

  if (t->on_runqueue || sched_pol_se_on_rq(&t->se)) {
    spinlock_release(&target_cpu->queue_lock);
    hal_irq_restore(irq_flags);
    return;
  }

  t->ready_since_ms = lapic_timer_get_ms();
  sched_sync_cgroup_weight(t);
  if (!sched_pol_se_initialized(&t->se))
    sched_pol_place_new(&target_cpu->sched_rq, &t->se);
  else
    sched_pol_wake(&target_cpu->sched_rq, &t->se);
  sched_pol_enqueue(&target_cpu->sched_rq, &t->se);
  t->on_runqueue = true;
  if (t->state == THREAD_READY || t->state == THREAD_RUNNING)
    sched_inc_runnable_locked(target_cpu, t);

  __atomic_store_n(&t->cpu_index, target_cpu->cpu_id, __ATOMIC_RELEASE);

  struct thread *running = target_cpu->current_thread;
  bool kick_cpu = !running || running == target_cpu->idle_thread || running->is_idle ||
                  sched_pol_should_preempt(&target_cpu->sched_rq, &running->se,
                                           &t->se, lapic_timer_get_ns());
  spinlock_release(&target_cpu->queue_lock);

  if (kick_cpu)
    sched_notify_runnable(target_cpu);

  /* Restore the caller's interrupt state: some callers (wait-queue wakes from
   * IRQ context) enter with IF=0, and unconditionally enabling here left an
   * interrupt window inside their critical section. */
  hal_irq_restore(irq_flags);
}

/* Flush the indirect branch predictors (IBPB) when one user context could
 * steer the speculation of the next. The barrier costs about 2 us, more than
 * the rest of a switch, so it is limited to changes that cross a protection
 * boundary: a different user, or a task on either side that asked for it with
 * PR_SPEC_INDIRECT_BRANCH or hides itself with PR_SET_DUMPABLE 0. Linux's
 * default covers the prctl only. spectre_v2_user=on flushes on every change of
 * address space. Kernel threads do not run user branches and are skipped, so
 * returning to the same process after idle needs no barrier either. */
static inline void sched_branch_barrier(struct cpu_info *cpu,
                                        const struct thread *next) {
  if (!cpu_has_ibpb_flag || !next->cr3)
    return;
  uint64_t root = next->cr3 & CR3_ADDR_MASK;
  uint64_t ids = ((uint64_t)next->uid << 32) | next->euid;
  bool strict = next->spec_indirect_branch != 0 ||
                (next->mm && next->mm->nondumpable);
  if ((root != cpu->branch_root || ids != cpu->branch_ids) &&
      (cpu_ibpb_always || ids != cpu->branch_ids || strict ||
       cpu->branch_strict))
    wrmsr(IA32_PRED_CMD, PRED_CMD_IBPB);
  cpu->branch_root = root;
  cpu->branch_ids = ids;
  cpu->branch_strict = strict;
}

__attribute__((optimize("O3"))) void sched_schedule(bool voluntary_yield) {
  /* Preserve the caller's IF state across a schedule. Timer/IPI handlers
   * enter with IF clear and must keep it clear until their ISR epilogue has
   * finished; a syscall or voluntary yield may have entered with IF set. Each
   * suspended scheduler continuation keeps its own value on its thread stack. */
  hal_irq_state_t irq_flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu->current_thread) {
    hal_irq_restore(irq_flags);
    return;
  }

  struct thread *prev = cpu->current_thread;
  kstack_check_live(prev);

  /* The S3 initiator stays on the BSP while devices are quiesced. Do not
   * switch it out on a timer/yield; callbacks must use interruptible polling
   * rather than blocking on another schedulable thread during this phase. */
  struct thread *freeze_owner =
      __atomic_load_n(&sched_power_freeze_owner, __ATOMIC_ACQUIRE);
  if (freeze_owner) {
    if (prev == freeze_owner) {
      if (prev->state == THREAD_BLOCKED || prev->state == THREAD_SLEEPING) {
        prev->state = THREAD_RUNNING;
        prev->wakeup_ticks = 0;
      }
      if (prev->state == THREAD_RUNNING || prev->state == THREAD_READY) {
        lapic_timer_arm_at(lapic_timer_get_ms() + LAPIC_SCHED_QUANTUM_MS);
        hal_irq_restore(irq_flags);
        return;
      }
    } else if (prev->is_idle) {
      lapic_timer_arm_at(lapic_timer_get_ms() + LAPIC_SCHED_QUANTUM_MS);
      hal_irq_restore(irq_flags);
      return;
    }
  }

  /* An exiting thread publishes ZOMBIE/DEAD before it has notified its
   * parent (SIGCHLD, parent wake, pidfd, cgroup events).  Switching it out
   * there parked it forever, because ZOMBIE/DEAD is never re-queued, and the
   * parent was never told: sudo's pty monitor then hung with a <defunct>
   * command.  Keep it running until process_do_exit() clears the flag right
   * before its final yield; the window is a few notifications long. */
  if (__builtin_expect(__atomic_load_n(&prev->exit_finishing, __ATOMIC_ACQUIRE), 0) &&
      (prev->state == THREAD_ZOMBIE || prev->state == THREAD_DEAD)) {
    lapic_timer_arm_at(lapic_timer_get_ms() + LAPIC_SCHED_QUANTUM_MS);
    hal_irq_restore(irq_flags);
    return;
  }

  spinlock_acquire(&cpu->queue_lock);

  uint64_t now = lapic_timer_get_ms();
  uint64_t now_ns = lapic_timer_get_ns();
  sched_cputime_account_locked(cpu, CPUTIME_SWITCH);

  if ((prev->state == THREAD_SLEEPING || prev->state == THREAD_BLOCKED) &&
      prev->wakeup_ticks) {
    if (sched_wakeup_due_ns(prev) <= now_ns) {
      prev->state = THREAD_RUNNING;
      prev->wakeup_ticks = 0;
    } else {
      sched_deadline_insert_locked(cpu, prev);
    }
  }
  sched_deadline_expire_locked(cpu, now, now_ns);

  /* Fast-path: single runnable task on this core. Zero tree overhead.
   * Only applicable on non-voluntary preemption/ticks. */
  if (!voluntary_yield && prev->state == THREAD_RUNNING && !prev->is_idle &&
      sched_pol_rq_nr_running(&cpu->sched_rq) == 0 &&
      !cgroupfs_is_throttled_or_frozen(prev, now_ns) &&
      !sched_affinity_must_evict(prev, cpu)) {
    /* This core runs one CPU-bound thread and has nothing queued, so the
     * idle steal further down is never reached. Tasks queued behind a busy
     * neighbour then wait for that neighbour's slice on every tick. Pull one
     * from the busiest core here; if something arrived, fall through and
     * dispatch it instead of keeping prev. */
    if (__atomic_load_n(&sched_steal_donor_mask, __ATOMIC_RELAXED) != 0 &&
        sched_should_try_steal(cpu, now)) {
      spinlock_release(&cpu->queue_lock);
      sched_steal_one_task(cpu, true);
      spinlock_acquire(&cpu->queue_lock);
    }
    if (sched_pol_rq_nr_running(&cpu->sched_rq) == 0) {
      sched_pol_account_curr(&cpu->sched_rq, now_ns);
      sched_pol_single_task_tick(&cpu->sched_rq, &prev->se);
      prev->runtime_total = sched_pol_se_sum_exec_ns(&prev->se) / 1000000ULL;
      sched_arm_next_deadline(cpu, prev);
      spinlock_release(&cpu->queue_lock);
      hal_irq_restore(irq_flags);
      return;
    }
    now = lapic_timer_get_ms();
    now_ns = lapic_timer_get_ns();
  }

  if (!prev->is_idle) {
    sched_pol_account_curr(&cpu->sched_rq, now_ns);
    prev->runtime_total = sched_pol_se_sum_exec_ns(&prev->se) / 1000000ULL;
    if (prev->state == THREAD_BLOCKED || prev->state == THREAD_SLEEPING)
      sched_pol_block(&cpu->sched_rq, &prev->se);
    sched_pol_put_prev(&cpu->sched_rq, &prev->se);
  }

  if (!prev->is_idle && sched_thread_killed(prev) &&
      prev->state != THREAD_ZOMBIE) {
    __atomic_store_n(&prev->state, sched_dead_state(prev), __ATOMIC_RELEASE);
  }
  if (prev->state == THREAD_ZOMBIE || prev->state == THREAD_DEAD) {
    sched_deadline_remove_locked(cpu, prev);
    if (sched_pol_se_on_rq(&prev->se)) {
      sched_pol_dequeue(&cpu->sched_rq, &prev->se);
      prev->on_runqueue = false;
    }
    sched_dec_runnable_locked(cpu);
  } else if (prev->state == THREAD_BLOCKED || prev->state == THREAD_SLEEPING) {
    if (sched_pol_se_on_rq(&prev->se)) {
      sched_pol_dequeue(&cpu->sched_rq, &prev->se);
      prev->on_runqueue = false;
    }
    sched_dec_runnable_locked(cpu);
  } else {
    /* prev is still running or ready */
    if (!prev->is_idle && !sched_pol_se_on_rq(&prev->se)) {
      sched_pol_prepare_requeue(&cpu->sched_rq, &prev->se, voluntary_yield);
      __atomic_store_n(&prev->cpu_index, cpu->cpu_id, __ATOMIC_RELEASE);
      sched_sync_cgroup_weight(prev);
      sched_pol_enqueue(&cpu->sched_rq, &prev->se);
      prev->on_runqueue = true;
    }
  }

  /* Work-stealing: if this core has no runnable tasks, try pulling one off-CPU
   * task from a busy core before falling back to the idle thread. Never drop
   * queue_lock while prev is BLOCKED/SLEEPING/ZOMBIE/DEAD: a concurrent
   * wakeup would see current_thread == prev and skip enqueuing it. */
  if (sched_pol_rq_nr_running(&cpu->sched_rq) == 0 &&
      (prev->is_idle || prev->state == THREAD_RUNNING ||
       prev->state == THREAD_READY) &&
      __atomic_load_n(&sched_steal_donor_mask, __ATOMIC_RELAXED) != 0) {
    if (__atomic_load_n(&sched_steal_donor_mask, __ATOMIC_RELAXED) != 0 &&
        sched_should_try_steal(cpu, now)) {
      spinlock_release(&cpu->queue_lock);
      sched_steal_one_task(cpu, false);
      spinlock_acquire(&cpu->queue_lock);
      now = lapic_timer_get_ms();
      now_ns = lapic_timer_get_ns();
      sched_deadline_expire_locked(cpu, now, now_ns);
    }
  }

  // 2. Select next eligible task.
  sched_entity_t *next_se;
  struct thread *next_t = NULL;
  struct thread *throttled_head = NULL;
  uint64_t earliest_unthrottle_ns = UINT64_MAX;
  while ((next_se = sched_pol_pick(&cpu->sched_rq)) != NULL) {
    struct thread *candidate = rb_entry(next_se, struct thread, se);
    uint8_t state = __atomic_load_n(&candidate->state, __ATOMIC_ACQUIRE);
    if (state != THREAD_DEAD && state != THREAD_ZOMBIE &&
        !sched_thread_killed(candidate)) {
      /* Its affinity excludes this CPU (e.g. sched_setaffinity on a running
       * thread, or a wake that raced its on_cpu tail): set it aside and let
       * sched_drain_affinity_evictions() move it after the switch. */
      if (__builtin_expect(sched_affinity_must_evict(candidate, cpu), 0)) {
        sched_pol_dequeue(&cpu->sched_rq, &candidate->se);
        candidate->rq_next = throttled_head;
        throttled_head = candidate;
        __atomic_store_n(&cpu->affinity_evict_pending, true, __ATOMIC_RELAXED);
        continue;
      }
      uint64_t until_ns = cgroupfs_throttle_until_ns(candidate, now_ns);
      if (until_ns != 0) {
        sched_pol_dequeue(&cpu->sched_rq, &candidate->se);
        candidate->rq_next = throttled_head;
        throttled_head = candidate;
        if (until_ns != UINT64_MAX && until_ns < earliest_unthrottle_ns)
          earliest_unthrottle_ns = until_ns;
        continue;
      }
      next_t = candidate;
      break;
    }

    sched_deadline_remove_locked(cpu, candidate);
    sched_pol_dequeue(&cpu->sched_rq, &candidate->se);
    candidate->on_runqueue = false;
    sched_dec_runnable_locked(cpu);
  }
  while (throttled_head) {
    struct thread *ti = throttled_head;
    throttled_head = ti->rq_next;
    ti->rq_next = NULL;
    sched_pol_enqueue(&cpu->sched_rq, &ti->se);
  }

  // 3. Perform the switch
  if (!next_t) {
    next_t = cpu->idle_thread;
  }

  if (next_t && !next_t->is_idle) {
    next_t->ready_since_ms = 0;
    sched_pol_dispatch(&cpu->sched_rq, &next_t->se, now_ns);
    next_t->on_runqueue = false;
  }

  sched_arm_next_deadline(cpu, next_t);
  if (next_t && next_t->is_idle && earliest_unthrottle_ns != UINT64_MAX &&
      earliest_unthrottle_ns > now_ns) {
    uint64_t wait_ms = (earliest_unthrottle_ns - now_ns + 999999ULL) / 1000000ULL;
    if (wait_ms < 1)
      wait_ms = 1;
    lapic_timer_rearm_if_earlier(now + wait_ms);
  }

  if (next_t && next_t != prev) {
    if (!prev->is_idle && prev->state == THREAD_RUNNING) {
      prev->state = THREAD_READY;
      prev->ready_since_ms = now;
    }
    next_t->state = THREAD_RUNNING;
    __atomic_store_n(&next_t->has_started, true, __ATOMIC_RELEASE);
    /* Mark next_t on_cpu before releasing queue_lock.  prev->on_cpu and
     * cpu->switching_from are cleared inside switch_context (switch.asm) ONLY
     * after prev->rsp is saved and the CPU has switched to next_t->rsp, so
     * another CPU can never steal or dispatch prev while its stack is still
     * in use here. */
    __atomic_store_n(&next_t->on_cpu, true, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->switching_from, prev, __ATOMIC_RELEASE);
    fpu_switch_to(next_t);
    __atomic_store_n(&cpu->current_thread, next_t, __ATOMIC_SEQ_CST);

    cpu->stack_top = (next_t->stack_base + next_t->stack_size) & ~0xFULL;
    tss_set_rsp0(cpu->stack_top);

    /* Lazy CR3 + PCID-aware context switch:
     *
     * Case 1: next_t is a kernel/idle thread (cr3 == 0).
     *   Keep whatever CR3 is loaded.  There is no user TLB to flush and
     *   reloading kernel_cr3 would pointlessly evict every cached user
     *   translation, causing a full TLB miss burst on the next user switch.
     *
     * Case 2: next_t is a user process with the *same* CR3 as prev.
     *   Nothing to do — already using the right page tables.
     *
     * Case 3: Different user CR3.
     *   If PCID is available and this CPU already has the PCID entry warm,
     *   use CR3_NOFLUSH (bit 63) to avoid evicting all translations for
     *   this address space from the TLB.  Otherwise flush and mark cached.
     */
    if (next_t->cr3) {
      uint64_t current_cr3;
      __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
      uint64_t cur_base = current_cr3 & CR3_ADDR_MASK;
      uint64_t nxt_base = next_t->cr3  & CR3_ADDR_MASK;
      if (cur_base != nxt_base) {
        if (cpu_has_pcid() && next_t->mm && next_t->mm->pcid) {
          uint16_t pcid = next_t->mm->pcid;
          uint64_t cr3_val = nxt_base | pcid;
          if (cpu_pcid_is_cached(cpu, pcid)) {
            /* PCID already warm on this CPU — suppress TLB flush */
            cr3_val |= CR3_NOFLUSH;
          } else {
            /* First time running this PCID on this CPU — flushing load */
            cpu_pcid_mark_cached(cpu, pcid);
          }
          cpu_set_active_cr3(cr3_val);
          __asm__ volatile("mov %0, %%cr3" ::"r"(cr3_val) : "memory");
        } else {
          /* No PCID support — plain flushing CR3 load */
          cpu_set_active_cr3(nxt_base);
          __asm__ volatile("mov %0, %%cr3" ::"r"(nxt_base) : "memory");
        }
      }
    } else {
      /* Switching to kernel/idle thread (cr3 == 0).
       * Must reload kernel_cr3 if not already using it.
       * If an idle CPU or kthread were to keep a user process's CR3,
       * that process's address space can be concurrently freed or unmapped
       * by another CPU, leaving this CPU running on a freed PML4. Any subsequent
       * access or interrupt would fault on freed page tables -> triple fault.
       */
      uint64_t current_cr3;
      __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
      if ((current_cr3 & CR3_ADDR_MASK) != (cpu->kernel_cr3 & CR3_ADDR_MASK)) {
        cpu_set_active_cr3(cpu->kernel_cr3);
        __asm__ volatile("mov %0, %%cr3" ::"r"(cpu->kernel_cr3) : "memory");
      }
    }
    if (prev && prev->mm) {
      /* FSGSBASE is enabled for user mode, so a native process can update
       * its TLS bases with WRFSBASE/WRGSBASE without entering the kernel.
       * Save the live values on every switch, not only for compat tasks, or
       * a preempted thread can resume with stale TLS and corrupt its runtime
       * state.  While in the kernel, SWAPGS has put the user GS base in
       * IA32_KERNEL_GS_BASE (0xC0000102). */
      if (prev->mm->compat32) {
        __asm__ volatile("mov %%fs, %0" : "=rm"(prev->compat_fs));
        __asm__ volatile("mov %%gs, %0" : "=rm"(prev->compat_gs));
      }
      if (cpu_has_fsgsbase_fast()) {
        prev->fs_base = rdfsbase();
      } else {
        prev->fs_base = rdmsr(0xC0000100);
      }
      prev->gs_base = rdmsr(0xC0000102);
    }

    /* Only update GDT TLS descriptors if either outgoing or incoming thread
     * has active compat descriptors. Normal 64-bit processes have all zeroes. */
    if ((prev && (prev->compat_tls[0] || prev->compat_tls[1] || prev->compat_tls[2])) ||
        next_t->compat_tls[0] || next_t->compat_tls[1] || next_t->compat_tls[2]) {
      gdt_set_compat_tls(next_t->compat_tls);
    }

    /* Reloading %fs/%gs selectors resets active GS base to 0, requiring slow
     * rdmsr/wrmsr of IA32_GS_BASE (0xC0000101). Pure 64-bit threads keep both
     * selectors at 0, so only reload when switching to/from 32-bit compat selectors. */
    if ((prev && (prev->compat_fs != 0 || prev->compat_gs != 0)) ||
        next_t->compat_fs != 0 || next_t->compat_gs != 0) {
      uint64_t kernel_gs = rdmsr(0xC0000101);
      uint16_t fs = next_t->compat_fs, gs = next_t->compat_gs;
      __asm__ volatile("mov %0, %%fs; mov %1, %%gs" :: "rm"(fs), "rm"(gs) : "memory");
      wrmsr(0xC0000101, kernel_gs);
    }

    /* 32-bit code uses the DS and ES descriptors, unlike 64-bit code. A CPU
     * that has only run kernel threads still holds the kernel data selector
     * there, and IRETQ to ring 3 replaces such a selector with null, so the
     * thread's next memory access takes a #GP. fork_return_to_userspace loads
     * them on the syscall path; a thread that migrates and returns through an
     * interrupt needs them loaded here. */
    if (next_t->mm && next_t->mm->compat32) {
      __asm__ volatile("mov %0, %%ds; mov %0, %%es" :: "r"((uint32_t)0x2b) : "memory");
    }

    /* Set TLS base for the incoming thread with hardware FSGSBASE fast-path.
     * Always write on switch because a migrated thread's fs_base may differ
     * from what this CPU last loaded. */
    if (cpu_has_fsgsbase_fast()) {
      wrfsbase(next_t->fs_base);
    } else {
      wrmsr(0xC0000100, next_t->fs_base);
    }

    /* IA32_KERNEL_GS_BASE (0xC0000102) holds user GS base while in ring 0.
     * Since prev->gs_base was just read from this CPU's MSR above, if next_t
     * has the exact same gs_base (0 for 99.9% of processes), writing it again
     * is redundant and costs ~150-250 cycles. Only write when it changes. */
    if (!prev || !prev->mm || next_t->gs_base != prev->gs_base) {
      wrmsr(0xC0000102, next_t->gs_base);
    }

    if (cpu_has_pku_flag) {
      if (prev && prev->mm)
        prev->pkru = rdpkru();
      if (!prev || !prev->mm || next_t->pkru != prev->pkru)
        wrpkru(next_t->pkru);
    }

    sched_branch_barrier(cpu, next_t);

    spinlock_release(&cpu->queue_lock);
    switch_context(prev, next_t);
    /* Resumed (possibly on another CPU): the outgoing thread's on_cpu is
     * clear now, so a thread set aside for affinity can be moved. */
    sched_drain_affinity_evictions(cpu_get_current());
  } else {
    spinlock_release(&cpu->queue_lock);
    sched_drain_affinity_evictions(cpu);
  }

  hal_irq_restore(irq_flags);
}

/* CLOCK_THREAD_CPUTIME_ID for the caller: the policy's nanosecond runtime
 * plus the running tail, instead of tick-sampled whole milliseconds. */
uint64_t sched_current_runtime_ns(void) {
  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  struct thread *t = cpu ? cpu->current_thread : NULL;
  uint64_t ns = 0;
  if (t && !t->is_idle)
    ns = sched_pol_se_runtime_now_ns(&cpu->sched_rq, &t->se,
                                     lapic_timer_get_ns());
  hal_irq_restore(flags);
  return ns;
}

__attribute__((optimize("O3"))) void sched_yield(void) {
  sched_drain_defer_backlog();
  sched_schedule(false);
}

__attribute__((optimize("O3"))) void sched_yield_user(void) {
  sched_drain_defer_backlog();
  sched_schedule(true);
}

bool sched_power_freeze_current(void) {
  hal_irq_state_t irq_flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  struct thread *current = cpu ? cpu->current_thread : NULL;
  if (!current || current->is_idle || current->state != THREAD_RUNNING ||
      __atomic_load_n(&sched_power_freeze_owner, __ATOMIC_ACQUIRE)) {
    hal_irq_restore(irq_flags);
    return false;
  }
  __atomic_store_n(&sched_power_freeze_owner, current, __ATOMIC_RELEASE);
  hal_irq_restore(irq_flags);
  return true;
}

void sched_power_thaw_current(void) {
  __atomic_store_n(&sched_power_freeze_owner, NULL, __ATOMIC_RELEASE);
}

void sched_resume_from_s3(void) {
  uint64_t now_ms = lapic_timer_get_ms();
  uint64_t now_ns = lapic_timer_get_ns();
  uint32_t count = cpu_get_count();

  for (uint32_t i = 0; i < count; i++) {
    struct cpu_info *cpu = cpu_get_info(i);
    if (!cpu || __atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE) == CPU_STATUS_OFFLINE)
      continue;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&cpu->queue_lock);
    sched_cputime_reset_locked(cpu);
    sched_pol_resume_exec_start(&cpu->sched_rq,
                                cpu->current_thread ? &cpu->current_thread->se : NULL,
                                now_ns);
    sched_deadline_expire_locked(cpu, now_ms, now_ns);
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(flags);
  }

  struct cpu_info *self = cpu_get_current();
  if (self) {
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&self->queue_lock);
    sched_arm_next_deadline(self, self->current_thread);
    spinlock_release(&self->queue_lock);
    hal_irq_restore(flags);
  }
}

/* Priority-ceiling protocol for kernel locks that may sleep with ownership.
 * Keep a resumed owner dispatchable even when userland marked it nice 19 and
 * its home CPU runs a nice -20 task. Started continuations remain CPU-local. */
static void sched_critical_change(bool enter) {
  struct cpu_info *cpu = cpu_get_current();
  struct thread *t = cpu ? cpu->current_thread : NULL;
  if (!t || t->is_idle)
    return;
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&cpu->queue_lock);
  sched_entity_t *se = &t->se;
  sched_pol_account_curr(&cpu->sched_rq, lapic_timer_get_ns());
#if defined(SCHED_POLICY_BACKEND_PULSE)
  int next_nice = t->nice_value;
  bool will_enter = enter && se->critical_depth == 0;
  bool will_exit = !enter && se->critical_depth == 1;
  int eff_nice = will_enter ? -20 : (will_exit ? next_nice : (se->critical_depth ? -20 : next_nice));
  uint32_t eff_w = cgroupfs_effective_cpu_weight(t, nice_to_weight(eff_nice));
  pulse_critical_change(&cpu->sched_rq, se, enter, eff_w);
#else
  bool change = false;
  if (enter) {
    if (se->critical_depth != UINT16_MAX)
      change = se->critical_depth++ == 0;
  } else if (se->critical_depth) {
    change = --se->critical_depth == 0;
  }
  if (change) {
    bool queued = se->on_rq;
    if (queued) eevdf_dequeue_entity(&cpu->eevdf, se);
    se->vruntime = cpu->eevdf.vtime;
    se->lag = 0;
    eevdf_set_nice(se, se->nice_value);
    sched_sync_cgroup_weight(t);
    if (queued) eevdf_enqueue_entity(&cpu->eevdf, se);
  }
#endif
  spinlock_release(&cpu->queue_lock);
  hal_irq_restore(flags);
}

void sched_nap_tick(struct thread *self) {
  self->wakeup_ticks = lapic_timer_get_ticks() + 1;
  __typeof__(self->state) running = THREAD_RUNNING;
  __atomic_compare_exchange_n(&self->state, &running, THREAD_SLEEPING, false,
                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  sched_yield();
}

/* The caller has been killed and owns nothing. Its state must say so before it
 * yields: with nothing else to run, a yield of a running thread returns. */
static void __attribute__((noreturn)) sched_die(struct thread *t) {
  for (;;) {
    if (t->state != THREAD_ZOMBIE)
      __atomic_store_n(&t->state, sched_dead_state(t), __ATOMIC_RELEASE);
    sched_yield();
  }
}

/* The count goes up before `killed` and `hold_stop` are read, and the killer
 * sets those before it reads the count. One side always sees the other, so a
 * thread is never marked dead after it has entered a hold. */
void sched_hold_enter(void) {
  struct thread *t = sched_get_current();
  if (!t || t->is_idle)
    return;
  for (;;) {
    if (__atomic_add_fetch(&t->kernel_hold, 1, __ATOMIC_SEQ_CST) > 1)
      return;
    bool killed = __atomic_load_n(&t->killed, __ATOMIC_SEQ_CST);
    if (!killed && !__atomic_load_n(&t->hold_stop, __ATOMIC_SEQ_CST))
      return;
    /* A file call that is allowed to finish needs its storage too. */
    if (t->file_hold &&
        !__atomic_load_n(&t->file_hold_expired, __ATOMIC_SEQ_CST))
      return;
    /* With interrupts off the caller cannot sleep, so nothing can switch it
     * out inside the hold either. A thread past its exit point must finish. */
    if (!hal_irq_enabled() ||
        __atomic_load_n(&t->exit_finishing, __ATOMIC_ACQUIRE))
      return;
    __atomic_sub_fetch(&t->kernel_hold, 1, __ATOMIC_SEQ_CST);
    if (killed)
      sched_die(t);
    else
      sched_nap_tick(t);
  }
}

void sched_hold_exit(void) {
  struct thread *t = sched_get_current();
  if (!t || t->is_idle || !t->kernel_hold)
    return;
  __atomic_sub_fetch(&t->kernel_hold, 1, __ATOMIC_SEQ_CST);
}

bool sched_file_hold_enter(void) {
  struct thread *t = sched_get_current();
  if (!t || t->is_idle || t->file_hold)
    return false;
  for (;;) {
    __atomic_store_n(&t->file_hold, true, __ATOMIC_SEQ_CST);
    bool killed = __atomic_load_n(&t->killed, __ATOMIC_SEQ_CST);
    if (__builtin_expect(!killed && !__atomic_load_n(&t->hold_stop,
                                                     __ATOMIC_SEQ_CST), 1))
      return true;
    if (t->kernel_hold || !hal_irq_enabled() ||
        __atomic_load_n(&t->exit_finishing, __ATOMIC_ACQUIRE))
      return true;
    __atomic_store_n(&t->file_hold, false, __ATOMIC_SEQ_CST);
    if (killed)
      sched_die(t);
    else
      sched_nap_tick(t);
  }
}

void sched_file_hold_exit(void) {
  struct thread *t = sched_get_current();
  if (!t)
    return;
  /* A kill that is missed here takes effect at its reschedule interrupt. */
  __atomic_store_n(&t->file_hold, false, __ATOMIC_RELEASE);
  if (__builtin_expect(sched_thread_killed(t), 0) && hal_irq_enabled())
    sched_die(t);
}

void sched_critical_enter(void) {
  sched_hold_enter();
  sched_critical_change(true);
}
void sched_critical_exit(void) {
  sched_critical_change(false);
  sched_hold_exit();
}

/*
 * Deferred preemption point.
 *
 * sched_wakeup()/sched_enqueue_thread() set need_resched on whatever thread is
 * running on this CPU when a more eligible thread becomes runnable here.  That
 * is only a request: the CPU is handed over at the next safe boundary, which is
 * what this function is for.  Callers must have already issued their EOI,
 * because switching away here can keep the vector in-service for a long time
 * (see ipi_reschedule_handler).
 *
 * Kernel callers must be returning to an IRQ-enabled context. Atomic KPI
 * sections and nested interrupt contexts retain the request until safe.
 */
__attribute__((optimize("O3"))) void sched_check_resched(bool to_user) {
  (void)to_user;
  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || !cpu->current_thread)
    goto out;

  struct thread *t = cpu->current_thread;
  bool killed = sched_thread_killed(t);
  if (!killed && !__atomic_load_n(&t->need_resched, __ATOMIC_ACQUIRE))
    goto out;

  uint8_t state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
  if (killed && state != THREAD_ZOMBIE) {
    __atomic_store_n(&t->state, sched_dead_state(t), __ATOMIC_RELEASE);
    state = sched_dead_state(t);
  }
  bool terminal = state == THREAD_DEAD || state == THREAD_ZOMBIE;
  if (state != THREAD_RUNNING && !terminal)
    goto out;

  /* Even terminal threads cannot abandon a CPU pin or an outer handler. */
  extern bool linuxkpi_preempt_allowed(void) __attribute__((weak));
  if (t->kpi_irq_depth || t->kpi_softirq_depth ||
      (linuxkpi_preempt_allowed && !linuxkpi_preempt_allowed()))
    goto out;

  if (__atomic_load_n(&cpu->switching_from, __ATOMIC_ACQUIRE))
    goto out;

  __atomic_store_n(&t->need_resched, false, __ATOMIC_RELEASE);
  sched_yield();
out:
  hal_irq_restore(flags);
}
