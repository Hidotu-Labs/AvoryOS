#include "sys_signal_internal.h"
#define UC_SIGCONTEXT_SS 0x2
#define UC_STRICT_RESTORE_SS 0x4

void signal_release_queued_info(struct thread *t) {
  /* Reaper owns the unlinked task; no signal sender can find it anymore. */
  while (t->queued_siginfo) {
    struct queued_siginfo *entry = t->queued_siginfo;
    t->queued_siginfo = entry->next;
    kfree(entry);
  }
}

_Static_assert(sizeof(struct kernel_siginfo) == 128,
               "x86_64 siginfo ABI size");
_Static_assert(offsetof(struct kernel_siginfo, _sigsys.si_call_addr) == 16 &&
               offsetof(struct kernel_siginfo, _sigsys.si_syscall) == 24 &&
               offsetof(struct kernel_siginfo, _sigsys.si_arch) == 28,
               "x86_64 SIGSYS siginfo ABI offsets");
_Static_assert(offsetof(struct sigframe, ucontext) == 0,
               "x86_64 signal frame ucontext must start the user frame");
_Static_assert(offsetof(struct sigframe, info) == sizeof(struct kernel_ucontext),
               "x86_64 signal frame siginfo follows ucontext");
_Static_assert(offsetof(struct kernel_ucontext, uc_mcontext) == 40,
               "x86_64 ucontext uc_mcontext offset");
_Static_assert(offsetof(struct kernel_ucontext, uc_mcontext.gregs) +
                   16 * sizeof(uint64_t) == 168,
               "x86_64 gregs[REG_RIP] must be at ucontext+0xA8");
_Static_assert(sizeof(struct fpx_sw_bytes) == 48, "fpx_sw_bytes ABI size");

void restore_signal_context(struct registers *regs,
                                   const struct kernel_ucontext *uc) {
  const uint64_t *g = uc->uc_mcontext.gregs;

  regs->r8 = g[0];
  regs->r9 = g[1];
  regs->r10 = g[2];
  regs->r11 = g[3];
  regs->r12 = g[4];
  regs->r13 = g[5];
  regs->r14 = g[6];
  regs->r15 = g[7];
  regs->rdi = g[8];
  regs->rsi = g[9];
  regs->rbp = g[10];
  regs->rbx = g[11];
  regs->rdx = g[12];
  regs->rax = g[13];
  regs->rcx = g[14];
  regs->rsp = g[15];
  regs->rip = g[16];
  regs->rflags = (g[17] & 0x0000000000250dd5ULL) | 0x202ULL;

  uint16_t cs = (uint16_t)g[18];
  regs->cs = ((cs & 3) == 3 && cs != 0) ? cs : 0x33;
  regs->err_code = g[19];
  regs->int_no = g[20];
  uint16_t ss = (uint16_t)(g[18] >> 48);
  /* Legacy contexts can leave SS unset. Strict contexts must retain an
   * invalid selector so sigreturn rejects it before attempting IRETQ. */
  regs->ss = (ss == 0x2B || (uc->uc_flags & UC_STRICT_RESTORE_SS) ||
              regs->cs != 0x33) ? ss : 0x2B;
}

