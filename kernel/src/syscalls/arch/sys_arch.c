// Architecture Syscalls: arch_prctl

#include "sys_arch_internal.h"

// arch_prctl sub-commands (Linux x86_64)
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

// MSR addresses
#define IA32_FS_BASE 0xC0000100
#define IA32_GS_BASE 0xC0000101
#define IA32_KERNEL_GS_BASE 0xC0000102

static int is_canonical_user_addr(uint64_t addr) {
  return addr < 0x0000800000000000ULL;
}

// sys_arch_prctl
// Linux ABI: arch_prctl(code, addr)
//   rdi = code, rsi = addr
uint64_t sys_arch_prctl(uint64_t code, uint64_t addr, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  switch (code) {
  case ARCH_SET_FS:
    if (!is_canonical_user_addr(addr)) {
      kprintf("[ARCH_PRCTL] Reject non-canonical SET_FS = %llu\n",
            (unsigned long long)addr);
      return (uint64_t)-22; // -EINVAL
    }
    wrmsr(IA32_FS_BASE, addr);
    {
      struct thread *cur = sched_get_current();
      if (cur)
        cur->fs_base = addr;
    }
    return 0;

  case ARCH_GET_FS:
    // addr is a pointer to a uint64_t in userspace where we store the value.
    if (addr) {
      if (!is_user_range((const void *)addr, sizeof(uint64_t)))
        return (uint64_t)-14;
      uint64_t val = rdmsr(IA32_FS_BASE);
      if (copy_to_user((void *)addr, &val, sizeof(val)) != 0)
        return (uint64_t)-14;
    }
    return 0;

  case ARCH_SET_GS:
    if (!is_canonical_user_addr(addr)) {
      kprintf("%s", ("[ARCH_PRCTL] Reject non-canonical SET_GS = "));
      kprintf("%llu", (unsigned long long)(addr));
      kprintf("%s", ("\n"));
      return (uint64_t)-22; // -EINVAL
    }
    // For user GS, we write to KERNEL_GS_BASE (swapgs swaps it in/out).
    // After sysret + swapgs, this becomes the active GS for userspace.
    wrmsr(IA32_KERNEL_GS_BASE, addr);
    {
      struct thread *cur = sched_get_current();
      if (cur)
        cur->gs_base = addr;
    }
    return 0;

  case ARCH_GET_GS:
    if (addr) {
      if (!is_user_range((const void *)addr, sizeof(uint64_t)))
        return (uint64_t)-14;
      uint64_t val = rdmsr(IA32_KERNEL_GS_BASE);
      if (copy_to_user((void *)addr, &val, sizeof(val)) != 0)
        return (uint64_t)-14;
    }
    return 0;

  case 0x5002: // ARCH_SHSTK_DISABLE (20482)
    kprintf("%s", ("[ARCH_PRCTL] ARCH_SHSTK_DISABLE handled\n"));
    return 0;

  case 0x5005: // ARCH_SHSTK_STATUS
    if (addr && is_user_range((const void *)addr, sizeof(uint64_t))) {
      uint64_t zero = 0;
      if (copy_to_user((void *)addr, &zero, sizeof(zero)) != 0)
        return (uint64_t)-14;
      return 0;
    }
    return (uint64_t)-14;

  default:
    kprintf("%s", ("[ARCH_PRCTL] Unknown code: "));
    kprintf("%llu", (unsigned long long)(code));
    kprintf("%s", ("\n"));
    return (uint64_t)-22; // -EINVAL
  }
}

