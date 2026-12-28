#include "sys_process_clone_internal.h"

/* cgroup_dir: clone3(CLONE_INTO_CGROUP) target, already validated; NULL
 * makes a new process inherit its parent's cgroup. */
static uint64_t sys_clone_internal(struct syscall_regs *regs, uint64_t flags,
                                   uint64_t child_stack, uint64_t ptid,
                                   uint64_t ctid, uint64_t newtls,
                                   uint64_t pidfd_slot, vfs_node_t *cgroup_dir) {
  struct thread *parent = sched_get_current();
  if (!parent || !parent->mm)
    return (uint64_t)-22;
  vmm_wait_for_memory();

  uint32_t compat_entry = 0, compat_base = 0;
  uint64_t compat_descriptor = 0;
  bool compat_tls = parent->seccomp_compat_dispatch && (flags & CLONE_SETTLS);
  if (compat_tls) {
    extern int compat_clone_tls(uint64_t, uint32_t *, uint32_t *, uint64_t *);
    int error = compat_clone_tls(newtls, &compat_entry, &compat_base, &compat_descriptor);
    if (error) return (uint64_t)(int64_t)error;
  }

  /* Linux clone flag dependencies. */
  if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM))
    return (uint64_t)-22;
  if (!(flags & CLONE_THREAD) && !cgroupfs_can_fork(parent, cgroup_dir))
    return (uint64_t)-11; /* -EAGAIN */
  if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND))
    return (uint64_t)-22;
  /* Reject combined sandbox requests until every requested namespace exists.
   * In particular, accepting NEWNS with a global mount table is not safe. */
  /* CLONE_NEWCGROUP is a no-op here; see sys_unshare. */
  if (flags & CLONE_NEWTIME)
    return (uint64_t)-1; // EPERM
  if ((flags & CLONE_NEWIPC) && (flags & CLONE_SYSVSEM)) return (uint64_t)-22;
  if ((flags & CLONE_NEWPID) && (flags & (CLONE_THREAD | CLONE_PARENT))) return (uint64_t)-22;
  if ((flags & CLONE_NEWNS) && (flags & CLONE_FS)) return (uint64_t)-22;
  /* The child's new user namespace grants it the capabilities for namespaces
   * it creates, so the check only applies without CLONE_NEWUSER. */
  struct user_namespace *new_user __attribute__((cleanup(user_namespace_cleanup))) = NULL;
  if (flags & CLONE_NEWUSER) {
    if (flags & (CLONE_THREAD | CLONE_FS)) return (uint64_t)-22;
    new_user = user_namespace_create(parent->user_ns);
    if (!new_user) return (uint64_t)-28; /* ENOSPC: nesting limit */
  }
  if ((flags & (CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET)) &&
      !new_user && !capability_ns_has(parent, CAP_SYS_ADMIN))
    return (uint64_t)-1;
  struct uts_namespace *new_uts
      __attribute__((cleanup(uts_namespace_cleanup))) = NULL;
  if (flags & CLONE_NEWUTS) {
    new_uts = uts_namespace_copy(parent);
    if (!new_uts) return (uint64_t)-12;
  }
  struct ipc_namespace *new_ipc
      __attribute__((cleanup(ipc_namespace_cleanup))) = NULL;
  if (flags & CLONE_NEWIPC) {
    new_ipc = ipc_namespace_create();
    if (!new_ipc) return (uint64_t)-12;
  }
  struct mount_namespace *new_mount __attribute__((cleanup(process_mount_cleanup))) = NULL;
  struct pid_namespace *new_pid __attribute__((cleanup(pid_namespace_cleanup))) = NULL;
  if (flags & CLONE_NEWNS) {
    new_mount = vfs_namespace_prepare(parent);
    if (!new_mount) return (uint64_t)-12;
  }
  if (flags & CLONE_NEWPID) {
    new_pid = pid_namespace_create(parent);
    if (!new_pid) return (uint64_t)-12;
  }
  struct net_namespace *new_net __attribute__((cleanup(net_namespace_cleanup))) = NULL;
  if (flags & CLONE_NEWNET) {
    new_net = net_namespace_create();
    if (!new_net) return (uint64_t)-12;
  }
  if ((flags & CLONE_VM) && !(flags & CLONE_VFORK) && child_stack == 0)
    return (uint64_t)-22;
  if ((flags & CLONE_PARENT_SETTID) &&
      (!ptid || !vmm_is_user_addr_range_writable(ptid, sizeof(uint32_t))))
    return (uint64_t)-14;
  if ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) &&
      (!ctid || !vmm_is_user_addr_range_writable(ctid, sizeof(uint32_t))))
    return (uint64_t)-14;

  /* clone(CLONE_PIDFD) hands the descriptor back through the parent_tid slot
   * (clone3() has a field of its own for it).  Reserve it here, before the
   * child exists, because no allocation may fail once the child has been
   * created; it is installed only after the child copied the parent's
   * descriptor table, so the pidfd does not leak into the child. */
  int pidfd_fd = -1;
  vfs_node_t *pidfd_node = NULL;
  if (pidfd_slot) {
    /* Linux refuses a pidfd for a thread, and one slot cannot report both the
     * pidfd and the parent_tid. */
    if (flags & CLONE_THREAD)
      return (uint64_t)-22;
    if ((flags & CLONE_PARENT_SETTID) && pidfd_slot == ptid)
      return (uint64_t)-22;
    if (!vmm_is_user_addr_range_writable(pidfd_slot, sizeof(int)))
      return (uint64_t)-14;
    int64_t pr = process_pidfd_reserve(parent, &pidfd_fd, &pidfd_node);
    if (pr < 0)
      return (uint64_t)pr;
  }