void fill_signal_context(struct sigframe *frame, int sig,
                                struct thread *current) {
  struct kernel_siginfo *info = &frame->info;
  struct kernel_ucontext *uc = &frame->ucontext;
  /* info and uc are already zero-initialized by the caller (staged_frame). */

  info->si_signo = sig;
  uint32_t sender_pid = pid_namespace_visible(current, current->signal_sender_pid[sig - 1]);
  if (sender_pid) {
    /* glibc's SIGSETXID handler requires SI_TKILL for tgkill/tkill;
     * reporting SI_USER makes it ignore the credential-change request
     * while the initiating thread waits forever for its acknowledgement. */
    info->si_code = current->signal_sender_code[sig - 1];
    info->_kill.si_pid = sender_pid;
    info->_kill.si_uid = 0;
  } else {
    info->si_code = 128; /* SI_KERNEL */
  }

  if (sig == SIGSEGV || sig == SIGBUS) {
    uint64_t fault_address = current->fault_addr;
    /* Linux reports SEGV_MAPERR iff no VMA covers the address, else
     * SEGV_ACCERR. The old P-bit test misclassifies PROT_NONE guards
     * (JVM yellow/red zones, pthread guard pages): they have no PTE
     * (P=0) but a VMA exists, so they must be ACCERR. JVM's stack-overflow
     * handler checks this and loops forever on MAPERR. */
    int code = (current->fault_code & 1) ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */;
    if (current->mm && spinlock_try_acquire(&current->mm->lock)) {
      struct vma *v = vma_find(&current->mm->vmas, fault_address);
      code = v ? 2 : 1;
      spinlock_release(&current->mm->lock);
    }
    if (sig == SIGSEGV && frame->regs.int_no == 13) {
      /* #GP carries no faulting address: Linux's do_general_protection()
       * sends SIGSEGV with SI_KERNEL and si_addr 0. */
      code = 128; /* SI_KERNEL */
      fault_address = 0;
    }
    info->si_code = code;
    info->_sigfault.si_addr = fault_address;
  } else if (sig == SIGILL || sig == SIGFPE) {
    uint64_t fault_address = frame->regs.rip;
    info->si_code = 1;
    info->_sigfault.si_addr = fault_address;
  } else if (sig == SIGSYS && current->seccomp_sigsys) {
    info->si_code = 1; /* SYS_SECCOMP */
    info->si_errno = current->seccomp_trap_data;
    info->_sigsys.si_call_addr = current->syscall_dispatch_call_addr;
    info->_sigsys.si_syscall = current->syscall_dispatch_number;
    info->_sigsys.si_arch = current->seccomp_trap_arch;
    current->seccomp_sigsys = false;
  } else if (sig == SIGSYS && current->syscall_dispatch_sigsys) {
    info->si_code = 2; /* SYS_USER_DISPATCH */
    info->_sigsys.si_call_addr = current->syscall_dispatch_call_addr;
    info->_sigsys.si_syscall = current->syscall_dispatch_number;
    info->_sigsys.si_arch = 0xC000003E; /* AUDIT_ARCH_X86_64 */
    current->syscall_dispatch_sigsys = false;
  }

  uc->uc_stack.ss_sp = current->ss_sp;
  uc->uc_stack.ss_flags = current->ss_flags;
  uc->uc_stack.ss_size = current->ss_size;

  uint64_t *g = uc->uc_mcontext.gregs;
  g[0] = frame->regs.r8;
  g[1] = frame->regs.r9;
  g[2] = frame->regs.r10;
  g[3] = frame->regs.r11;
  g[4] = frame->regs.r12;
  g[5] = frame->regs.r13;
  g[6] = frame->regs.r14;
  g[7] = frame->regs.r15;
  g[8] = frame->regs.rdi;
  g[9] = frame->regs.rsi;
  g[10] = frame->regs.rbp;
  g[11] = frame->regs.rbx;
  g[12] = frame->regs.rdx;
  g[13] = frame->regs.rax;
  g[14] = frame->regs.rcx;
  g[15] = frame->regs.rsp;
  g[16] = frame->regs.rip;
  g[17] = frame->regs.rflags;
  /* Linux REG_CSGSFS packs four 16-bit selectors: CS, GS, FS, SS.
   * Wine tests saved SS to distinguish native faults from 16-bit faults. */
  /* Linux's x86-64 setup_sigcontext() always stores 0 for fs and gs (64-bit
   * code uses the FS/GS bases, not selectors). Reporting whatever selector
   * the kernel happened to have loaded leaks into Wine's CONTEXT.SegFs/SegGs,
   * which anti-debug code inspects. */
  g[18] = (uint16_t)frame->regs.cs |
          ((uint64_t)(uint16_t)frame->regs.ss << 48);
  uc->uc_flags = UC_SIGCONTEXT_SS;
  if (frame->regs.cs == 0x33)
    uc->uc_flags |= UC_STRICT_RESTORE_SS;
  g[19] = frame->regs.err_code;
  g[20] = frame->regs.int_no;
  uint64_t saved_mask = current->has_saved_signal_mask ? current->saved_signal_mask : current->signal_mask;
  g[21] = saved_mask;
  if (sig == SIGSEGV || sig == SIGBUS)
    g[22] = current->fault_addr;
  uc->uc_sigmask[0] = saved_mask;
  uc->uc_mcontext.fpregs = (uint64_t)&uc->fpregs_mem[0];
  /* With lazy FPU, hardware registers may belong to a different thread.
     Ensure this thread's FPU state is live in hardware before saving. */
  fpu_ensure_loaded(current);
  if (cpu_has_xsave_flag) {
    uint64_t mask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE);
    uint32_t eax = (uint32_t)mask, edx = (uint32_t)(mask >> 32);
    __asm__ volatile("xsave64 %0" : "=m"(current->fpu_state) : "a"(eax), "d"(edx) : "memory");
    memcpy(uc->fpregs_mem, (const void *)current->fpu_state, 512);
  } else {
    uint8_t aligned_fpregs[512] __attribute__((aligned(16)));
    __asm__ volatile("fxsave64 %0" : "=m"(aligned_fpregs) : : "memory");
    memcpy(uc->fpregs_mem, aligned_fpregs, sizeof(aligned_fpregs));
    memcpy(current->fpu_state, aligned_fpregs, 512);
  }
}