/* Seconds and nanoseconds of clock @clk_id. Returns 0 or -EINVAL. */
int clock_read(uint64_t clk_id, uint64_t ts[2]) {
  uint64_t ns = lapic_timer_get_ns();
  uint64_t sec = ns / 1000000000ULL;
  uint64_t nsec = ns % 1000000000ULL;

  switch (clk_id) {
  case 0: // CLOCK_REALTIME
  case 5: // CLOCK_REALTIME_COARSE (map to REALTIME)
    ts[0] = rtc_get_boot_timestamp() + sec;
    ts[1] = nsec;
    return 0;
  case 1: // CLOCK_MONOTONIC
  case 4: // CLOCK_MONOTONIC_RAW
  case 6: // CLOCK_MONOTONIC_COARSE (map to monotonic)
  case 7: // CLOCK_BOOTTIME (map to monotonic for simplicity)
  case 11: // CLOCK_TAI (map to monotonic)
    ts[0] = sec;
    ts[1] = nsec;
    return 0;
  default: {
    /* CPU-time clocks: fixed ids 2/3 name the caller's process/thread, and
     * negative ids are Linux's dynamic clock ids from pthread_getcpuclockid()
     * / clock_getcpuclockid(): ~id << 3 | per-thread bit (4) | type (0 PROF,
     * 1 VIRT, 2 SCHED). HotSpot reads these for GC and compiler threads; a
     * wall-clock answer (or EINVAL) misreports every thread as fully busy. */
    struct thread *cur = sched_get_current();
    uint32_t id;
    bool group, user_only;
    if (clk_id == 3 && cur) {
      uint64_t cpu_ns = sched_current_runtime_ns();
      ts[0] = cpu_ns / 1000000000ULL;
      ts[1] = cpu_ns % 1000000000ULL;
      return 0;
    }
    if (clk_id == 2 || clk_id == 3) {
      if (!cur)
        return -22;
      group = clk_id == 2;
      id = group ? (cur->tgid ? cur->tgid : cur->tid) : cur->tid;
      user_only = false;
    } else if ((int64_t)clk_id < 0 && (clk_id & 3) != 3) {
      id = (uint32_t)~((int64_t)clk_id >> 3);
      group = !(clk_id & 4);
      user_only = (clk_id & 3) == 1;
    } else {
      return -22; // EINVAL
    }
    uint64_t cpu_ns, system_ns;
    if (!sched_cputime_ns(id, group, &cpu_ns, &system_ns))
      return -22; // EINVAL (ESRCH on Linux for dead threads)
    if (!user_only)
      cpu_ns += system_ns;
    ts[0] = cpu_ns / 1000000000ULL;
    ts[1] = cpu_ns % 1000000000ULL;
    return 0;
  }
  }
}

uint64_t sys_clock_gettime(uint64_t clk_id, uint64_t tp_ptr, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (!tp_ptr || !is_user_range((const void *)tp_ptr, 16))
    return (uint64_t)-14; // EFAULT
  uint64_t ts[2];
  int err = clock_read(clk_id, ts);
  if (err)
    return (uint64_t)(int64_t)err;
  return copy_to_user((void *)tp_ptr, ts, sizeof(ts)) ? (uint64_t)-14 : 0;
}

uint64_t sys_clock_getres(uint64_t clk_id, uint64_t tp_ptr, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)clk_id;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (!tp_ptr)
    return 0; // Linux allows NULL res
  if (!is_user_range((const void *)tp_ptr, 16))
    return (uint64_t)-14; // EFAULT

  // TSC-based clock has ~1ns resolution
  uint64_t ts[2] = {0, 1};
  return copy_to_user((void *)tp_ptr, ts, sizeof(ts)) ? (uint64_t)-14 : 0;
}

static uint64_t clock_now_ns(uint64_t clk_id) {
  uint64_t mono_ns = lapic_timer_get_ns();

  switch (clk_id) {
  case 0:  // CLOCK_REALTIME
  case 4:  // CLOCK_REALTIME_COARSE
    return rtc_get_boot_timestamp() * 1000000000ULL + mono_ns;
  case 1:  // CLOCK_MONOTONIC
  case 6:  // CLOCK_MONOTONIC_COARSE
  case 7:  // CLOCK_BOOTTIME
  case 11: // CLOCK_TAI
  case 2:  // CLOCK_PROCESS_CPUTIME_ID
  case 3:  // CLOCK_THREAD_CPUTIME_ID
    return mono_ns;
  default:
    return UINT64_MAX;
  }
}

