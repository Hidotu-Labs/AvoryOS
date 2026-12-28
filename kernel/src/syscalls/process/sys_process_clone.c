#include "sys_process_clone_internal.h"
#define TSC_PROBES_ENABLE

#define IA32_KERNEL_GS_BASE 0xC0000102
#define IA32_FS_BASE 0xC0000100

int process_namespace_inherit(struct thread *child, struct thread *parent,
                                      struct mount_namespace *mount,
                                      struct pid_namespace *pid, uint64_t flags) {
  int err = pid_namespace_inherit(child, parent, pid, (flags & CLONE_THREAD) != 0);
  if (err) return err;
  net_namespace_inherit(child, parent);
  vfs_namespace_clone(child, parent, false);
  if (mount) vfs_namespace_install(child, mount);
  return 0;
}

/* Called before publishing a new userspace child, for fork/clone/vfork alike. */
void process_inherit_scheduler(struct thread *child,
                                       const struct thread *parent) {
  int nice = parent->nice_value;
  uint8_t policy = parent->sched_policy;
  uint8_t rt_priority = parent->sched_rt_priority;
  if (parent->sched_reset_on_fork) {
    if (policy == 1 || policy == 2) {
      policy = 0;
      rt_priority = 0;
    }
    if (nice < 0)
      nice = 0;
  }
  child->priority = process_nice_to_sched_priority(nice);
  child->static_priority = child->priority;
  child->nice_value = (int8_t)nice;
  child->sched_policy = policy;
  child->sched_rt_priority = rt_priority;
  child->sched_reset_on_fork = false;
  sched_pol_inherit(&child->se, &parent->se, nice, policy == parent->sched_policy);
}

/* Real-vfork rendezvous release (see struct thread::vfork_done). The child's
 * exec success and _exit paths call this; sched_reap_thread() calls it as a
 * backstop so a child killed any other way (SIGKILL via terminate) cannot
 * leave the parent blocked forever. The flag is set before the wakeup and the
 * child's VFORK mark cleared, so repeats and races are harmless. */
