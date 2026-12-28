#include "syscall_internal.h"

#if SYSCALL_LOG
static void log_syscall_entry(struct syscall_regs *regs, struct thread *t) {
  if (!syscall_log_allowed(t))
    return;

  /* Single kprintf so the line is one serial/ring dispatch. The old version
   * emitted ~15 separate calls, so two traced tasks on different
   * CPUs interleaved mid-line and the log was unparseable. */
  const char *name = syscall_get_name(regs->rax);
  kprintf("[SYSCALL] %s(0x%llx) pid=%u tid=%u comm=%s rip=0x%llx args=(0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx)\n",
        name ? name : "unknown",
        (unsigned long long)regs->rax,
        t ? t->tgid : 0,
        t ? t->tid : 0,
        (t && t->comm[0]) ? t->comm : "?",
        (unsigned long long)regs->rip,
        (unsigned long long)regs->rdi,
        (unsigned long long)regs->rsi,
        (unsigned long long)regs->rdx,
        (unsigned long long)regs->r10,
        (unsigned long long)regs->r8,
        (unsigned long long)regs->r9);
}
#endif

/* Filtered-mode trace: one compact line per failing syscall.  Successful calls
 * already have their entry line, and on a rendering bug the interesting event
 * is almost always the ENOENT/EINVAL/ENOSYS that follows one of them. */
#if SYSCALL_LOG == 2 || SYSCALL_LOG == 3
static void log_syscall_error(uint64_t syscall_num, struct thread *t,
                              int64_t ret) {
  if (ret >= 0 || ret < -4095 || !syscall_log_allowed(t))
    return;
  const char *name = syscall_get_name(syscall_num);
  kprintf("[SYSCALL] FAIL %s errno=%lld pid=%u comm=%s\n",
        name ? name : "unknown", (long long)-ret,
        t ? t->tgid : 0, (t && t->comm[0]) ? t->comm : "?");
}
#endif

static void log_unimplemented_syscall(struct syscall_regs *regs, struct thread *t) {
  if (regs) {
    sysdiag_record_missing_syscall(regs->rax, t, regs);
  }
}

static bool mmap_failure_is_address_probe(const uint64_t args[6]) {
  /* Wine get_host_addr_space_limit() tries descending powers of two with
   * a one-page PROT_NONE anonymous MAP_FIXED_NOREPLACE reservation. These
   * addresses must fail above our canonical user range; they are not OOM.
   * Match the request, not the process name, and leave real reservations
   * (including valid-address ENOMEM) in the diagnostic reporting budget. */
  uint64_t addr = args[0];
  return addr > USER_SPACE_LIMIT && !(addr & (addr - 1)) &&
         args[1] == 4096 && args[2] == 0 &&
         (args[3] == 0x100022 || args[3] == 0x104022) &&
         (uint32_t)args[4] == UINT32_MAX && args[5] == 0;
}

static inline void record_syscall_error(struct thread *t, uint64_t syscall_num, int64_t err) {
  if (!t) return;
  t->last_error_code = err;
  t->last_error_syscall_num = syscall_num;
  if (syscall_num == SYS_MMAP && err == -12 &&
      !mmap_failure_is_address_probe(t->last_syscall_args)) {
    /* Preserve the failing reservation in the log before rt_sigreturn or a
     * crash handler replaces last_syscall_args. Bound retries globally. */
    static uint32_t mmap_failure_reports;
    if (__atomic_fetch_add(&mmap_failure_reports, 1, __ATOMIC_RELAXED) < 16)
      kprintf("[MMAP-FAIL] tid=%u comm=%s addr=0x%llx len=0x%llx prot=0x%llx flags=0x%llx fd=0x%llx off=0x%llx cursor=0x%llx\n",
            t->tid, t->comm,
            (unsigned long long)t->last_syscall_args[0],
            (unsigned long long)t->last_syscall_args[1],
            (unsigned long long)t->last_syscall_args[2],
            (unsigned long long)t->last_syscall_args[3],
            (unsigned long long)t->last_syscall_args[4],
            (unsigned long long)t->last_syscall_args[5],
            (unsigned long long)(t->mm ? t->mm->mmap_next_addr : 0));
  }
}

