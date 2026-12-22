#include <ascension/sched/capability.h>
// Process syscall implementation.
#include "../../acpi/acpi.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/msr.h>
#include "../../drivers/storage/nvme.h"
#include "../../drivers/net/e1000.h"
#include "../../drivers/timer/rtc.h"
#include "../../hal/hal.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>

#include <ascension/sched/sched.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/sched/wait.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/sys_ptrace.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sysdiag.h>
#define TSC_PROBES_ENABLE
#include "../../lib/tsc.h"
#include <stdint.h>
#include <stddef.h>
#ifdef LINUXKPI_LINUX_IMPORTED
#include <linuxkpi/native_pci.h>
#endif

#include <ascension/syscalls/sys_process_internal.h>

extern void fork_return_to_userspace(struct syscall_regs *regs)
    __attribute__((noreturn));

#define IA32_KERNEL_GS_BASE 0xC0000102
#define IA32_FS_BASE 0xC0000100

static int process_namespace_inherit(struct thread *child, struct thread *parent,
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
static void process_inherit_scheduler(struct thread *child,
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

static void vfork_wait_for_child(struct thread *parent) {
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
static void fork_child_entry(void) {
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

/* The caller holds mm->lock on entry and return. A failed page-table
 * clone discards its partial child, so reclaim can run before retrying
 * against the current VMA tree. */
static uint64_t fork_clone_mappings(uint64_t *pml4, struct mm_struct *mm) {
  uint64_t cr3 = vmm_clone_for_fork(
      pml4, &mm->vmas, __atomic_load_n(&mm->ref_count, __ATOMIC_ACQUIRE) > 1);
  if (cr3)
    return cr3;

  spinlock_release(&mm->lock);
  vmm_drain_deferred_work();
  vmm_defer_drain(16);
  pmm_pcp_drain_all();
  spinlock_acquire(&mm->lock);
  return vmm_clone_for_fork(
      pml4, &mm->vmas, __atomic_load_n(&mm->ref_count, __ATOMIC_ACQUIRE) > 1);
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
  vma_list_init(&child_mm->vmas);

  spinlock_acquire(&parent->mm->lock);
  TSC_BEGIN(fork_clone);
  uint64_t child_cr3 = fork_clone_mappings(parent_pml4_phys, parent->mm);
  TSC_END(fork_clone);
  /* Never publish a child that would enter fork_child_entry with CR3 == 0.
   * The VMM clone returns zero when it cannot allocate the child page tables. */
  if (!child_cr3) {
    spinlock_release(&parent->mm->lock);
    vmm_drain_deferred_work();
    fork_probe_maybe_dump();
    kfree(child_mm);
    kfree(child_regs);
    return (uint64_t)-12;
  }

  TSC_BEGIN(fork_vma);
  if (!vma_list_clone(&child_mm->vmas, &parent->mm->vmas)) {
    vmm_free_user_pages_vma(child_cr3, &parent->mm->vmas);
    spinlock_release(&parent->mm->lock);
    vmm_drain_deferred_work();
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
  memcpy(child_mm->saved_auxv, parent->mm->saved_auxv,
         sizeof(child_mm->saved_auxv));
  child_mm->auxv_count = parent->mm->auxv_count;
  memcpy(child_mm->saved_cmdline, parent->mm->saved_cmdline,
         sizeof(child_mm->saved_cmdline));
  child_mm->cmdline_len = parent->mm->cmdline_len;
  child_mm->arg_start = parent->mm->arg_start;
  child_mm->arg_end = parent->mm->arg_end;
  spinlock_release(&parent->mm->lock);
  vmm_drain_deferred_work();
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
  ptrace_fork_event(regs, child, child_tid, SIGCHLD);
  thread_update_fastpath_state(child);
  cgroupfs_fork(parent, child);
  sched_enqueue_thread(child, NULL);

  // 9. Return child PID to parent
  return child_tid;
}

/* cgroup_dir: clone3(CLONE_INTO_CGROUP) target, already validated; NULL
 * makes a new process inherit its parent's cgroup. */
static uint64_t sys_clone_internal(struct syscall_regs *regs, uint64_t flags,
                                   uint64_t child_stack, uint64_t ptid,
                                   uint64_t ctid, uint64_t newtls,
                                   uint64_t pidfd_slot, vfs_node_t *cgroup_dir) {
  struct thread *parent = sched_get_current();
  if (!parent || !parent->mm)
    return (uint64_t)-22;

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
    vma_list_init(&child_mm->vmas);

    spinlock_acquire(&parent->mm->lock);
    TSC_BEGIN(fork_clone);
    child_cr3 = fork_clone_mappings((uint64_t *)parent->cr3, parent->mm);
    TSC_END(fork_clone);
    if (!child_cr3) {
      spinlock_release(&parent->mm->lock);
      vmm_drain_deferred_work();
      kfree(child_mm);
      PIDFD_UNRESERVE();
      kfree(child_regs);
      return (uint64_t)-12;
    }

    if (!vma_list_clone(&child_mm->vmas, &parent->mm->vmas)) {
      vmm_free_user_pages_vma(child_cr3, &parent->mm->vmas);
      spinlock_release(&parent->mm->lock);
      vmm_drain_deferred_work();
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
    spinlock_release(&parent->mm->lock);
    vmm_drain_deferred_work();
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
uint64_t sys_clone(struct syscall_regs *regs) {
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
uint64_t sys_vfork(struct syscall_regs *regs) {
  struct thread *parent = sched_get_current();
  if (!regs || !parent || !parent->mm)
    return (uint64_t)-22;

  if (!cgroupfs_can_fork(parent, NULL))
    return (uint64_t)-11; /* -EAGAIN */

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
uint64_t sys_clone3(struct syscall_regs *regs) {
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
  if (kargs.stack) {
    /* stack+stack_size is the child's initial SP: it must not wrap
     * (wrapped SP = child faulting at a bogus address) and the stack
     * range must be a valid user range. */
    if (kargs.stack_size > UINT64_MAX - kargs.stack)
      return (uint64_t)-22; // EINVAL
    if (kargs.stack_size &&
        !vmm_is_user_addr_range_valid(kargs.stack, kargs.stack_size))
      return (uint64_t)-22; // EINVAL
    child_stack = kargs.stack + kargs.stack_size;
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


void syscall_register_process_clone(void) {
  syscall_register_raw(SYS_FORK, sys_fork);
  syscall_register_raw(SYS_VFORK, sys_vfork);
  syscall_register_raw(SYS_CLONE, sys_clone);
  syscall_register_raw(SYS_CLONE3, sys_clone3);
}