void vfork_release_parent(struct thread *child) {
  if (!child || !(child->clone_flags & CLONE_VFORK))
    return;
  struct thread *parent = child->parent;
  if (parent) {
    /* Publish completion before waking parent. sched_wakeup() takes the
     * parent's actual current runqueue lock (handling any concurrent CPU
     * migration), so calling it unconditionally pairs with vfork_wait_for_child()
     * checking vfork_done under cpu->queue_lock without ever locking a stale
     * cpu_index. */
    __atomic_store_n(&parent->vfork_release_tsc, rdtsc_fence(),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&parent->vfork_done, true, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ptrace_vfork_done(parent, child->tid);
    /* A sibling is a hint that the caller is launching a batch. A lone
     * child usually has a synchronous waiter, so keep the local handoff.
     * Never follow this unlocked hint into the mutable sibling list. */
    if (__atomic_load_n(&child->sibling_next, __ATOMIC_RELAXED) &&
        child == sched_get_current() && child->mm && child->mm != parent->mm)
      sched_wakeup_after_exec(parent);
    else
      sched_wakeup(parent);
    struct cpu_info *cpu = cpu_get_current();
    if (cpu && cpu->current_thread == child &&
        __atomic_load_n(&parent->cpu_index, __ATOMIC_RELAXED) == cpu->cpu_id)
      __atomic_store_n(&child->need_resched, true, __ATOMIC_RELEASE);
  }
  child->clone_flags &= ~CLONE_VFORK;
}

void vfork_wait_for_child(struct thread *parent) {
  TSC_BEGIN(vfork_wait);
  uint64_t released_at = 0;
  uint32_t child_tid = parent->vfork_child;
  for (;;) {
    if (__atomic_load_n(&parent->vfork_done, __ATOMIC_ACQUIRE)) {
      released_at = __atomic_load_n(&parent->vfork_release_tsc,
                                     __ATOMIC_RELAXED);
      break;
    }
    /* The flag plus one wakeup is the fast path.  Also accept the child's
     * real state: a child seen as a zombie with the parent still waiting
     * (vfork_done=0) stalled kded6 - and every D-Bus caller behind it, such
     * as plasmashell - after a posix_spawn whose execve failed. */
    if (child_tid && sched_vfork_child_settled(child_tid)) {
      released_at = __atomic_load_n(&parent->vfork_release_tsc,
                                     __ATOMIC_RELAXED);
      break;
    }
    struct cpu_info *cpu = cpu_get_current();
    hal_irq_state_t irq = hal_irq_save();
    spinlock_acquire(&cpu->queue_lock);
    __atomic_store_n(&parent->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&parent->vfork_done, __ATOMIC_ACQUIRE)) {
      __atomic_store_n(&parent->state, THREAD_RUNNING, __ATOMIC_RELEASE);
      released_at = __atomic_load_n(&parent->vfork_release_tsc,
                                     __ATOMIC_RELAXED);
      spinlock_release(&cpu->queue_lock);
      hal_irq_restore(irq);
      break;
    }
    /* Bounded block: a lost wakeup costs at most a few ticks, then the
     * child-state check above settles the rendezvous. */
    parent->wakeup_ticks = lapic_timer_get_ticks() + 5;
    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(irq);
    /* A completion after unlock makes us runnable before yield, or wakes us
     * after the switch. Spurious signal wakeups simply repeat the handshake. */
    sched_yield();
    parent->wakeup_ticks = 0;
  }
  parent->vfork_child = 0;
  uint64_t resumed_at = rdtsc_fence();
  TSC_END(vfork_wait);
  /* Separate scheduling/wakeup latency from time spent waiting for the
   * child to finish. Clamp defensively if cross-CPU TSCs are not aligned. */
  if (released_at && resumed_at >= released_at) {
    int slot = tsc_probe_register("vfork_resume");
    tsc_probe_record(slot, resumed_at - released_at);
  }

  /* Borrowing children skip their exec dump; show completed rendezvous
   * samples from the parent. This is elapsed time, not CPU time. */
  static uint32_t waits;
  uint32_t n = __atomic_add_fetch(&waits, 1, __ATOMIC_RELAXED);
#ifdef TSC_AUTO_DUMP /* off by default: ~10 KB of serial per boot */
  if (n <= 4 || n == 16 || n == 64)
    tsc_probe_dump();
#else
  (void)n;
#endif
}
// Fork child kernel thread entry point
// This function runs as a kernel thread.  When scheduled, it switches to the
// child's page table and sysrets to the user-space address where the parent
// called fork().  RAX will be 0 (child return value).
void fork_child_entry(void) {
  struct thread *self = sched_get_current();
  struct syscall_regs *child_regs = (struct syscall_regs *)self->fork_ctx;

  // Switch to the child's cloned address space if not already loaded by sched_schedule
  uint64_t current_cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
  if ((current_cr3 & CR3_ADDR_MASK) != (self->cr3 & CR3_ADDR_MASK)) {
    cpu_set_active_cr3(self->cr3);
    __asm__ volatile("mov %0, %%cr3" ::"r"(self->cr3) : "memory");
  }

  // Set TSS rsp0 so interrupts and syscalls from Ring 3 use this CPU's
  // kernel stack.
  tss_set_rsp0(cpu_get_current()->stack_top);

  // Restore user TLS bases — child inherits parent's FS_BASE (musl needs TLS)
  wrmsr(IA32_KERNEL_GS_BASE, self->gs_base);
  wrmsr(IA32_FS_BASE, self->fs_base);

  if (self->child_set_tid) {
    uint32_t visible_tid = pid_namespace_tid(self, self);
    copy_to_user((void *)self->child_set_tid, &visible_tid, sizeof(visible_tid));
    self->child_set_tid = 0;
  }

  /* Traced children must hit their initial SIGSTOP before the first
   * userspace instruction. This also drains any synchronous signal state
   * prepared while the child was unpublished. */
  signal_deliver_syscall(child_regs);

  // Jump to userspace — this never returns
  fork_return_to_userspace(child_regs);
}