struct compat_sigaction {
  uint32_t handler, flags, restorer;
  uint64_t mask;
} __attribute__((packed, aligned(4)));
_Static_assert(sizeof(struct compat_sigaction) == 20, "i386 sigaction size");

// rt_sigaction: Set or get signal action
uint64_t sys_rt_sigaction(uint64_t signum, uint64_t act_ptr,
                                 uint64_t oldact_ptr, uint64_t sigsetsize,
                                 uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  if (signum > 64 || signum < 1 || sigsetsize != 8)
    return (uint64_t)-22;

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;
  uint64_t idx = signum - 1;

  /* Never dereference userspace after a separate VMA validation. Another
   * thread can unmap or reprotect the range between the check and access.
   * The uaccess helpers have exception-table fixups for that race and apply
   * the required SMAP access window. */
  struct k_sigaction new_action;
  bool compat = current->seccomp_compat_dispatch;
  if (act_ptr) {
    if (compat) {
      struct compat_sigaction narrow;
      if (copy_from_user(&narrow, (void *)act_ptr, sizeof(narrow))) return (uint64_t)-14;
      new_action = (struct k_sigaction){
        .sa_handler=(void *)(uintptr_t)narrow.handler, .sa_flags=narrow.flags,
        .sa_restorer=(void *)(uintptr_t)narrow.restorer, .sa_mask=narrow.mask
      };
    } else if (copy_from_user(&new_action, (void *)act_ptr, sizeof(new_action)))
      return (uint64_t)-14;
  }
  if (oldact_ptr) {
    struct k_sigaction old = current->signal_handlers[idx];
    if (compat) {
      struct compat_sigaction narrow = {
        .handler=(uintptr_t)old.sa_handler, .flags=old.sa_flags,
        .restorer=(uintptr_t)old.sa_restorer, .mask=old.sa_mask
      };
      if (copy_to_user((void *)oldact_ptr, &narrow, sizeof(narrow))) return (uint64_t)-14;
    } else if (copy_to_user((void *)oldact_ptr, &old, sizeof(old)))
      return (uint64_t)-14;
  }

  if (act_ptr) {
    if (signum == SIGKILL || signum == SIGSTOP)
      return (uint64_t)-22;
    current->signal_handlers[idx] = new_action;
    /* If this process shares its VM with sibling threads (CLONE_THREAD/CLONE_VM),
     * synchronize the handler change across the thread group. */
    if (current->mm && current->mm->ref_count > 1) {
      extern struct thread *global_thread_list;
      extern spinlock_t tid_lock;
      spinlock_acquire(&tid_lock);
      for (struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t != current && t->tgid == current->tgid) {
          t->signal_handlers[idx] = new_action;
        }
      }
      spinlock_release(&tid_lock);
    }
  }
  return 0;
}

