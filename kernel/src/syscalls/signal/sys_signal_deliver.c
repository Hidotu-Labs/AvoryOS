#include "sys_signal_internal.h"
#define X86_64_RED_ZONE_SIZE 128

#define SIGFRAME_USER_SIZE offsetof(struct sigframe, regs)

/* Linux x86_64 extended FPU signal frame: uc_mcontext.fpregs points at a full
 * XSAVE image on the user stack. Bytes 464..511 of its legacy area hold
 * struct _fpx_sw_bytes and FP_XSTATE_MAGIC2 follows the image. Restoring the
 * whole image on sigreturn keeps the interrupted code's YMM/ZMM state even if
 * the handler was context-switched and the lazy FPU save reused fpu_state. */
#define FP_XSTATE_MAGIC1 0x46505853U
#define FP_XSTATE_MAGIC2 0x46505845U
#define UC_FP_XSTATE 0x1

static uint32_t signal_xstate_size(void) {
  if (!cpu_has_xsave_flag)
    return 0;
  uint32_t a, b, c, d;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xD), "c"(0));
  if (b < 576 || b > cpu_fpu_area_size)
    return 0;
  return b;
}

uint64_t sys_rt_sigprocmask(uint64_t how, uint64_t set_ptr,
                                   uint64_t oldset_ptr, uint64_t sigsetsize,
                                   uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  if (sigsetsize != 8)
    return (uint64_t)-22;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  if (oldset_ptr) {
    if (!is_user_range((const void *)oldset_ptr, sizeof(uint64_t)) ||
        copy_to_user((void *)oldset_ptr, &current->signal_mask, sizeof(uint64_t)) != 0)
      return (uint64_t)-14;
  }

  if (set_ptr) {
    uint64_t newset;
    if (!is_user_range((const void *)set_ptr, sizeof(uint64_t)) ||
        copy_from_user(&newset, (const void *)set_ptr, sizeof(uint64_t)) != 0)
      return (uint64_t)-14;

    newset &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

    switch (how) {
    case SIG_BLOCK:
      current->signal_mask |= newset;
      break;
    case SIG_UNBLOCK:
      current->signal_mask &= ~newset;
      break;
    case SIG_SETMASK:
      current->signal_mask = newset;
      break;
    default:
      return (uint64_t)-22;
    }
  }
  return 0;
}

// rt_sigpending: examine the calling thread's pending (blocked-raised) set.
// Linux reports all pending signals, whether blocked or not; this kernel
// keeps the pending set per thread, so a plain copy is exact.
uint64_t sys_rt_sigpending(uint64_t set_ptr, uint64_t sigsetsize,
                                  uint64_t a2, uint64_t a3, uint64_t a4,
                                  uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (sigsetsize != 8)
    return (uint64_t)-22;
  if (!set_ptr)
    return (uint64_t)-14;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;
  if (!is_user_range((const void *)set_ptr, sizeof(uint64_t)) ||
      copy_to_user((void *)set_ptr, &current->pending_signals, sizeof(uint64_t)) != 0)
    return (uint64_t)-14;
  return 0;
}