void thread_update_fastpath_state(struct thread *t) {
  if (!t) return;
  bool disabled = t->tracer_tid || t->syscall_dispatch_enabled ||
                  seccomp_mode(t) || t->rseq_addr ||
                  thread_has_pending_signal(t) ||
                  t->pid_ns != NULL || t->is_main_session;
  t->fastpath_disabled = disabled ? 1 : 0;
  t->identity_cached_pid = t->tgid ? t->tgid : t->tid;
  t->identity_cached_tid = t->tid;
  t->identity_cached_uid = t->uid;
  t->identity_cached_gid = t->gid;
  t->identity_cached_euid = t->euid;
  t->identity_cached_egid = t->egid;
}

/* /proc/sysprof: per-syscall call counts and TSC cycles (wall time inside the
 * handler) across all processes since boot or the last reset, plus the same
 * totals per image in /proc/<pid>/status, to locate startup cost. */
static uint64_t sysprof_count[MAX_SYSCALL];
static uint64_t sysprof_cycles[MAX_SYSCALL];

#ifdef SYSCALL_PROF
static inline void sysprof_account(struct thread *t, uint64_t num, uint64_t t0) {
  uint64_t dt = rdtsc() - t0;
  __atomic_add_fetch(&sysprof_count[num], 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&sysprof_cycles[num], dt, __ATOMIC_RELAXED);
  if (t && t->mm) {
    if (t->mm->ref_count == 1) {
      t->mm->nr_syscalls++;
      t->mm->syscall_cycles += dt;
    } else {
      __atomic_add_fetch(&t->mm->nr_syscalls, 1, __ATOMIC_RELAXED);
      __atomic_add_fetch(&t->mm->syscall_cycles, dt, __ATOMIC_RELAXED);
    }
  }
}
#endif