#define PIDFD_UNRESERVE()                                                      \
  do {                                                                         \
    if (pidfd_fd >= 0) {                                                       \
      process_pidfd_abort(parent, pidfd_fd, pidfd_node);                               \
      pidfd_fd = -1;                                                           \
      pidfd_node = NULL;                                                       \
    }                                                                          \
  } while (0)

  struct syscall_regs *child_regs = kmalloc(sizeof(*child_regs));
  if (!child_regs) {
    PIDFD_UNRESERVE();
    return (uint64_t)-12;
  }
  memcpy(child_regs, regs, sizeof(*child_regs));
  child_regs->rax = 0;
  if (child_stack)
    child_regs->rsp = child_stack;

  uint64_t child_cr3 = parent->cr3;
  struct mm_struct *child_mm = parent->mm;
  bool vfork = (flags & CLONE_VFORK) != 0;
  /* CLONE_VFORK borrows the address space (Linux vfork semantics, same as
   * sys_vfork): the child shares mm/CR3 and the caller blocks until the child
   * execs or exits. Only the calling thread sleeps; sibling threads keep
   * running. The child must only call execve or _exit — the standard vfork
   * contract musl posix_spawn honors. exec() unshares via its shared_mm path;
   * _exit/kill release via vfork_release_parent() plus mm refcounting, and
   * the reaper NULLs survivor back-pointers so a reaped parent can't be
   * touched by a late release. VFORK-without-VM keeps the old private-CoW
   * clone as a fallback instead of growing a new EINVAL. */
  bool private_mm = !(flags & CLONE_VM);

  if (private_mm) {
    child_mm = kmalloc(sizeof(*child_mm));
    if (!child_mm) {
      PIDFD_UNRESERVE();
      kfree(child_regs);
      return (uint64_t)-12;
    }
    memset(child_mm, 0, sizeof(*child_mm));
    child_mm->nondumpable = parent->mm->nondumpable;
    child_mm->membarrier_registered = parent->mm->membarrier_registered;
    vma_list_init(&child_mm->vmas);

    bool threaded;
    TSC_BEGIN(fork_clone);
    child_cr3 = fork_lock_and_clone((uint64_t *)parent->cr3, parent->mm,
                                    &threaded);
    TSC_END(fork_clone);
    if (!child_cr3) {
      fork_unlock((uint64_t *)parent->cr3, parent->mm, threaded);
      kfree(child_mm);
      PIDFD_UNRESERVE();
      kfree(child_regs);
      return (uint64_t)-12;
    }

    if (!vma_list_clone(&child_mm->vmas, &parent->mm->vmas)) {
      vmm_free_user_pages_vma(child_cr3, &parent->mm->vmas);
      fork_unlock((uint64_t *)parent->cr3, parent->mm, threaded);
      kfree(child_mm);
      PIDFD_UNRESERVE();
      kfree(child_regs);
      return (uint64_t)-12;
    }
    child_mm->brk_base = parent->mm->brk_base;
    child_mm->brk_current = parent->mm->brk_current;
    child_mm->mmap_next_addr = parent->mm->mmap_next_addr;
    child_mm->compat32 = parent->mm->compat32;
    child_mm->ref_count = 1;
    child_mm->pcid = pcid_alloc();
    spinlock_init(&child_mm->lock);
    mm_copy_program_identity(child_mm, parent->mm);
    fork_unlock((uint64_t *)parent->cr3, parent->mm, threaded);
  }

  struct cpu_info *self = cpu_get_current();
  struct cpu_info *target_cpu =
      (vfork && self &&
       __atomic_load_n(&self->runnable_count, __ATOMIC_RELAXED) <= 1)
          ? self
          : NULL;
  struct thread *child =
      sched_create_clone_thread(fork_child_entry, target_cpu);
  if (!child) {
    PIDFD_UNRESERVE();
    if (private_mm) {
      vmm_free_user_pages_vma(child_cr3, &child_mm->vmas);
      if (child_mm->pcid) {
        pcid_free(child_mm->pcid);
        child_mm->pcid = 0;
      }
      vma_list_destroy(&child_mm->vmas);
      kfree(child_mm);
    }
    kfree(child_regs);
    return (uint64_t)-12;
  }

  /* Install the clone MM so the normal child reaper can release it if
   * subsequent descriptor or namespace setup fails. */
  if (child->mm) {
    if (child->mm->pcid) {
      pcid_free(child->mm->pcid);
      child->mm->pcid = 0;
    }
    vma_list_destroy(&child->mm->vmas);
    kfree(child->mm);
  }

  if (!private_mm)
    __atomic_add_fetch(&child_mm->ref_count, 1, __ATOMIC_ACQ_REL);

  child->cr3 = child_cr3;
  child->mm = child_mm;
  child->is_forked_child = true;
  child->fork_ctx = child_regs;
  bool files_ready = (flags & CLONE_FILES) ? sched_share_files(child, parent)
                                          : sched_copy_files(child, parent);
  if (!files_ready) {
    PIDFD_UNRESERVE();
    while (!sched_reap_thread(child))
      sched_yield();
    return (uint64_t)-12;
  }
  child->parent = parent;
  child->cpu_affinity = parent->cpu_affinity;
  process_inherit_scheduler(child, parent);
  child->oom_score_adj = parent->oom_score_adj;
  child->oom_score_adj_min = parent->oom_score_adj_min;
  uts_namespace_inherit(child, parent);
  ipc_namespace_inherit(child, parent);
  child->clone_flags = flags;
  if (new_ipc) {
    ipc_namespace_install(child, new_ipc);
    new_ipc = NULL;
  }
  if (new_uts) {
    uts_namespace_install(child, new_uts);
    new_uts = NULL;
  }
  child->tgid = (flags & CLONE_THREAD) ? parent->tgid : child->tid;
  child->fs_base = (flags & CLONE_SETTLS) ? newtls : parent->fs_base;
  child->gs_base = parent->gs_base;
  memcpy(child->compat_tls, parent->compat_tls, sizeof(child->compat_tls));
  child->compat_fs = parent->compat_fs;
  child->compat_gs = parent->compat_gs;
  if (compat_tls) {
    child->compat_tls[compat_entry - 7] = compat_descriptor;
    child->compat_gs = (compat_entry << 3) | 3;
    child->gs_base = compat_base;
    child->fs_base = parent->fs_base;
  }
  child->tid_address =
      (flags & CLONE_CHILD_CLEARTID) ? (uint64_t *)ctid : NULL;
  child->child_set_tid = (flags & CLONE_CHILD_SETTID) ? ctid : 0;
  // A new task starts from the parent's robust list, exactly like Linux; a
  // fresh thread installs its own through set_robust_list(2).
  child->robust_list = parent->robust_list;
  // rseq follows Linux copy_process()/rseq_fork(): the child's registration
  // is always cleared, even for CLONE_THREAD. Each thread owns a struct rseq
  // in its own TLS at a different virtual address; inheriting the parent's
  // pointer makes the child's subsequent rseq(2) registration of its own TLS
  // area fail with EBUSY, which glibc treats as fatal ("rseq registration
  // failed") and aborts (observed as Xorg + all threaded glibc programs
  // dying with SIGABRT). The child re-registers on thread startup.
  child->rseq_addr = 0;
  child->rseq_len = 0;
  child->rseq_sig = 0;
  child->rseq_last_cpu_id = 0xFFFFFFFFu;

  memcpy(child->cwd_path, parent->cwd_path, sizeof(child->cwd_path));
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
  child->pgid = parent->pgid;
  memcpy(child->signal_handlers, parent->signal_handlers,
         sizeof(child->signal_handlers));
  if ((flags & CLONE_VM) && !(flags & CLONE_VFORK)) {
    child->ss_sp = 0;
    child->ss_size = 0;
    child->ss_flags = SS_DISABLE;
  } else {
    child->ss_sp = parent->ss_sp;
    child->ss_size = parent->ss_size;
    child->ss_flags = parent->ss_flags;
  }
  memcpy(child->comm, parent->comm, sizeof(child->comm));
  memcpy(child->exe_path, parent->exe_path, sizeof(child->exe_path));
  uname_policy_on_fork(child, parent);