// rt_sigsuspend: Temporarily replace signal mask and suspend execution until signal
uint64_t sys_rt_sigsuspend(uint64_t unewset, uint64_t sigsetsize,
                                  uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (sigsetsize != 8)
    return (uint64_t)-22; // EINVAL
  uint64_t newset;
  if (!unewset || !is_user_range((const void *)unewset, sizeof(uint64_t)) ||
      copy_from_user(&newset, (const void *)unewset, sizeof(uint64_t)) != 0)
    return (uint64_t)-14; // EFAULT

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  newset &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

  current->saved_signal_mask = current->signal_mask;
  current->has_saved_signal_mask = true;
  current->signal_mask = newset;

  for (;;) {
    if (__atomic_load_n(&current->pending_signals, __ATOMIC_SEQ_CST) &
        ~current->signal_mask) {
      break;
    }

    /* Dekker pairing with the sender, which sets the pending bit and then
     * reads our state (signal_notify_thread).  Without the full fence the
     * x86 store buffer lets both sides miss each other: we see no bit, the
     * sender sees RUNNING and skips the wakeup, and we sleep forever.
     * Plain loads also let the compiler reuse the first check's value. */
    current->wakeup_ticks = 0;
    __atomic_store_n(&current->state, THREAD_BLOCKED, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&current->pending_signals, __ATOMIC_SEQ_CST) &
        ~current->signal_mask) {
      current->wakeup_ticks = 0;
      __atomic_store_n(&current->state, THREAD_RUNNING, __ATOMIC_SEQ_CST);
      break;
    }
    sched_yield();
    current->wakeup_ticks = 0;
    __atomic_store_n(&current->state, THREAD_RUNNING, __ATOMIC_SEQ_CST);
  }

  return (uint64_t)-4; // -EINTR
}

// pause: Suspend execution until any unblocked signal arrives
uint64_t sys_pause(uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  for (;;) {
    if (__atomic_load_n(&current->pending_signals, __ATOMIC_SEQ_CST) &
        ~current->signal_mask) {
      break;
    }

    /* Dekker pairing with the sender, which sets the pending bit and then
     * reads our state (signal_notify_thread).  Without the full fence the
     * x86 store buffer lets both sides miss each other: we see no bit, the
     * sender sees RUNNING and skips the wakeup, and we sleep forever.
     * Plain loads also let the compiler reuse the first check's value. */
    current->wakeup_ticks = 0;
    __atomic_store_n(&current->state, THREAD_BLOCKED, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&current->pending_signals, __ATOMIC_SEQ_CST) &
        ~current->signal_mask) {
      current->wakeup_ticks = 0;
      __atomic_store_n(&current->state, THREAD_RUNNING, __ATOMIC_SEQ_CST);
      break;
    }
    sched_yield();
    current->wakeup_ticks = 0;
    __atomic_store_n(&current->state, THREAD_RUNNING, __ATOMIC_SEQ_CST);
  }

  return (uint64_t)-4; // -EINTR
}