/* Fork is on the critical path of every shell command (bash does fork+exec).
 * Print the cumulative probe table once a representative number of forks has
 * happened so the clone cost is visible alongside the exec sections. */
static void fork_probe_maybe_dump(void) {
  static uint32_t forks;
  uint32_t n = __atomic_add_fetch(&forks, 1, __ATOMIC_RELAXED);
#ifdef TSC_AUTO_DUMP
  if (n == 16 || n == 64)
    tsc_probe_dump();
#endif
  /* Zero-pool hit rate next to the TSC table: boot is pool-cold by
   * construction (no idle time during the exec storm), steady state should
   * show hits climbing once idle refills. Every 64th fork, additive. */
  if ((n % 64) == 0) {
    uint64_t hits = 0, misses = 0, refilled = 0;
    size_t cached = 0;
    pmm_zero_pool_stats(&hits, &misses, &refilled, &cached);
    kprintf("%s", ("[PMM] zero-pool hits="));
    kprintf("%llu", (unsigned long long)(hits));
    kprintf("%s", (" misses="));
    kprintf("%llu", (unsigned long long)(misses));
    kprintf("%s", (" refilled="));
    kprintf("%llu", (unsigned long long)(refilled));
    kprintf("%s", (" cached="));
    kprintf("%llu", (unsigned long long)((uint64_t)cached));
    kprintf("%s", ("\n"));
  }
}

/* Drop mm->lock after a fork's page-table clone. With other threads running,
 * their writable translations have to be gone before any page is replaced. */
void fork_unlock(uint64_t *pml4, struct mm_struct *mm, bool threaded) {
  spinlock_release(&mm->lock);
  if (threaded) {
    tlb_shootdown_context_for((uint64_t)pml4);
    __atomic_sub_fetch(&mm->cow_flushes, 1, __ATOMIC_RELEASE);
  }
  vmm_drain_deferred_work();
}

/* Takes mm->lock and returns with it held; end with fork_unlock(). A failed
 * page-table clone discards its partial child, so reclaim can run before
 * retrying against the current VMA tree. */
uint64_t fork_lock_and_clone(uint64_t *pml4, struct mm_struct *mm,
                                    bool *threaded) {
  for (int attempt = 0;; attempt++) {
    spinlock_acquire(&mm->lock);
    *threaded = __atomic_load_n(&mm->ref_count, __ATOMIC_ACQUIRE) > 1;
    if (*threaded)
      __atomic_add_fetch(&mm->cow_flushes, 1, __ATOMIC_ACQ_REL);
    uint64_t cr3 = vmm_clone_for_fork(pml4, &mm->vmas, *threaded);
    if (cr3 || attempt)
      return cr3;
    fork_unlock(pml4, mm, *threaded);
    vmm_defer_drain(16);
    pmm_pcp_drain_all();
    vmm_wait_for_memory();
  }
}

/* What /proc shows about the program: a forked child runs the same one until
 * it execs. Shared by fork and clone, since glibc's fork() is a clone(). */
void mm_copy_program_identity(struct mm_struct *child,
                                     const struct mm_struct *parent) {
  memcpy(child->saved_auxv, parent->saved_auxv, sizeof(child->saved_auxv));
  child->auxv_count = parent->auxv_count;
  memcpy(child->saved_cmdline, parent->saved_cmdline,
         sizeof(child->saved_cmdline));
  child->cmdline_len = parent->cmdline_len;
  child->arg_start = parent->arg_start;
  child->arg_end = parent->arg_end;
}