#if SYSCALL_LOG == 2 || SYSCALL_LOG == 3
  child->trace_syscalls = parent->trace_syscalls;
#endif

  int ns_error = process_namespace_inherit(child, parent, new_mount, new_pid, flags);
  if (ns_error) {
    PIDFD_UNRESERVE();
    while (!sched_reap_thread(child))
      sched_yield();
    return (uint64_t)ns_error;
  }
  new_mount = NULL;
  if (flags & CLONE_FS)
    sched_share_fs(child, parent);
  if (new_net) { net_namespace_install(child, new_net); new_net = NULL; }
  uint32_t visible_child_tid = pid_namespace_tid(parent, child);
  if ((flags & CLONE_PARENT_SETTID) && is_user_range((const void *)ptid, sizeof(uint32_t)))
    copy_to_user((void *)ptid, &visible_child_tid, sizeof(uint32_t));
  if ((flags & CLONE_CHILD_SETTID) && (flags & CLONE_VM) &&
      is_user_range((const void *)ctid, sizeof(uint32_t))) {
    uint32_t child_ns_tid = pid_namespace_tid(child, child);
    copy_to_user((void *)ctid, &child_ns_tid, sizeof(uint32_t));
  }
  if (pidfd_fd >= 0) {
    /* The child has copied the descriptor table by now, so the pidfd is only
     * the parent's.  Publish it before the child runs: the whole point of a
     * pidfd is to be able to watch a process that may already be gone. */
    process_pidfd_publish(parent, pidfd_fd, pidfd_node, child->tid, 0);
    int pidfd_user = pidfd_fd;
    copy_to_user((void *)pidfd_slot, &pidfd_user, sizeof(int));
  }
  /* Runqueue publication is the final creation step. */
  /* Snapshot the result before making the child runnable. */
  uint32_t child_tid = child->tid;
  if (vfork) {
    /* Publish the rendezvous before the child is runnable: like sys_vfork's
     * child, it may exec/exit on another CPU immediately after enqueue and
     * must observe valid state. Release comes from the child's exec/_exit
     * (or the reap backstop for kills). */
    parent->vfork_child = child_tid;
    parent->vfork_release_tsc = 0;
    __atomic_store_n(&parent->vfork_done, false, __ATOMIC_RELEASE);
  }
  capability_inherit(child, parent);
  if (new_user) {
    user_namespace_install(child, new_user);
    new_user = NULL;
    capability_enter_user_ns(child);
  }
  if (flags & CLONE_NEWNS) user_namespace_mark_owned(child, NS_OWN_MNT);
  if (flags & CLONE_NEWUTS) user_namespace_mark_owned(child, NS_OWN_UTS);
  if (flags & CLONE_NEWIPC) user_namespace_mark_owned(child, NS_OWN_IPC);
  if (flags & CLONE_NEWNET) user_namespace_mark_owned(child, NS_OWN_NET);
  seccomp_inherit(child, parent);
  fpu_copy_thread(child, parent);
  /* Set before the child is visible: until its libc set the mask itself, a
   * signal the parent keeps blocked would run its handler early. */
  child->signal_mask = parent->signal_mask;
  ptrace_fork_event(regs, child, visible_child_tid, flags);
  thread_update_fastpath_state(child);
  if (cgroup_dir)
    cgroupfs_clone_into(child, cgroup_dir);
  else if (!(flags & CLONE_THREAD))
    cgroupfs_fork(parent, child);
  if (flags & CLONE_THREAD) {
    extern spinlock_t tid_lock;
    spinlock_acquire(&tid_lock);
    bool parent_dying = sched_thread_killed(parent) ||
                        parent->state == THREAD_DEAD ||
                        parent->state == THREAD_ZOMBIE;
    /* A thread joins its process's cgroup. Membership is per tgid, but CPU
     * charging and cpu.max throttling read t->cgroup, which stayed NULL for
     * pthreads: they ran unaccounted and outside the quota. A concurrent
     * cgroup.procs move rewrites every thread of the tgid under tid_lock,
     * and child->tgid is already published, so copying under tid_lock
     * either sees the new group or is overwritten by that walk. Groups are
     * never freed, so the pointer needs no reference. */
    __atomic_store_n(&child->cgroup,
                     __atomic_load_n(&parent->cgroup, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    spinlock_release(&tid_lock);
    if (parent_dying) {
      __atomic_store_n(&child->killed, true, __ATOMIC_RELEASE);
      __atomic_store_n(&child->state, THREAD_DEAD, __ATOMIC_RELEASE);
      while (!sched_reap_thread(child))
        sched_yield();
      return (uint64_t)-4;
    }
  }
  sched_enqueue_thread(child, target_cpu);

  if (vfork) {
    vfork_wait_for_child(parent);
  }

  return visible_child_tid;
#undef PIDFD_UNRESERVE
}
// sys_clone (syscall 56)
static uint64_t sys_clone(struct syscall_regs *regs) {
  uint64_t flags = regs->rdi;
  uint64_t child_stack = regs->rsi;
  uint64_t ptid = regs->rdx;
  uint64_t ctid = regs->r10;
  uint64_t newtls = regs->r8;

  klog_debugf("[CLONE] flags=%llu stack=0x%llx\n",
              (unsigned long long)flags, (unsigned long long)child_stack);

  /* Legacy clone() has no pidfd field: CLONE_PIDFD reports the descriptor
   * through the parent_tid argument. */
  uint64_t pidfd_slot = (flags & CLONE_PIDFD) ? ptid : 0;

  return sys_clone_internal(regs, flags, child_stack, ptid, ctid, newtls,
                            pidfd_slot, NULL);
}

// sys_vfork (syscall 58) — real vfork semantics, shared with
// sys_clone_internal()'s CLONE_VFORK path (same borrow + rendezvous).
//
// The child borrows the parent's address space (same mm, same CR3, refcounted)
// and the calling thread blocks until the child execs or exits. Only the
// calling thread sleeps; sibling threads keep running, matching Linux. The
// child must only call execve or _exit (never return or touch the stack) —
// the standard vfork contract, which musl/glibc posix_spawn honor.
//
static uint64_t sys_vfork(struct syscall_regs *regs) {
  struct thread *parent = sched_get_current();
  if (!regs || !parent || !parent->mm)
    return (uint64_t)-22;

  if (!cgroupfs_can_fork(parent, NULL))
    return (uint64_t)-11; /* -EAGAIN */
  vmm_wait_for_memory();

  // Child register state: returns 0 in the child, same user stack as parent.
  struct syscall_regs *child_regs = kmalloc(sizeof(*child_regs));
  if (!child_regs)
    return (uint64_t)-12;
  memcpy(child_regs, regs, sizeof(*child_regs));
  child_regs->rax = 0;

  /* As for CLONE_VFORK, the caller blocks immediately. Prefer a local
   * handoff when this CPU has no other queued work; otherwise spread to an
   * idle CPU so parallel spawn batches do not pile onto CPU 0. */
  struct cpu_info *self = cpu_get_current();
  struct cpu_info *target_cpu =
      (self && __atomic_load_n(&self->runnable_count, __ATOMIC_RELAXED) <= 1)
          ? self
          : NULL;
  struct thread *child =
      sched_create_clone_thread(fork_child_entry, target_cpu);
  if (!child) {
    kfree(child_regs);
    return (uint64_t)-12;
  }

  // Drop the placeholder MM and share the parent's address space instead of
  // cloning page tables / VMAs (the whole point of vfork).
  if (child->mm) {
    if (child->mm->pcid)
      pcid_free(child->mm->pcid);
    vma_list_destroy(&child->mm->vmas);
    kfree(child->mm);
  }
  /* Atomic: exec, the reaper, KSM and mm_put() all adjust ref_count with
   * atomics, so a plain ++ (even under mm->lock) could lose an update. */
  __atomic_add_fetch(&parent->mm->ref_count, 1, __ATOMIC_ACQ_REL);
  child->mm = parent->mm;
  child->cr3 = parent->cr3;

  // Configure the child exactly like sys_fork (own fd-table copy, inherited
  // credentials/handlers/name), so the only behavioral delta is the shared mm.
  child->is_forked_child = true;
  child->fork_ctx = child_regs;
  child->parent = parent;
  child->cpu_affinity = parent->cpu_affinity;
  process_inherit_scheduler(child, parent);
  child->oom_score_adj = parent->oom_score_adj;
  child->oom_score_adj_min = parent->oom_score_adj_min;
  uts_namespace_inherit(child, parent);
  ipc_namespace_inherit(child, parent);
  child->tgid = child->tid;
  if (!sched_copy_files(child, parent)) {
    while (!sched_reap_thread(child))
      sched_yield();
    return (uint64_t)-12;
  }
  child->clone_flags = CLONE_VFORK | CLONE_VM | SIGCHLD;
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
  child->ctty = (parent->ctty && vfs_node_is_alive(parent->ctty)) ? parent->ctty : NULL;
  memcpy(child->comm, parent->comm, sizeof(child->comm));
  memcpy(child->exe_path, parent->exe_path, sizeof(child->exe_path));
  uname_policy_on_fork(child, parent);
  child->ss_sp = parent->ss_sp;
  child->ss_size = parent->ss_size;
  child->ss_flags = parent->ss_flags;
#if SYSCALL_LOG == 2 || SYSCALL_LOG == 3
  child->trace_syscalls = parent->trace_syscalls;
#endif

  int ns_error = process_namespace_inherit(child, parent, NULL, NULL, 0);
  if (ns_error) {
    while (!sched_reap_thread(child))
      sched_yield();
    return (uint64_t)ns_error;
  }
  uint32_t visible_child_tid = pid_namespace_tid(parent, child);
  uint32_t child_tid = child->tid;
  // Publish the rendezvous before the child is runnable: it may exec/exit
  // on another CPU immediately after enqueue and must observe valid state.
  parent->vfork_child = child_tid;
  parent->vfork_release_tsc = 0;
  __atomic_store_n(&parent->vfork_done, false, __ATOMIC_RELEASE);
  capability_inherit(child, parent);
  seccomp_inherit(child, parent);
  fpu_copy_thread(child, parent);
  /* Set before the child is visible: until its libc set the mask itself, a
   * signal the parent keeps blocked would run its handler early. */
  child->signal_mask = parent->signal_mask;
  ptrace_fork_event(regs, child, visible_child_tid, child->clone_flags);
  thread_update_fastpath_state(child);
  cgroupfs_fork(parent, child);
  sched_enqueue_thread(child, target_cpu);

  vfork_wait_for_child(parent);
  return visible_child_tid;
}

#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP 0x200000000ULL /* clone3 only */
#endif

struct clone_args {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

// sys_clone3 (syscall 435)
static uint64_t sys_clone3(struct syscall_regs *regs) {
  uint64_t uargs_ptr = regs->rdi;
  size_t size = (size_t)regs->rsi;

  if (size < 64 || !uargs_ptr)
    return (uint64_t)-22; // EINVAL

  if (!is_user_ptr(uargs_ptr) || !vmm_is_user_addr_range_valid(uargs_ptr, size))
    return (uint64_t)-14; // EFAULT

  struct clone_args kargs;
  memset(&kargs, 0, sizeof(kargs));
  size_t copy_len = size < sizeof(kargs) ? size : sizeof(kargs);
  if (copy_from_user(&kargs, (void *)uargs_ptr, copy_len) != 0)
    return (uint64_t)-14;

  uint64_t flags = kargs.flags | (kargs.exit_signal & 0xff);
  uint64_t child_stack = 0;
  /* Linux checks only that the range lies in user space, never that it is
   * mapped or accessible. Callers rely on that: the JVM leaves its own guard
   * pages PROT_NONE at the bottom of a finished thread's stack, and glibc
   * hands that cached stack to the next thread. */
  if (kargs.stack) {
    if (!kargs.stack_size || kargs.stack_size > UINT64_MAX - kargs.stack ||
        !is_user_ptr(kargs.stack) ||
        !is_user_ptr(kargs.stack + kargs.stack_size - 1))
      return (uint64_t)-22; // EINVAL
    child_stack = kargs.stack + kargs.stack_size;
  } else if (kargs.stack_size) {
    return (uint64_t)-22; // EINVAL
  }

  uint64_t ptid = kargs.parent_tid;
  uint64_t ctid = kargs.child_tid;
  uint64_t newtls = kargs.tls;

  klog_debugf("[CLONE3] flags=0x%llx stack=0x%llx size=0x%llx ptid=0x%llx ctid=0x%llx tls=0x%llx\n",
              (unsigned long long)flags, (unsigned long long)kargs.stack,
              (unsigned long long)kargs.stack_size, (unsigned long long)ptid,
              (unsigned long long)ctid, (unsigned long long)newtls);

  /* CLONE_INTO_CGROUP needs the v2 struct (with .cgroup) and a cgroup2
   * directory fd; check it before any child exists. */
  vfs_node_t *cgroup_dir = NULL;
  if (kargs.flags & CLONE_INTO_CGROUP) {
    if (size < 88 || (kargs.flags & CLONE_THREAD))
      return (uint64_t)-22; // EINVAL
    cgroup_dir = fd_node_get(sched_get_current(), kargs.cgroup);
    if (!cgroup_dir || !tmpfs_cgroup_of(cgroup_dir)) {
      if (cgroup_dir)
        vfs_close(cgroup_dir);
      return (uint64_t)-9; // EBADF
    }
  }

  uint64_t ret = sys_clone_internal(regs, flags, child_stack, ptid, ctid, newtls,
                                    (kargs.flags & CLONE_PIDFD) ? kargs.pidfd : 0,
                                    cgroup_dir);
  if (cgroup_dir)
    vfs_close(cgroup_dir);
  return ret;
}

/* Memory can run out halfway through, after the wait at the start, while the
 * OOM killer's victim is still being torn down. A failed clone has undone
 * everything, so wait and run it again before telling the program. */
#define CLONE_OOM_RETRIES 5
#define CLONE_OOM_NAP_MS 4

static uint64_t clone_retry(uint64_t (*clone)(struct syscall_regs *),
                            struct syscall_regs *regs) {
  uint64_t ret = clone(regs);
  for (int i = 0; ret == (uint64_t)-12 && i < CLONE_OOM_RETRIES; i++) {
    struct thread *self = sched_get_current();
    if (thread_has_pending_signal(self))
      break;
    vmm_defer_drain(0);
    pmm_pcp_drain_all();
    sched_prepare_sleep(self, lapic_timer_get_ticks() + (CLONE_OOM_NAP_MS << i));
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    ret = clone(regs);
  }
  return ret;
}

static uint64_t sys_fork_wait(struct syscall_regs *regs) {
  return clone_retry(sys_fork, regs);
}
static uint64_t sys_vfork_wait(struct syscall_regs *regs) {
  return clone_retry(sys_vfork, regs);
}
static uint64_t sys_clone_wait(struct syscall_regs *regs) {
  return clone_retry(sys_clone, regs);
}
static uint64_t sys_clone3_wait(struct syscall_regs *regs) {
  return clone_retry(sys_clone3, regs);
}

void syscall_register_process_clone(void) {
  syscall_register_raw(SYS_FORK, sys_fork_wait);
  syscall_register_raw(SYS_VFORK, sys_vfork_wait);
  syscall_register_raw(SYS_CLONE, sys_clone_wait);
  syscall_register_raw(SYS_CLONE3, sys_clone3_wait);
}