// sigreturn
uint64_t sys_rt_sigreturn(struct syscall_regs *sregs) {
  struct thread *current = sched_get_current();
  // Frame is on user stack.
  struct sigframe *frame = (struct sigframe *)sregs->rsp;
  if (!is_user_range(frame, SIGFRAME_USER_SIZE)) {
    kprintf("%s", ("[SIGNAL] sigreturn: invalid frame pointer\n"));
    process_do_exit(11); // SIGSEGV
  }

  struct kernel_ucontext *k_uc = kmalloc(sizeof(struct kernel_ucontext));
  if (!k_uc || copy_from_user(k_uc, &frame->ucontext, sizeof(*k_uc)) != 0) {
    if (k_uc) kfree(k_uc);
    kprintf("%s", ("[SIGNAL] sigreturn: failed to copy ucontext\n"));
    process_do_exit(11); // SIGSEGV
  }

  /*
   * Linux defines the ucontext as the restorable signal state. Restore into
   * kernel-side current->sigreturn_regs so IRETQ restores from safe kernel memory.
   */
  restore_signal_context(&current->sigreturn_regs, k_uc);
  current->signal_mask = k_uc->uc_sigmask[0];
  current->signal_mask &=
      ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
  current->fault_regs_valid = false;
  current->fault_addr = 0;
 if ((current->sigreturn_regs.cs != 0x33 && current->sigreturn_regs.cs != 0x23) ||
      current->sigreturn_regs.ss != 0x2B ||
      current->sigreturn_regs.rip >= 0x0000800000000000ULL ||
      current->sigreturn_regs.rsp >= 0x0000800000000000ULL) {
    kprintf("%s", ("[SIGNAL] sigreturn: invalid user context rip="));
    kprintf("%llu", (unsigned long long)(current->sigreturn_regs.rip));
    kprintf("%s", (" rsp="));
    kprintf("%llu", (unsigned long long)(current->sigreturn_regs.rsp));
    kprintf("%s", (" cs="));
    kprintf("%llu", (unsigned long long)(current->sigreturn_regs.cs));
    kprintf("%s", ("\n"));
    kfree(k_uc);
    process_do_exit(11);
  }
  if (!fpu_validate_legacy((const uint8_t *)k_uc->fpregs_mem, current->fpu_state)) {
    kfree(k_uc);
    process_do_exit(11);
  }
  /* Prefer the full XSAVE image the frame's fpregs points at (Linux ABI);
   * handlers such as wine may also have edited it there. */
  uint8_t *ximg = NULL;
  uint32_t xsize = signal_xstate_size();
  uint64_t fpregs_user = k_uc->uc_mcontext.fpregs;
  if (xsize && fpregs_user && !(fpregs_user & 63) &&
      is_user_range((const void *)fpregs_user, xsize + sizeof(uint32_t))) {
    struct fpx_sw_bytes sw;
    uint32_t magic2 = 0;
    if (!copy_from_user(&sw, (const void *)(fpregs_user + 464), sizeof(sw)) &&
        sw.magic1 == FP_XSTATE_MAGIC1 && sw.xstate_size == xsize &&
        !copy_from_user(&magic2, (const void *)(fpregs_user + xsize), sizeof(magic2)) &&
        magic2 == FP_XSTATE_MAGIC2) {
      ximg = kmalloc(xsize);
      if (ximg && copy_from_user(ximg, (const void *)fpregs_user, xsize)) {
        kfree(ximg);
        ximg = NULL;
      }
      if (ximg && !fpu_validate_legacy(ximg, current->fpu_state)) {
        kfree(ximg);
        kfree(k_uc);
        process_do_exit(11);
      }
    }
  }
  __asm__ volatile("cli" ::: "memory");
  fpu_ensure_loaded(current);
  if (cpu_has_xsave_flag && ximg) {
    memcpy(current->fpu_state, ximg, xsize);
    memset(current->fpu_state + 464, 0, sizeof(struct fpx_sw_bytes));
    kfree(ximg);
    fpu_sanitize_xstate(current->fpu_state, cpu_fpu_area_size, current->fpu_state);
    uint64_t mask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE);
    uint32_t eax = (uint32_t)mask, edx = (uint32_t)(mask >> 32);
    __asm__ volatile("xrstor64 %0" : : "m"(current->fpu_state), "a"(eax), "d"(edx) : "memory");
  } else if (cpu_has_xsave_flag) {
    // Preserve extended AVX/YMM state: update only the legacy 512-byte region
    // at the beginning of current->fpu_state without clearing upper YMM registers
    memcpy(&current->fpu_state, (const void *)k_uc->fpregs_mem, 512);
    fpu_sanitize_xstate(current->fpu_state, cpu_fpu_area_size, current->fpu_state);
    uint64_t mask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE);
    uint32_t eax = (uint32_t)mask, edx = (uint32_t)(mask >> 32);
    __asm__ volatile("xrstor64 %0" : : "m"(current->fpu_state), "a"(eax), "d"(edx) : "memory");
  } else {
    uint8_t aligned_fpregs[512] __attribute__((aligned(16)));
    memcpy(aligned_fpregs, (const void *)k_uc->fpregs_mem, sizeof(aligned_fpregs));
    __asm__ volatile("fxrstor64 %0" : : "m"(aligned_fpregs) : "memory");
    memcpy(&current->fpu_state, aligned_fpregs, 512);
  }
  kfree(k_uc);

  /* The dispatcher publishes this frame only after pending-signal delivery.
   * Delivery can exit/schedule, so a per-CPU pointer must not be set here. */
  return 0;
}