// sys_fork (raw handler — receives full register frame)
uint64_t sys_fork(struct syscall_regs *regs) {
  // 1. Get current parent state
  uint64_t *parent_pml4_phys = vmm_get_active_pml4();
  struct thread *parent = sched_get_current();
  if (!regs || !parent || !parent->mm)
    return (uint64_t)-22;

  if (!cgroupfs_can_fork(parent, NULL))
    return (uint64_t)-11; /* -EAGAIN */
  vmm_wait_for_memory();

  // 2. Allocate child register/mm state before acquiring parent->mm->lock,
  //    then clone the user address space and VMAs under parent->mm->lock so
  //    concurrent mmap/munmap/brk calls cannot mutate parent->mm->vmas mid-fork.
  struct syscall_regs *child_regs = kmalloc(sizeof(struct syscall_regs));
  if (!child_regs)
    return (uint64_t)(-12);
  memcpy(child_regs, regs, sizeof(struct syscall_regs));
  child_regs->rax = 0; // Child return value

  struct mm_struct *child_mm = kmalloc(sizeof(*child_mm));
  if (!child_mm) {
    kfree(child_regs);
    return (uint64_t)-12;
  }
  memset(child_mm, 0, sizeof(*child_mm));
  child_mm->nondumpable = parent->mm->nondumpable;
  child_mm->membarrier_registered = parent->mm->membarrier_registered;
  vma_list_init(&child_mm->vmas);

  bool threaded;
  TSC_BEGIN(fork_clone);
  uint64_t child_cr3 =
      fork_lock_and_clone(parent_pml4_phys, parent->mm, &threaded);
  TSC_END(fork_clone);
  /* Never publish a child that would enter fork_child_entry with CR3 == 0.
   * The VMM clone returns zero when it cannot allocate the child page tables. */
  if (!child_cr3) {
    fork_unlock(parent_pml4_phys, parent->mm, threaded);
    fork_probe_maybe_dump();
    kfree(child_mm);
    kfree(child_regs);
    return (uint64_t)-12;
  }

  TSC_BEGIN(fork_vma);
  if (!vma_list_clone(&child_mm->vmas, &parent->mm->vmas)) {
    vmm_free_user_pages_vma(child_cr3, &parent->mm->vmas);
    fork_unlock(parent_pml4_phys, parent->mm, threaded);
    fork_probe_maybe_dump();
    kfree(child_mm);
    kfree(child_regs);
    return (uint64_t)-12;
  }
  TSC_END(fork_vma);
  child_mm->brk_base = parent->mm->brk_base;
  child_mm->brk_current = parent->mm->brk_current;
  child_mm->mmap_next_addr = parent->mm->mmap_next_addr;
  child_mm->compat32 = parent->mm->compat32;
  child_mm->ref_count = 1;
  child_mm->pcid = pcid_alloc();
  spinlock_init(&child_mm->lock);
  mm_copy_program_identity(child_mm, parent->mm);
  fork_unlock(parent_pml4_phys, parent->mm, threaded);
  fork_probe_maybe_dump();

  // 4. Create a kernel thread for the child process, not yet runnable.
  TSC_BEGIN(fork_thread);
  struct thread *child =
      sched_create_clone_thread(fork_child_entry, NULL);
  if (!child) {
    kfree(child_regs);
    pcid_free(child_mm->pcid);
    vma_list_destroy(&child_mm->vmas);
    kfree(child_mm);
    vmm_free_user_pages_vma(child_cr3, &parent->mm->vmas);
    return (uint64_t)(-12);
  }

  // Clear or free the default MM allocated by sched_create_kernel_thread
  // as we're about to replace it with a cloned one.
  if (child->mm) {
    pcid_free(child->mm->pcid);
    vma_list_destroy(&child->mm->vmas);
    kfree(child->mm);
  }
  child->mm = child_mm;
  TSC_END(fork_thread);

  // 5. Configure child thread
  child->cr3 = child_cr3;
  child->is_forked_child = true;
  child->fork_ctx = child_regs;
  child->parent = parent;
  child->cpu_affinity = parent->cpu_affinity;
  process_inherit_scheduler(child, parent);
  child->oom_score_adj = parent->oom_score_adj;
  child->oom_score_adj_min = parent->oom_score_adj_min;
  uts_namespace_inherit(child, parent);
  ipc_namespace_inherit(child, parent);
  child->tgid = child->tid; // Fork creates a new process (new thread group)
  /* Linux implements fork() as a clone whose exit signal is SIGCHLD, and the
   * parent is notified through it.  Keep that visible here so the notification
   * does not depend on which entry point created the child. */
  child->clone_flags = SIGCHLD;

  // 6. Copy file descriptors from parent to child (with reference counting)
  TSC_BEGIN(fork_fds);
  if (parent) {
    if (!sched_copy_files(child, parent)) {
      while (!sched_reap_thread(child))
        sched_yield();
      return (uint64_t)-12;
    }
    memcpy(child->cwd_path, parent->cwd_path, sizeof(child->cwd_path));
    // sched_create_kernel_thread() already inherited and referenced the
    // parent's CWD. Do not take a second, unmatched reference here.
    child->cwd_node = parent->cwd_node;
    memcpy(child->signal_handlers, parent->signal_handlers,
           sizeof(child->signal_handlers));
    child->fs_base = parent->fs_base;
    child->gs_base = parent->gs_base;
  memcpy(child->compat_tls, parent->compat_tls, sizeof(child->compat_tls));
  child->compat_fs = parent->compat_fs;
  child->compat_gs = parent->compat_gs;
    child->umask = parent->umask;
    child->uid = parent->uid;
    child->gid = parent->gid;
    child->euid = parent->euid;
    child->egid = parent->egid;
    child->suid = parent->suid;
    child->sgid = parent->sgid;
    child->fsuid = parent->fsuid;
    child->fsgid = parent->fsgid;
    child->supplementary_group_count = parent->supplementary_group_count;
    memcpy(child->supplementary_groups, parent->supplementary_groups,
           sizeof(child->supplementary_groups));
    child->ctty = (parent->ctty && vfs_node_is_alive(parent->ctty)) ? parent->ctty : NULL; // Inherit controlling terminal

    // Inherit comm name — forked child keeps the parent's name until exec
    memcpy(child->comm, parent->comm, sizeof(child->comm));
      memcpy(child->exe_path, parent->exe_path, sizeof(child->exe_path));
    uname_policy_on_fork(child, parent);

    // Inherit alternate signal stack
    child->ss_sp = parent->ss_sp;
    child->ss_size = parent->ss_size;
    child->ss_flags = parent->ss_flags;

#if SYSCALL_LOG == 2 || SYSCALL_LOG == 3
    child->trace_syscalls = parent->trace_syscalls;
#endif
  }
  TSC_END(fork_fds);

  // 8. Enqueue child only after its address space and inherited state are set.
  // Keep the return value independent of the child allocation in case it exits
  // quickly after being scheduled.
  int ns_error = process_namespace_inherit(child, parent, NULL, NULL, 0);
  if (ns_error) {
    while (!sched_reap_thread(child))
      sched_yield();
    return (uint64_t)ns_error;
  }
  uint32_t child_tid = pid_namespace_tid(parent, child);
  capability_inherit(child, parent);
  seccomp_inherit(child, parent);
  fpu_copy_thread(child, parent);
  /* Set before the child is visible: until its libc set the mask itself, a
   * signal the parent keeps blocked would run its handler early. */
  child->signal_mask = parent->signal_mask;
  ptrace_fork_event(regs, child, child_tid, SIGCHLD);
  thread_update_fastpath_state(child);
  cgroupfs_fork(parent, child);
  sched_enqueue_thread(child, NULL);

  // 9. Return child PID to parent
  return child_tid;
}