// rt_sigprocmask: Set or get signal mask
static int sigtimedwait_dequeue(struct thread *t, uint64_t mask,
                                struct kernel_siginfo *info) {
  uint64_t pending = t->pending_signals & mask;
  if (!pending)
    return 0;

  while (pending) {
    int i = __builtin_ctzll(pending);
    uint64_t bit = 1ULL << i;
    pending &= ~bit;
    int sig = i + 1;
    extern spinlock_t tid_lock;
    spinlock_acquire(&tid_lock);
    if (!(t->pending_signals & bit)) {
      spinlock_release(&tid_lock);
      continue;
    }
    bool supplied = signal_dequeue_locked(t, bit, info);
    if (info && !supplied) {
      memset(info, 0, sizeof(*info));
      info->si_signo = sig;
      if (t->signal_sender_pid[i]) {
        info->si_code = t->signal_sender_code[i];
        info->_kill.si_pid = pid_namespace_visible_locked(t, t->signal_sender_pid[i]);
      } else {
        info->si_code = 128; /* SI_KERNEL */
      }
    }
    spinlock_release(&tid_lock);
    return sig;
  }
  return 0;
}

// rt_sigtimedwait: used by musl sigwait(); VLC main thread blocks here.
uint64_t sys_rt_sigtimedwait(uint64_t set_ptr, uint64_t info_ptr,
                                    uint64_t timeout_ptr, uint64_t sigsetsize,
                                    uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;

  if (sigsetsize != 8)
    return (uint64_t)-22; // EINVAL
  uint64_t mask;
  if (!set_ptr || !is_user_range((const void *)set_ptr, sizeof(uint64_t)) ||
      copy_from_user(&mask, (const void *)set_ptr, sizeof(uint64_t)) != 0)
    return (uint64_t)-14; // EFAULT

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

  // Linux rejects sets containing signals that are not blocked in the waiter.
  if (mask & ~current->signal_mask)
    return (uint64_t)-22; // EINVAL

  uint64_t deadline = 0;
  bool have_deadline = false;
  if (timeout_ptr) {
    uint64_t ts[2];
    if (!is_user_range((const void *)timeout_ptr, sizeof(ts)) ||
        copy_from_user(ts, (const void *)timeout_ptr, sizeof(ts)) != 0)
      return (uint64_t)-14; // EFAULT
    uint64_t sec = ts[0];
    uint64_t nsec = ts[1];
    if (nsec >= 1000000000ULL)
      return (uint64_t)-22; // EINVAL
    if (sec == 0 && nsec == 0) {
      struct kernel_siginfo info;
      int sig = sigtimedwait_dequeue(current, mask, &info);
      if (!sig)
        return (uint64_t)-11; // EAGAIN
      if (info_ptr) {
        if (!is_user_range((const void *)info_ptr, sizeof(info)) ||
            copy_to_user((void *)info_ptr, &info, sizeof(info)) != 0)
          return (uint64_t)-14;
      }
      return (uint64_t)sig;
    }
    uint64_t ms = sec * 1000 + nsec / 1000000;
    if (nsec % 1000000ULL)
      ms++;
    if (ms == 0)
      ms = 1;
    deadline = lapic_timer_get_ticks() + ms;
    have_deadline = true;
  }

  for (;;) {
    struct kernel_siginfo info;
    int sig = sigtimedwait_dequeue(current, mask, &info);
    if (sig) {
      if (info_ptr) {
        if (!is_user_range((const void *)info_ptr, sizeof(info)) ||
            copy_to_user((void *)info_ptr, &info, sizeof(info)) != 0)
          return (uint64_t)-14;
      }
      return (uint64_t)sig;
    }

    if (have_deadline && lapic_timer_get_ticks() >= deadline)
      return (uint64_t)-11; // EAGAIN

    /* The deadline first: see sched_prepare_sleep(). */
    current->wakeup_ticks = have_deadline ? deadline : 0;
    /* Pairs with signal_queue_parent_group(): it queues, then reads the mask. */
    __atomic_store_n(&current->sigwait_mask, mask, __ATOMIC_SEQ_CST);
    __atomic_store_n(&current->state, THREAD_BLOCKED, __ATOMIC_SEQ_CST);
    if (!(__atomic_load_n(&current->pending_signals, __ATOMIC_SEQ_CST) & mask))
      sched_yield();
    current->state = THREAD_RUNNING;
    current->wakeup_ticks = 0;
    __atomic_store_n(&current->sigwait_mask, 0, __ATOMIC_RELEASE);
  }
}