/* tid_lock held. Process signals are mirrored on siblings and consumed once;
 * tgkill/tkill signals belong to each recipient independently. In particular,
 * glibc's setxid barrier sends SIGSETXID to every worker and waits for all of
 * them: consuming one worker's signal must not discard the others' copies. */
bool signal_dequeue_locked(struct thread *current, uint64_t bit,
                                  struct kernel_siginfo *info) {
  if (current->thread_directed_signals & bit) {
    bool supplied = false;
    unsigned sig = __builtin_ctzll(bit) + 1;
    struct queued_siginfo **link = &current->queued_siginfo;
    while (*link) {
      struct queued_siginfo *entry = *link;
      if (entry->info.si_signo == (int)sig) {
        if (info) *info = entry->info;
        *link = entry->next;
        kfree(entry);
        supplied = true;
        break;
      }
      link = &entry->next;
    }
    __atomic_and_fetch(&current->pending_signals, ~bit, __ATOMIC_SEQ_CST);
    current->thread_directed_signals &= ~bit;
    /* Real-time sends of the same signal remain pending in FIFO order. */
    for (struct queued_siginfo *e = current->queued_siginfo; e; e = e->next) {
      if (e->info.si_signo == (int)sig) {
        __atomic_or_fetch(&current->pending_signals, bit, __ATOMIC_SEQ_CST);
        current->thread_directed_signals |= bit;
        break;
      }
    }
    return supplied;
  }
  if (current->mm && current->mm->ref_count <= 1) {
    __atomic_and_fetch(&current->pending_signals, ~bit, __ATOMIC_SEQ_CST);
    return false;
  }
  extern struct thread *global_thread_list;
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->tgid == current->tgid && !(t->thread_directed_signals & bit))
      __atomic_and_fetch(&t->pending_signals, ~bit, __ATOMIC_SEQ_CST);
  }
  return false;
}