static int sleep_copy_timespec(uint64_t ptr, int64_t out[2]) {
  struct thread *t = sched_get_current();
  if (t && t->seccomp_compat_dispatch) {
    int32_t narrow[2];
    if (copy_from_user(narrow, (void *)ptr, sizeof(narrow))) return -14;
    out[0]=narrow[0]; out[1]=narrow[1];
  } else if (copy_from_user(out, (void *)ptr, 16)) return -14;
  if (out[0]<0 || out[1]<0 || out[1]>=1000000000) return -22;
  if ((uint64_t)out[0] > (UINT64_MAX-999999999ULL)/1000000000ULL) return -22;
  return 0;
}

/* Shortest timed sleep, matching Linux's default 50 us timer slack: a
 * nanosleep(1) backoff loop must not turn into a stream of timer interrupts. */
#define SLEEP_MIN_NS 50000ULL
/* Longest single arm. Longer sleeps loop, so the TSC conversion of the
 * deadline cannot overflow. */
#define SLEEP_MAX_ARM_NS (86400ULL * 1000000000ULL)

/* Sleeps for duration_ns, never returning success early. Returns 0 or -EINTR,
 * and stores the unslept time in *left_ns when interrupted. */
static uint64_t sleep_for_ns(uint64_t duration_ns, uint64_t *left_ns) {
  struct thread *current = sched_get_current();
  if (!current || !duration_ns)
    return 0;
  if (duration_ns < SLEEP_MIN_NS)
    duration_ns = SLEEP_MIN_NS;

  uint64_t now = lapic_timer_get_ns();
  uint64_t deadline =
      duration_ns > UINT64_MAX - now ? UINT64_MAX : now + duration_ns;
  uint64_t rc = 0;
  while (now < deadline) {
    /* IRQs stay off from publishing the sleep until the yield: a preemption in
     * between would park the thread before its deadline or signal is seen. */
    hal_irq_state_t irq = hal_irq_save();
    sched_set_wakeup_ns(current, deadline - now > SLEEP_MAX_ARM_NS
                                     ? now + SLEEP_MAX_ARM_NS
                                     : deadline);
    __atomic_store_n(&current->state, THREAD_SLEEPING, __ATOMIC_SEQ_CST);
    if (!thread_has_pending_signal(current) && !sched_thread_killed(current))
      sched_yield();
    /* Only undo our own state: a killer may have published DEAD. */
    thread_state_t sleeping = THREAD_SLEEPING;
    __atomic_compare_exchange_n(&current->state, &sleeping, THREAD_RUNNING,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    current->wakeup_ticks = 0;
    current->wakeup_ns = 0;
    hal_irq_restore(irq);

    now = lapic_timer_get_ns();
    if (now < deadline &&
        (thread_has_pending_signal(current) || sched_thread_killed(current))) {
      rc = (uint64_t)-4; // EINTR
      break;
    }
  }
  if (left_ns)
    *left_ns = now < deadline ? deadline - now : 0;
  return rc;
}

static uint64_t sleep_relative(const int64_t req[2], uint64_t rem_ptr) {
  uint64_t left = 0;
  uint64_t rc = sleep_for_ns(
      (uint64_t)req[0] * 1000000000ULL + (uint64_t)req[1], &left);
  if (rc && rem_ptr) {
    int64_t rem[2] = {(int64_t)(left / 1000000000ULL),
                      (int64_t)(left % 1000000000ULL)};
    struct thread *t = sched_get_current();
    if (t && t->seccomp_compat_dispatch) {
      int32_t narrow[2] = {(int32_t)rem[0], (int32_t)rem[1]};
      if (copy_to_user((void *)rem_ptr, narrow, sizeof(narrow)))
        return (uint64_t)-14;
    } else if (copy_to_user((void *)rem_ptr, rem, sizeof(rem))) {
      return (uint64_t)-14;
    }
  }
  return rc;
}

// nanosleep(req, rem) - sleep for specified time
// req and rem are pointers to struct timespec { tv_sec, tv_nsec }
uint64_t sys_nanosleep(uint64_t req_ptr, uint64_t rem_ptr, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  int64_t req[2];
  int error=sleep_copy_timespec(req_ptr, req);
  if (error) return (uint64_t)error;
  return sleep_relative(req, rem_ptr);
}

// clock_nanosleep(clockid, flags, req, rem) - syscall 230
uint64_t sys_clock_nanosleep(uint64_t clk_id, uint64_t flags,
                                    uint64_t req_ptr, uint64_t rem_ptr,
                                    uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;

  int64_t req[2];
  int error=sleep_copy_timespec(req_ptr, req);
  if (error) return (uint64_t)error;
  if (flags & ~1ULL) return (uint64_t)-22;
  uint64_t now_ns = clock_now_ns(clk_id);
  if (now_ns == UINT64_MAX || clk_id == 3) return (uint64_t)-22;
  if (!(flags & 1ULL)) return sleep_relative(req, rem_ptr);
  uint64_t sec = req[0], nsec = req[1];

  uint64_t target_ns = sec * 1000000000ULL + nsec;
  if (target_ns <= now_ns)
    return 0;

  return sleep_for_ns(target_ns - now_ns, NULL);
}

static int sys_tz[2] = {0, 0};
static bool sys_tz_warped = false;

// gettimeofday(tv, tz) - syscall 97
uint64_t sys_gettimeofday(uint64_t tv_ptr, uint64_t tz_ptr, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (tz_ptr) {
    if (!is_user_range((const void *)tz_ptr, sizeof(sys_tz)))
      return (uint64_t)-14; // EFAULT
    if (copy_to_user((void *)tz_ptr, sys_tz, sizeof(sys_tz)))
      return (uint64_t)-14;
  }

  if (!tv_ptr)
    return 0; // Linux allows NULL tv
  if (!is_user_range((const void *)tv_ptr, 16))
    return (uint64_t)-14; // EFAULT

  uint64_t ns = lapic_timer_get_ns();
  uint64_t sec = ns / 1000000000ULL;
  uint64_t usec = (ns % 1000000000ULL) / 1000ULL;

  uint64_t tv[2];
  tv[0] = rtc_get_boot_timestamp() + sec; // tv_sec
  tv[1] = usec;                           // tv_usec

  return copy_to_user((void *)tv_ptr, tv, sizeof(tv)) ? (uint64_t)-14 : 0;
}

// settimeofday(tv, tz) - syscall 164
// NULL/NULL is a harmless no-op probe (returns 0, like Linux).  Setting tv
// rebases CLOCK_REALTIME, updates the vDSO, and writes back to the CMOS RTC.
// The first timezone-only call (e.g. systemd / hwclock --systz for a local-time
// RTC) warps CLOCK_REALTIME by tz_minuteswest * 60 seconds.
uint64_t sys_settimeofday(uint64_t tv_ptr, uint64_t tz_ptr, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (!tv_ptr && !tz_ptr)
    return 0;
  // struct timeval is 16 bytes; struct timezone is 8 bytes.
  if (tv_ptr && !vmm_is_user_addr_range_valid(tv_ptr, 16))
    return (uint64_t)-14; // EFAULT
  if (tz_ptr && !vmm_is_user_addr_range_valid(tz_ptr, 8))
    return (uint64_t)-14; // EFAULT
  if (!capability_has(sched_get_current(), 25 /* CAP_SYS_TIME */))
    return (uint64_t)-1; // EPERM

  if (tz_ptr) {
    int tz[2];
    if (copy_from_user(tz, (const void *)tz_ptr, sizeof(tz)))
      return (uint64_t)-14;
    sys_tz[0] = tz[0];
    sys_tz[1] = tz[1];
    if (!tv_ptr && !sys_tz_warped) {
      sys_tz_warped = true;
      if (tz[0] != 0) {
        int rc = rtc_warp_timezone(tz[0]);
        if (rc != 0)
          return (uint64_t)(int64_t)rc;
      }
    }
  }

  if (!tv_ptr)
    return 0;

  sys_tz_warped = true;
  int64_t tv[2];
  if (copy_from_user(tv, (const void *)tv_ptr, sizeof(tv)))
    return (uint64_t)-14;
  if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000LL)
    return (uint64_t)-22;
  return (uint64_t)(int64_t)rtc_set_realtime((uint64_t)tv[0]);
}