void syscall_prof_reset(void) {
  for (uint32_t i = 0; i < MAX_SYSCALL; i++) {
    __atomic_store_n(&sysprof_count[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sysprof_cycles[i], 0, __ATOMIC_RELAXED);
  }
}

/* Top syscalls by total time, most expensive first. */
uint32_t syscall_prof_format(char *buf, uint32_t cap) {
  enum { TOP = 40 };
  uint16_t top[TOP];
  uint64_t cyc[TOP];
  uint32_t n = 0;
  uint64_t all_count = 0, all_cycles = 0;
  for (uint32_t i = 0; i < MAX_SYSCALL; i++) {
    uint64_t c = __atomic_load_n(&sysprof_cycles[i], __ATOMIC_RELAXED);
    all_count += __atomic_load_n(&sysprof_count[i], __ATOMIC_RELAXED);
    all_cycles += c;
    if (!c || (n == TOP && c <= cyc[TOP - 1]))
      continue;
    uint32_t j = n < TOP ? n++ : TOP - 1;
    while (j > 0 && cyc[j - 1] < c) {
      top[j] = top[j - 1];
      cyc[j] = cyc[j - 1];
      j--;
    }
    top[j] = (uint16_t)i;
    cyc[j] = c;
  }
  int len = snprintf(buf, cap, "total %llu calls %llu us\n%-24s %10s %12s %8s\n",
                     (unsigned long long)all_count,
                     (unsigned long long)(tsc_cycles_to_ns(all_cycles) / 1000),
                     "syscall", "calls", "total_us", "avg_us");
  for (uint32_t k = 0; k < n && len > 0 && (uint32_t)len < cap; k++) {
    uint64_t calls = __atomic_load_n(&sysprof_count[top[k]], __ATOMIC_RELAXED);
    uint64_t us = tsc_cycles_to_ns(cyc[k]) / 1000;
    const char *name = syscall_get_name(top[k]);
    char num[16];
    if (!name) {
      snprintf(num, sizeof(num), "#%u", top[k]);
      name = num;
    }
    len += snprintf(buf + len, cap - (uint32_t)len, "%-24s %10llu %12llu %8llu\n",
                    name, (unsigned long long)calls, (unsigned long long)us,
                    (unsigned long long)(calls ? us / calls : 0));
  }
  if (len < 0)
    return 0;
  return (uint32_t)len < cap ? (uint32_t)len : cap - 1;
}

/* System calls that hold references to files or folders while they run, see
 * sched_file_hold_enter(). */
static const bool syscall_file_hold[MAX_SYSCALL] = {
    [SYS_READ ... SYS_LSTAT] = true, [SYS_LSEEK] = true, [SYS_MMAP] = true,
    [SYS_MUNMAP] = true, [SYS_PREAD64 ... SYS_ACCESS] = true,
    [SYS_MREMAP ... SYS_MADVISE] = true, [SYS_DUP] = true, [SYS_DUP2] = true,
    [SYS_DUP3] = true, [SYS_SENDFILE] = true, [SYS_EXECVE] = true,
    [SYS_EXECVEAT] = true, [SYS_FCNTL ... SYS_LCHOWN] = true,
    [SYS_UTIME] = true, [SYS_MKNOD] = true, [SYS_STATFS] = true,
    [SYS_FSTATFS] = true, [SYS_CHROOT] = true, [SYS_SYNC] = true,
    [SYS_READAHEAD ... SYS_FREMOVEXATTR] = true, [SYS_GETDENTS64] = true,
    [SYS_FADVISE64] = true, [SYS_UTIMES] = true,
    [SYS_INOTIFY_ADD_WATCH] = true, [SYS_OPENAT ... SYS_FACCESSAT] = true,
    [SYS_SPLICE] = true, [SYS_SYNC_FILE_RANGE] = true, [SYS_UTIMENSAT] = true,
    [SYS_FALLOCATE] = true, [SYS_PREADV] = true, [SYS_PWRITEV] = true,
    [SYS_NAME_TO_HANDLE_AT] = true, [SYS_OPEN_BY_HANDLE_AT] = true,
    [SYS_SYNCFS] = true, [SYS_RENAMEAT2] = true, [SYS_COPY_FILE_RANGE] = true,
    [SYS_STATX] = true, [SYS_CLOSE_RANGE] = true, [SYS_FACCESSAT2] = true,
    [SYS_FCHMODAT2] = true,
};

static inline __attribute__((always_inline)) void
syscall_dispatch(struct syscall_regs *regs, struct thread *t) {
  /* Foreign syscall numbers and argument ABIs must be intercepted before
   * looking up Linux handlers or recording missing Linux syscalls. */
  if (t && __builtin_expect(t->syscall_dispatch_enabled, 0) &&
      syscall_user_dispatch_intercept(t, regs))
    return;

  uint64_t syscall_num = regs->rax;
  uint64_t syscall_return_ip = regs->rip;

#if !SYSCALL_LOG
  /* Ultra-Fast Path: Trivial read-only process and thread identity queries */
  if (__builtin_expect(t && !t->tracer_tid && !t->syscall_dispatch_enabled &&
                       !seccomp_mode(t) && !t->rseq_addr &&
                       !thread_has_pending_signal(t) &&
                       !__atomic_load_n(&t->need_resched, __ATOMIC_RELAXED), 1)) {
    switch (syscall_num) {
      case SYS_GETPID: {
        uint64_t pid = t->is_main_session ? 1 : (t->pid_ns ? pid_namespace_visible(t, t->tgid ? t->tgid : t->tid) : (t->tgid ? t->tgid : t->tid));
        regs->rax = pid;
        t->last_syscall_num = SYS_GETPID;
        t->last_syscall_ret = pid;
        return;
      }
      case SYS_GETTID: {
        uint64_t tid = t->is_main_session ? 1 : (t->pid_ns ? pid_namespace_tid(t, t) : t->tid);
        regs->rax = tid;
        t->last_syscall_num = SYS_GETTID;
        t->last_syscall_ret = tid;
        return;
      }
      case SYS_GETUID:
        regs->rax = t->uid;
        t->last_syscall_num = SYS_GETUID;
        t->last_syscall_ret = t->uid;
        return;
      case SYS_GETGID:
        regs->rax = t->gid;
        t->last_syscall_num = SYS_GETGID;
        t->last_syscall_ret = t->gid;
        return;
      case SYS_GETEUID:
        regs->rax = t->euid;
        t->last_syscall_num = SYS_GETEUID;
        t->last_syscall_ret = t->euid;
        return;
      case SYS_GETEGID:
        regs->rax = t->egid;
        t->last_syscall_num = SYS_GETEGID;
        t->last_syscall_ret = t->egid;
        return;
      case SYS_GETPPID: {
        uint64_t ppid = t->parent ? (t->pid_ns ? pid_namespace_visible(t, t->parent->tgid ? t->parent->tgid : t->parent->tid) : (t->parent->tgid ? t->parent->tgid : t->parent->tid)) : 0;
        regs->rax = ppid;
        t->last_syscall_num = SYS_GETPPID;
        t->last_syscall_ret = ppid;
        return;
      }
    }
  }
#endif

  if (t) {
    __atomic_store_n(&t->in_syscall, true, __ATOMIC_RELAXED);
    t->last_syscall_num = syscall_num;
    t->last_syscall_args[0] = regs->rdi;
    t->last_syscall_args[1] = regs->rsi;
    t->last_syscall_args[2] = regs->rdx;
    t->last_syscall_args[3] = regs->r10;
    t->last_syscall_args[4] = regs->r8;
    t->last_syscall_args[5] = regs->r9;
    t->last_syscall_user_rip = syscall_return_ip;
    t->last_syscall_user_rsp = regs->rsp;
    if (syscall_num <= 1 || syscall_num == 17 || syscall_num == 18)
      t->last_io_started_tsc = rdtsc();
  }

  if (t && __builtin_expect(t->tracer_tid && t->ptrace_syscall_trace, 0)) {
    ptrace_syscall_enter(t, regs);
    syscall_num = regs->rax;
    syscall_return_ip = regs->rip;
    t->last_syscall_num = syscall_num;
    t->last_syscall_args[0] = regs->rdi;
    t->last_syscall_args[1] = regs->rsi;
    t->last_syscall_args[2] = regs->rdx;
    t->last_syscall_args[3] = regs->r10;
    t->last_syscall_args[4] = regs->r8;
    t->last_syscall_args[5] = regs->r9;
  }

  if (t && __builtin_expect(!t->seccomp_compat_dispatch && seccomp_mode(t), 0)) {
    uint64_t args[6] = {regs->rdi, regs->rsi, regs->rdx,
                         regs->r10, regs->r8, regs->r9};
    if (!seccomp_syscall(t, regs, (uint32_t)syscall_num, 0xC000003E, args))
      goto finish_filtered;
  }

  if (__builtin_expect(syscall_num >= MAX_SYSCALL, 0)) {
    log_unimplemented_syscall(regs, t);
    regs->rax = (uint64_t)-38; // ENOSYS
    if (t) {
      t->last_syscall_ret = (int64_t)-38;
      record_syscall_error(t, syscall_num, -38);
      if (__builtin_expect(t->rseq_addr != 0, 0)) {
        rseq_update_cpu_id(t);
        rseq_maybe_abort(t, &regs->rip);
      }
      if (__builtin_expect(t->tracer_tid && t->ptrace_syscall_trace, 0))
        ptrace_syscall_exit(t, regs);
      if (thread_has_pending_signal(t) || t->ptrace_stop_pending) {
        signal_finish_syscall(regs, syscall_num, syscall_return_ip);
        t->restore_callee_regs = 1;
      }
      __atomic_store_n(&t->in_syscall, false, __ATOMIC_RELAXED);
    }
    return;
  }

  // Check raw handlers first (e.g. fork needs the full register frame)
  if (__builtin_expect(raw_syscall_table[syscall_num] != NULL, 0)) {
    syscall_raw_handler_t raw_handler = raw_syscall_table[syscall_num];
    bool held = syscall_file_hold[syscall_num] && sched_file_hold_enter();
#if SYSCALL_LOG
    log_syscall_entry(regs, t);
#endif
#ifdef SYSCALL_PROF
    uint64_t sp_t0 = rdtsc();
    regs->rax = raw_handler(regs);
    sysprof_account(t, syscall_num, sp_t0);
#else
    regs->rax = raw_handler(regs);
#endif
    if (held)
      sched_file_hold_exit();
#if SYSCALL_LOG == 2 || SYSCALL_LOG == 3
    log_syscall_error(syscall_num, t, (int64_t)regs->rax);
#endif
    if (t) {
      t->last_syscall_ret = (int64_t)regs->rax;
      if (__builtin_expect((int64_t)regs->rax < 0 && (int64_t)regs->rax >= -4095, 0)) {
        record_syscall_error(t, syscall_num, (int64_t)regs->rax);
        sysdiag_record_syscall_error(syscall_num, (int64_t)regs->rax, t, regs);
      }
      if (__builtin_expect(t->rseq_addr != 0, 0)) {
        rseq_update_cpu_id(t);
        rseq_maybe_abort(t, &regs->rip);
      }
    }
    if (__builtin_expect(t && t->tracer_tid && t->ptrace_syscall_trace, 0))
      ptrace_syscall_exit(t, regs);
    if (__builtin_expect(syscall_restart_error(regs->rax) ||
                         (t && thread_has_pending_signal(t)), 0)) {
      signal_finish_syscall(regs, syscall_num, syscall_return_ip);
      if (t) t->restore_callee_regs = 1;
    }
    if (t && __builtin_expect(t->has_saved_signal_mask, 0)) {
      t->signal_mask = t->saved_signal_mask;
      t->has_saved_signal_mask = false;
    }
    if (t)
      __atomic_store_n(&t->in_syscall, false, __ATOMIC_RELAXED);
    if (t && __builtin_expect(syscall_num == SYS_RT_SIGRETURN, 0)) {
      /* No scheduling or signal delivery may follow publication: a fatal
       * pending signal can switch to an unrelated task on this CPU. Keep
       * its syscall return from consuming the dead task's register frame. */
      __asm__ volatile("cli" ::: "memory");
      cpu_get_current()->sigreturn_frame = (uint64_t)&t->sigreturn_regs;
      __asm__ volatile("" ::: "memory");
    }
    return;
  }

  syscall_handler_t handler = syscall_table[syscall_num];
  if (__builtin_expect(!handler, 0)) {
    log_unimplemented_syscall(regs, t);
    regs->rax = (uint64_t)-38; // ENOSYS
    if (t) {
      t->last_syscall_ret = (int64_t)-38;
      record_syscall_error(t, syscall_num, -38);
      if (__builtin_expect(t->rseq_addr != 0, 0)) {
        rseq_update_cpu_id(t);
        rseq_maybe_abort(t, &regs->rip);
      }
      if (__builtin_expect(t->tracer_tid && t->ptrace_syscall_trace, 0))
        ptrace_syscall_exit(t, regs);
      if (thread_has_pending_signal(t) || t->ptrace_stop_pending)
        signal_finish_syscall(regs, syscall_num, syscall_return_ip);
      __atomic_store_n(&t->in_syscall, false, __ATOMIC_RELAXED);
    }
    return;
  }

#if SYSCALL_LOG
  log_syscall_entry(regs, t);
#endif

  bool held = syscall_file_hold[syscall_num] && sched_file_hold_enter();
#ifdef SYSCALL_PROF
  uint64_t sp_t0 = rdtsc();
  regs->rax =
      handler(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
  sysprof_account(t, syscall_num, sp_t0);
#else
  regs->rax =
      handler(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
#endif
  if (held)
    sched_file_hold_exit();
#if SYSCALL_LOG == 2 || SYSCALL_LOG == 3
  log_syscall_error(syscall_num, t, (int64_t)regs->rax);
#endif

finish_filtered:
  if (t) {
    t->last_syscall_ret = (int64_t)regs->rax;
    if (__builtin_expect((int64_t)regs->rax < 0 && (int64_t)regs->rax >= -4095, 0)) {
      record_syscall_error(t, syscall_num, (int64_t)regs->rax);
      sysdiag_record_syscall_error(syscall_num, (int64_t)regs->rax, t, regs);
    }
  }

  /* Preemption punt.  IRQs are on throughout the dispatch (syscall_entry
   * sti), so the timer can already preempt; this remains the deterministic
   * point where a syscall that woke a more eligible thread on this CPU - an
   * X11 client writing a request that wakes the server - yields promptly. */
  if (t && __builtin_expect(__atomic_load_n(&t->need_resched, __ATOMIC_ACQUIRE), 0))
    sched_check_resched(true);

  /* rseq: publish the current CPU and abort any critical section this
   * syscall (or a preemption during it) interrupted, before signal delivery
   * possibly redirects RIP to a handler. */
  if (t && __builtin_expect(t->rseq_addr != 0, 0)) {
    rseq_update_cpu_id(t);
    rseq_maybe_abort(t, &regs->rip);
  }

  if (t && __builtin_expect(t->tracer_tid && t->ptrace_syscall_trace, 0))
    ptrace_syscall_exit(t, regs);

  /* Signal frame conversion copies the complete register set. Keep it off the
   * syscall hot path unless this thread can actually deliver a signal. */
  if (__builtin_expect(syscall_restart_error(regs->rax) ||
                       (t && thread_has_pending_signal(t)), 0)) {
    signal_finish_syscall(regs, syscall_num == SYS_RT_SIGRETURN ? UINT64_MAX : syscall_num,
                           syscall_return_ip);
    if (t) t->restore_callee_regs = 1;
  }
  if (t && __builtin_expect(t->has_saved_signal_mask, 0)) {
    t->signal_mask = t->saved_signal_mask;
    t->has_saved_signal_mask = false;
  }
  if (t)
    __atomic_store_n(&t->in_syscall, false, __ATOMIC_RELAXED);
}

void syscall_dispatcher(struct syscall_regs *regs) {
  struct thread *t = sched_get_current();
  sched_cputime_enter(t);
  syscall_dispatch(regs, t);
  sched_cputime_exit(t);
}

// Core initialization
void syscall_init(void) {
  sysdiag_init();
  // Register all syscall subsystems
  syscall_register_io();
  syscall_register_process();
  syscall_register_kcmp();
  syscall_register_mm();
  syscall_register_arch();
  syscall_register_signal();
  syscall_register_socket();
  syscall_register_epoll();
  syscall_register_poll();
  syscall_register_shm();
  syscall_register_sem();
  syscall_register_futex();
  syscall_register_aio();
  syscall_register_timer();

  syscall_init_cpu();

#if SYSCALL_LOG == 2
  kprintf("%s", ("[SYSCALL] browser-only trace active (badwolf/WebKit/bwrap)\n"));
#elif SYSCALL_LOG == 3
  kprintf("%s", ("[SYSCALL] sddm-only trace active (sddm/Xorg/greeter)\n"));
#elif SYSCALL_LOG == 1
  kprintf("%s", ("[SYSCALL] tracing every syscall (SYSCALL_LOG=1)\n"));
#endif

  kprintf("%s", ("[OK] Syscall Infrastructure (MSRs) initialized.\n"));
}

/* Per-CPU SYSCALL/SYSRET configuration.  EFER is a per-core register and the
 * AP trampoline only sets LME|NXE, so an AP that runs a user thread without
 * this faults every `syscall` instruction with #UD (SIGILL); STAR/LSTAR/
 * FMASK are per-core too.  Call once per CPU before user code can run on it;
 * syscall_init() calls it for the BSP. */
void syscall_init_cpu(void) {
  uint64_t efer = rdmsr(IA32_EFER);
  efer |= IA32_EFER_SCE | (1ULL << 11);
  wrmsr(IA32_EFER, efer);

  uint64_t star = ((uint64_t)0x23 << 48) | ((uint64_t)0x08 << 32);
  wrmsr(IA32_STAR, star);

  wrmsr(IA32_LSTAR, (uint64_t)syscall_entry);

  /* Mask IF and AC on SYSCALL entry.  IF protects the swapgs + stack-switch
   * window before any entry-code instruction runs (an interrupt there would
   * see kernel CS with user GS or a user stack); syscall_entry.asm runs sti
   * as soon as the kernel stack and GS are in place, so the dispatch itself
   * is interruptible.  Clearing AC matters for SMAP: RFLAGS.AC is
   * user-settable (popfq), and without this a process could enter the kernel
   * with AC already set and bypass supervisor access prevention for the
   * whole syscall.  syscall_entry.asm re-opens AC deliberately, only for
   * the dispatch window. */
  /* Mask TF, IF, DF, IOPL, NT, and AC on SYSCALL entry so userspace cannot
   * enter the pre-swapgs/stack-switch window with single-stepping (#DB),
   * interrupts, direction flag, or SMAP AC bypass enabled. */
  wrmsr(IA32_FMASK, 0x47700ULL);
}