static void signal_deliver_frame(struct registers *regs, uint64_t syscall_number,
                                  uint64_t syscall_return_ip) {
  struct thread *current = sched_get_current();
  if (!current)
    return;

  // Never deliver signals when interrupted while in kernel mode!
  // Signals must only be delivered when transitioning back to user space (CPL 3).
  if ((regs->cs & 3) != 3)
    return;

  /* PTRACE_INTERRUPT creates an event-stop even without a pending Unix
   * signal. This hook is deliberately before ordinary signal selection. */
  ptrace_user_return_stop(regs);

  /* A sibling thread put the group into a job-control stop: park here, at
   * the user-mode boundary, until SIGCONT or SIGKILL. */
  jobctl_park(current);

  uint64_t unmaskable = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
  uint64_t pending = current->pending_signals & (~current->signal_mask | unmaskable);
  if (!pending) {
    syscall_restart_return(regs, syscall_number, syscall_return_ip, false, 0);
    return;
  }

  int sig = (current->syscall_dispatch_sigsys || current->seccomp_sigsys) ? SIGSYS : 0;
  /* A fault goes first: its frame is the current one only until another
   * signal's handler runs. */
  uint64_t faults = current->fault_regs_valid && !sig
      ? pending & ((1ULL << (SIGSEGV - 1)) | (1ULL << (SIGBUS - 1)) |
                   (1ULL << (SIGILL - 1)) | (1ULL << (SIGFPE - 1)))
      : 0;
  if (!sig) {
    sig = __builtin_ctzll(faults ? faults : pending) + 1;
  }

  struct kernel_siginfo queued_info;
  bool has_queued_info = false;
  uint64_t bit = (1ULL << (sig - 1));
  if (current->syscall_dispatch_sigsys || current->seccomp_sigsys) {
    /* Dispatch is synchronous and thread-directed, even if other ordinary
     * signals are pending or siblings also have SIGSYS queued. */
    __atomic_and_fetch(&current->pending_signals, ~bit, __ATOMIC_SEQ_CST);
    current->thread_directed_signals &= ~bit;
  } else {
    extern spinlock_t tid_lock;
    spinlock_acquire(&tid_lock);
    has_queued_info = signal_dequeue_locked(current, bit, &queued_info);
    spinlock_release(&tid_lock);
  }
  /* The saved frame is used once. It must not outlive this delivery: a handler
   * may leave with siglongjmp() and never reach sigreturn. */
  if (faults) {
    current->fault_regs_valid = false;
    if (!has_queued_info) {
      *regs = current->fault_regs;
      syscall_number = UINT64_MAX; /* this frame belongs to the original fault */
    }
  }

  if (!current->syscall_dispatch_sigsys && !current->seccomp_sigsys) {
    struct kernel_siginfo trace_info;
    const struct kernel_siginfo *trace_info_ptr = NULL;
    if (has_queued_info) {
      trace_info_ptr = &queued_info;
    } else {
      memset(&trace_info, 0, sizeof(trace_info));
      trace_info.si_signo = sig;
      uint32_t sender = current->signal_sender_pid[sig - 1];
      trace_info.si_code = sender ? current->signal_sender_code[sig - 1]
                                  : 128; /* SI_KERNEL */
      if (sender) {
        trace_info._kill.si_pid = pid_namespace_visible(current, sender);
        trace_info._kill.si_uid = 0;
      }
      if (sig == SIGSEGV || sig == SIGBUS)
        trace_info._sigfault.si_addr = current->fault_addr;
      if (sig == SIGTRAP && regs->int_no == 3) {
        trace_info.si_code = 1; /* TRAP_BRKPT */
        trace_info._sigfault.si_addr = regs->rip ? regs->rip - 1 : 0;
      } else if (sig == SIGTRAP && regs->int_no == 1) {
        trace_info.si_code = 2; /* TRAP_TRACE */
        trace_info._sigfault.si_addr = regs->rip;
      }
      trace_info_ptr = &trace_info;
    }
    int replacement = ptrace_signal_delivery_stop(
        regs, sig, trace_info_ptr);
    if (replacement >= 0) {
      if (replacement == 0) {
        /* Suppressing a signal still has to translate internal restart
         * results before SYSRET; otherwise libc sees a kernel-only errno. */
        syscall_restart_return(regs, syscall_number, syscall_return_ip,
                               false, 0);
        return;
      }
      sig = replacement;
      has_queued_info = false;
    }
  }

  /* A sibling can reset a group disposition during frame construction.
   * Keep one action snapshot through handler selection, restorer and mask. */
  extern spinlock_t tid_lock;
  spinlock_acquire(&tid_lock);
  struct k_sigaction action = current->signal_handlers[sig - 1];
  spinlock_release(&tid_lock);
  struct k_sigaction *sa = &action;

  /* Adjust the saved user context before constructing a signal frame. A
   * handler returning through sigreturn then either re-executes SYSCALL or
   * resumes its caller with EINTR, according to its SA_RESTART policy. */
  bool handler = sa->sa_handler != (void *)SIG_IGN &&
                 sa->sa_handler != (void *)SIG_DFL;
  syscall_restart_return(regs, syscall_number, syscall_return_ip,
                         handler, sa->sa_flags);

  if (sa->sa_handler == (void *)SIG_IGN)
    return;
  if (sa->sa_handler == (void *)SIG_DFL) {
    // Signals whose default action is "ignore"
    if (signal_default_is_ignore(sig))
      return;
    if (sig == SIGCONT || sig == 32 || sig == 33)
      return;
    if (jobctl_is_stop_signal(sig)) {
      /* Default action is a group stop. The syscall result was settled by
       * syscall_restart_return() above, so once continued, deliver whatever
       * arrived meanwhile (a SIGCONT handler, SIGKILL) as a plain return. */
      if (jobctl_do_stop(current, sig))
        signal_deliver_frame(regs, UINT64_MAX, 0);
      return;
    }
    uint32_t sender_pid = current->signal_sender_pid[sig - 1];
    int32_t sender_code = current->signal_sender_code[sig - 1];
    if (has_queued_info) {
      sender_pid = queued_info._kill.si_pid;
      sender_code = queued_info.si_code;
    }
    sender_pid = pid_namespace_visible(current, sender_pid);
    if (KLOG_RATELIMITED("SIGNAL terminate"))
      kprintf("[SIGNAL] Default action (terminate) for sig %llu comm=%s tid=%u sender=%u si_code=%d rip=%llu rsp=%llu rax=%llu\n",
          (unsigned long long)sig, current->comm, current->tid,
          sender_pid, sender_code,
          (unsigned long long)regs->rip, (unsigned long long)regs->rsp,
          (unsigned long long)regs->rax);

    /* abort() and friends leave no other trace of why: show what the thread
     * last wrote to stderr (e.g. a GLib "CRITICAL"/"ERROR" line). */
    if ((sig == SIGABRT || sig == SIGSEGV || sig == SIGILL || sig == SIGFPE ||
         sig == SIGBUS || sig == SIGSYS) && current->last_stderr[0]) {
      kprintf("[SIGNAL]   last stderr of tid=%u (%s): %s\n", current->tid,
            current->comm, current->last_stderr);
    }

    // Print full registers, backtrace, and memory inspection only for fatal crash signals
    if (sig == SIGQUIT || sig == SIGILL || sig == SIGTRAP || sig == SIGABRT ||
        sig == SIGFPE || sig == SIGSEGV || sig == SIGBUS || sig == SIGSYS) {
      uint64_t report_addr = faults ? current->fault_addr : regs->rip;
      /* #BP/#DB were already recorded by their exception handlers before
       * reaching this default-action path. Re-reporting SIGTRAP here duplicates
       * the fault record and, historically, repeated a large dump with IF=0. */
      bool trap_already_reported =
          sig == SIGTRAP && (regs->int_no == 1 || regs->int_no == 3);
      if (!trap_already_reported)
        isr_report_user_fault(regs, sig, report_addr);
      if (process_core_dump_enabled) {
        process_dump_core(current, regs, sig);
      }
    }

    current->exit_status = 128 + sig;
    current->termination_signal = (uint8_t)sig;
    sched_terminate_thread_group(current);
    process_do_exit(128 + sig);
    return;
  }

  if (regs->cs == 0x23 && current->mm && current->mm->compat32) {
    signal_compat_deliver(regs, sig, current, sa,
                          has_queued_info ? &queued_info : NULL);
    return;
  }

  // Determine which stack to deliver the signal on
  bool using_altstack = on_sig_stack(current, regs->rsp);
  uint64_t rsp = regs->rsp;
  if ((sa->sa_flags & SA_ONSTACK) && current->ss_size &&
      !(current->ss_flags & SS_DISABLE) &&
      !using_altstack) {
    // Switch to the alternate signal stack (top = base + size)
    rsp = current->ss_sp + current->ss_size;
    using_altstack = true;
  }

  /*
   * Preserve the interrupted function's SysV x86-64 red zone. Leaf
   * functions may keep live data in the 128 bytes immediately below RSP.
   */
  rsp -= X86_64_RED_ZONE_SIZE;

  uint32_t xsize = signal_xstate_size();
  uint64_t fpstate = 0;
  if (xsize) {
    rsp -= xsize + sizeof(uint32_t);
    rsp &= ~63ULL; /* XRSTOR alignment */
    fpstate = rsp;
  }

  // Push frame to the chosen stack
  rsp -= sizeof(struct sigframe);
  rsp &= ~0xFULL; // 16-byte align for SysV ABI

  /* Check only a frame actually using the alternate stack, including its
   * return address. A normal pthread stack may be below the registered
   * alternate stack; that address ordering is not an overflow. Nested
   * handlers still need this check even without SA_ONSTACK. */
  if (using_altstack && (rsp < 8 || !on_sig_stack(current, rsp - 8))) {
    kprintf("%s", ("[SIGNAL] Altstack underflow during delivery\n"));
    signal_frame_terminate(current);
  }

  if (!vmm_is_user_addr_range_writable(rsp, sizeof(struct sigframe))) {
    kprintf("[SIGNAL] Stack overflow/invalid during delivery sig=%d tid=%u "
          "frame=%#llx size=%llu interrupted_rsp=%#llx alt=%d "
          "ss_sp=%#llx ss_size=%llu ss_flags=%#x sa_flags=%#llx\n",
          sig, current->tid, (unsigned long long)rsp,
          (unsigned long long)sizeof(struct sigframe),
          (unsigned long long)regs->rsp, using_altstack,
          (unsigned long long)current->ss_sp,
          (unsigned long long)current->ss_size, (unsigned)current->ss_flags,
          (unsigned long long)sa->sa_flags);
    signal_frame_terminate(current); // SIGSEGV
  }

  /* VMA permissions do not guarantee that a user page is resident or that
   * breaking fork CoW can allocate a frame. Build on the kernel stack, then
   * use exception-table protected copies so OOM/unmap kills this task rather
   * than panicking at an unguarded memset/store into user memory. */
  uint64_t user_frame = rsp;
  struct sigframe staged_frame;
  struct sigframe *frame = &staged_frame;
  memset(frame, 0, sizeof(struct sigframe));
  frame->regs = *regs;
  uint64_t mask_to_save = current->has_saved_signal_mask ? current->saved_signal_mask : current->signal_mask;
  frame->mask = mask_to_save;
  fill_signal_context(frame, sig, current);
  if (has_queued_info)
    frame->info = queued_info;
  frame->ucontext.uc_mcontext.fpregs =
      user_frame + offsetof(struct sigframe, ucontext.fpregs_mem);
  if (fpstate) {
    /* fill_signal_context just XSAVEd into current->fpu_state. */
    uint8_t *img = current->fpu_state;
    struct fpx_sw_bytes sw = {
      .magic1 = FP_XSTATE_MAGIC1,
      .extended_size = xsize + sizeof(uint32_t),
      .xfeatures = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE),
      .xstate_size = xsize,
    };
    memcpy(img + 464, &sw, sizeof(sw));
    uint32_t magic2 = FP_XSTATE_MAGIC2;
    if (!vmm_is_user_addr_range_writable(fpstate, xsize + sizeof(magic2)) ||
        copy_to_user((void *)fpstate, img, xsize) ||
        copy_to_user((void *)(fpstate + xsize), &magic2, sizeof(magic2))) {
      kprintf("%s", ("[SIGNAL] Cannot write xstate frame\n"));
      signal_frame_terminate(current);
      return;
    }
    memset(img + 464, 0, sizeof(sw));
    frame->ucontext.uc_mcontext.fpregs = fpstate;
    frame->ucontext.uc_flags |= UC_FP_XSTATE;
  }
  if (copy_to_user((void *)user_frame, frame, SIGFRAME_USER_SIZE)) {
    kprintf("%s", ("[SIGNAL] Cannot write signal frame\n"));
    signal_frame_terminate(current);
    return;
  }
  current->has_saved_signal_mask = false;

  regs->rip = (uint64_t)sa->sa_handler;
  regs->rdi = sig;
  if (sa->sa_flags & SA_SIGINFO) {
    regs->rsi = user_frame + offsetof(struct sigframe, info);
    regs->rdx = user_frame + offsetof(struct sigframe, ucontext);
  }

  // Set up return
  rsp -= 8;
  if (!vmm_is_user_addr_range_writable(rsp, 8)) {
    kprintf("%s", ("[SIGNAL] Stack overflow during return setup\n"));
    signal_frame_terminate(current);
  }

  if (sa->sa_flags & SA_RESTORER) {
    uint64_t restorer = (uint64_t)sa->sa_restorer;
    if (copy_to_user((void *)rsp, &restorer, sizeof(restorer))) {
      kprintf("%s", ("[SIGNAL] Cannot write signal restorer\n"));
      signal_frame_terminate(current);
      return;
    }
  } else {
    // If no restorer, we'd need a kernel trampoline. We'll warn for now.
    kprintf("%s", ("[SIGNAL] No SA_RESTORER for sig "));
    kprintf("%llu", (unsigned long long)(sig));
    kprintf("%s", ("\n"));
  }
  regs->rsp = rsp;

  current->signal_mask |= sa->sa_mask;
  if (!(sa->sa_flags & SA_NODEFER)) {
    current->signal_mask |= (1ULL << (sig - 1));
  }
  current->last_report_sig = 0;
}

// Helper to deliver from syscall context
void signal_deliver(struct registers *regs) {
  signal_deliver_frame(regs, UINT64_MAX, 0);
}

static void signal_syscall_return(struct syscall_regs *sregs, uint64_t number,
                                   uint64_t return_ip) {
  /* int 0x80 delivers default actions using its original interrupt frame.
   * i386 custom signal frames are not implemented yet. */
  if (sregs->user_cs == 0x23) {
    /* Compat translation does not retain the original i386 syscall number.
     * It cannot replay an int 0x80 here; do not expose restart codes. */
    if (number != UINT64_MAX && syscall_restart_error(sregs->rax))
      sregs->rax = (uint64_t)-4;
    return;
  }
  /* rt_sigreturn has already selected the restored context for IRETQ.
   * A signal requeued inside a handler becomes unblocked here: deliver it
   * against that context, rather than libc's now-finished restorer syscall.
   * Handler frame updates must reach the same registers assembly restores. */
  struct thread *current = sched_get_current();
  if (current && number == SYS_RT_SIGRETURN) {
    signal_deliver_frame(&current->sigreturn_regs, UINT64_MAX, 0);
    return;
  }
  struct registers regs = {0};
  regs.rdi = sregs->rdi;
  regs.rsi = sregs->rsi;
  regs.rdx = sregs->rdx;
  regs.r10 = sregs->r10;
  regs.r8 = sregs->r8;
  regs.r9 = sregs->r9;
  regs.rax = sregs->rax;
  regs.rbx = sregs->rbx;
  regs.rbp = sregs->rbp;
  regs.r12 = sregs->r12;
  regs.r13 = sregs->r13;
  regs.r14 = sregs->r14;
  regs.r15 = sregs->r15;
  regs.rip = sregs->rip;
  regs.rflags = sregs->rflags;
  regs.rcx = sregs->rip; /* Architectural SYSCALL clobbers */
  regs.r11 = sregs->rflags;
  regs.rsp = sregs->rsp;
  regs.cs = 0x33;
  regs.ss = 0x2B; // Standard user segments

  signal_deliver_frame(&regs, number, return_ip);

  // Sync back
  sregs->rdi = regs.rdi;
  sregs->rsi = regs.rsi;
  sregs->rdx = regs.rdx;
  sregs->r10 = regs.r10;
  sregs->r8 = regs.r8;
  sregs->r9 = regs.r9;
  sregs->rax = regs.rax;
  sregs->rbx = regs.rbx;
  sregs->rbp = regs.rbp;
  sregs->r12 = regs.r12;
  sregs->r13 = regs.r13;
  sregs->r14 = regs.r14;
  sregs->r15 = regs.r15;
  sregs->rip = regs.rip;
  sregs->rflags = regs.rflags;
  sregs->rsp = regs.rsp;
}

void signal_deliver_syscall(struct syscall_regs *sregs) {
  signal_syscall_return(sregs, UINT64_MAX, 0);
}

void signal_finish_syscall(struct syscall_regs *sregs, uint64_t number,
                            uint64_t return_ip) {
  signal_syscall_return(sregs, number, return_ip);
}
