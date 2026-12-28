#include "sys_process_internal.h"

static uint64_t sys_sched_getaffinity(uint64_t pid, uint64_t len,
                                      uint64_t user_mask_ptr, uint64_t a3,
                                      uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!user_mask_ptr)
    return (uint64_t)-14; // EFAULT

  struct thread *current = sched_get_current();
  struct thread *target =
      pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target)
    return (uint64_t)-3; // ESRCH

  uint32_t cpu_count = cpu_get_count();
  uint64_t mask = target->cpu_affinity;
  if (mask == 0) {
    mask = (1ULL << cpu_count) - 1;
    if (cpu_count >= 64)
      mask = ~0ULL;
  }

  if (len < sizeof(uint64_t)) {
    return (uint64_t)-22; // EINVAL
  }

  size_t copy_bytes = len;
  if (copy_bytes > 128)
    copy_bytes = 128; // Standard Linux cpuset max 1024 bits

  if (!vmm_is_user_addr_range_writable(user_mask_ptr, copy_bytes))
    return (uint64_t)-14; // EFAULT

  /* SMAP-safe: stage in a kernel buffer and copy out. */
  uint8_t kbuf[128];
  memset(kbuf, 0, copy_bytes);
  memcpy(kbuf, &mask, sizeof(mask));
  if (copy_to_user((void *)user_mask_ptr, kbuf, copy_bytes) != 0)
    return (uint64_t)-14; // EFAULT
  return copy_bytes;
}

#define SCHED_OTHER 0
#define SCHED_FIFO  1
#define SCHED_RR    2
#define SCHED_BATCH 3
#define SCHED_IDLE  5
#define SCHED_FLAG_RESET_ON_FORK 1ULL
#define SCHED_FLAG_KEEP_POLICY 8ULL
#define SCHED_FLAG_KEEP_PARAMS 16ULL
#define SCHED_FLAG_UTIL_CLAMP 96ULL

/* A FIFO/RR thread's nice value comes from its priority. It is not one the
 * thread may keep, or go back to, once it leaves that policy. */
static int process_base_nice(const struct thread *t) {
  return t->sched_policy == SCHED_FIFO || t->sched_policy == SCHED_RR
             ? 0 : t->nice_value;
}

/* FIFO/RR retain the existing EEVDF compatibility mapping, not RT guarantees. */
static uint64_t process_set_scheduler(struct thread *current,
                                       struct thread *target, uint32_t policy,
                                       int nice, uint32_t priority, bool reset) {
  if (!target)
    return (uint64_t)-3;
  if (policy != SCHED_OTHER && policy != SCHED_BATCH && policy != SCHED_IDLE &&
      policy != SCHED_FIFO && policy != SCHED_RR)
    return policy == 6 ? (uint64_t)-95 : (uint64_t)-22;
  bool rt = policy == SCHED_FIFO || policy == SCHED_RR;
  if ((rt && (priority < 1 || priority > 99)) || (!rt && priority))
    return (uint64_t)-22;
  if (nice < -20) nice = -20;
  if (nice > 19) nice = 19;
  if (!current || (!capability_has(current, CAP_SYS_NICE) &&
      ((current->euid != target->uid && current->euid != target->euid) ||
       (rt ? priority > RTPRIO_LIMIT : nice < process_base_nice(target)) ||
       (target->sched_reset_on_fork && !reset))))
    return (uint64_t)-1;
  if (rt) {
    nice = -20 + (99 - priority) / 10;
    if (nice > -10) nice = -10;
  } else if (policy == SCHED_IDLE) {
    nice = 19;
  }
  return sched_set_attributes(target, process_nice_to_sched_priority(nice), (int8_t)nice,
                               (uint8_t)policy, (uint8_t)priority, reset)
             ? 0 : (uint64_t)-3;
}

static uint64_t sys_sched_setparam(uint64_t pid, uint64_t param_ptr,
                                   uint64_t a2, uint64_t a3, uint64_t a4,
                                   uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if ((int32_t)pid < 0 || !param_ptr) return (uint64_t)-22;
  int priority;
  if (copy_from_user(&priority, (void *)param_ptr, sizeof(priority)))
    return (uint64_t)-14;
  struct thread *current = sched_get_current();
  struct thread *target = pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target) return (uint64_t)-3;
  return process_set_scheduler(current, target, target->sched_policy,
                                target->nice_value, (uint32_t)priority,
                                target->sched_reset_on_fork);
}

static uint64_t sys_sched_getparam(uint64_t pid, uint64_t param_ptr,
                                   uint64_t a2, uint64_t a3, uint64_t a4,
                                   uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if ((int32_t)pid < 0 || !param_ptr) return (uint64_t)-22;
  struct thread *target = pid == 0 ? sched_get_current() :
      sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target) return (uint64_t)-3;
  int priority = target->sched_rt_priority;
  return copy_to_user((void *)param_ptr, &priority, sizeof(priority))
             ? (uint64_t)-14 : 0;
}

/* Linux version 0 is 48 bytes; version 1 adds utilization bounds. */
struct linux_sched_attr {
  uint32_t size, policy;
  uint64_t flags;
  int32_t nice;
  uint32_t priority;
  uint64_t runtime, deadline, period;
  uint32_t util_min, util_max;
};
_Static_assert(sizeof(struct linux_sched_attr) == 56, "sched_attr ABI");

static uint64_t sys_sched_setattr(uint64_t pid, uint64_t attr_ptr,
                                  uint64_t flags, uint64_t a3,
                                  uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if ((int32_t)pid < 0 || !attr_ptr || (uint32_t)flags)
    return (uint64_t)-22;
  uint32_t size;
  if (copy_from_user(&size, (void *)attr_ptr, sizeof(size)))
    return (uint64_t)-14;
  if (!size) size = 48;
  if (size < 48 || size > 4096) goto bad_size;
  struct linux_sched_attr attr = {0};
  size_t bytes = size < sizeof(attr) ? size : sizeof(attr);
  if (copy_from_user(&attr, (void *)attr_ptr, bytes)) return (uint64_t)-14;
  /* Future extensions may be accepted only if all unknown bytes are zero. */
  for (size_t off = sizeof(attr); off < size;) {
    uint8_t tail[64];
    size_t n = size - off;
    if (n > sizeof(tail)) n = sizeof(tail);
    if (copy_from_user(tail, (void *)(attr_ptr + off), n)) return (uint64_t)-14;
    for (size_t i = 0; i < n; i++) if (tail[i]) goto bad_size;
    off += n;
  }
  if ((int32_t)attr.policy < 0 || (attr.flags & ~127ULL))
    return (uint64_t)-22;
  if ((attr.flags & SCHED_FLAG_UTIL_CLAMP) && size < sizeof(attr))
    return (uint64_t)-22;
  /* No utilization governor or deadline admission control exists yet. */
  if (attr.flags & (2ULL | 4ULL | SCHED_FLAG_UTIL_CLAMP)) return (uint64_t)-95;
  struct thread *current = sched_get_current();
  struct thread *target = pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target) return (uint64_t)-3;
  if (attr.flags & SCHED_FLAG_KEEP_POLICY) attr.policy = target->sched_policy;
  if (attr.flags & SCHED_FLAG_KEEP_PARAMS) {
    attr.nice = process_base_nice(target);
    attr.priority = target->sched_rt_priority;
  }
  return process_set_scheduler(current, target, attr.policy, attr.nice,
                                attr.priority,
                                (attr.flags & SCHED_FLAG_RESET_ON_FORK) != 0);
 bad_size:
  size = sizeof(struct linux_sched_attr);
  if (copy_to_user((void *)attr_ptr, &size, sizeof(size))) return (uint64_t)-14;
  return (uint64_t)-7;
}

static uint64_t sys_sched_getattr(uint64_t pid, uint64_t attr_ptr,
                                  uint64_t size_arg, uint64_t flags,
                                  uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  uint32_t size = (uint32_t)size_arg;
  if ((int32_t)pid < 0 || !attr_ptr || (uint32_t)flags || size < 48 || size > 4096)
    return (uint64_t)-22;
  struct thread *target = pid == 0 ? sched_get_current() :
      sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target) return (uint64_t)-3;
  struct linux_sched_attr attr = {0};
  attr.size = size < sizeof(attr) ? size : sizeof(attr);
  attr.policy = target->sched_policy;
  attr.nice = target->nice_value;
  attr.priority = target->sched_rt_priority;
  attr.flags = target->sched_reset_on_fork ? SCHED_FLAG_RESET_ON_FORK : 0;
  return copy_to_user((void *)attr_ptr, &attr, attr.size) ? (uint64_t)-14 : 0;
}

static uint64_t sys_sched_get_priority_max(uint64_t policy, uint64_t a1,
                                           uint64_t a2, uint64_t a3,
                                           uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  uint64_t clean_policy = policy & ~0x40000000ULL;
  if (clean_policy == SCHED_FIFO || clean_policy == SCHED_RR)
    return 99;
  if (clean_policy == SCHED_OTHER || clean_policy == SCHED_BATCH || clean_policy == SCHED_IDLE)
    return 0;
  return (uint64_t)-22; // EINVAL
}

static uint64_t sys_sched_get_priority_min(uint64_t policy, uint64_t a1,
                                           uint64_t a2, uint64_t a3,
                                           uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  uint64_t clean_policy = policy & ~0x40000000ULL;
  if (clean_policy == SCHED_FIFO || clean_policy == SCHED_RR)
    return 1;
  if (clean_policy == SCHED_OTHER || clean_policy == SCHED_BATCH || clean_policy == SCHED_IDLE)
    return 0;
  return (uint64_t)-22; // EINVAL
}

// sys_sched_rr_get_interval (syscall 148)
// Writes the SCHED_RR timeslice quantum for the given pid.  This kernel runs
// an EEVDF scheduler with no fixed per-policy quantum; the reported 100 ms
// matches the tick accounting the scheduler itself uses (1 LAPIC tick ~= 1 ms,
// idle quantum initialised to 100 ticks in sched.c).
static uint64_t sys_sched_rr_get_interval(uint64_t pid, uint64_t tp_ptr,
                                          uint64_t a2, uint64_t a3,
                                          uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *current = sched_get_current();
  struct thread *target =
      pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target)
    return (uint64_t)-3; // ESRCH
  (void)current;

  if (!tp_ptr || !vmm_is_user_addr_range_writable(tp_ptr, 16))
    return (uint64_t)-14; // EFAULT

  // struct timespec { tv_sec, tv_nsec }: 100 ms quantum.
  const uint64_t interval[2] = {0, 100000000ULL};
  return copy_to_user((void *)tp_ptr, interval, sizeof(interval))
             ? (uint64_t)-14
             : 0;
}

// sys_times (syscall 100)
// Fills struct tms { utime, stime, cutime, cstime } in clock ticks
// (USER_HZ = 100) and returns elapsed ticks since boot. Child times are not
// accumulated yet (RUSAGE_CHILDREN is zeroed in getrusage too).
static uint64_t sys_times(uint64_t buf_ptr, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  if (buf_ptr) {
    if (!vmm_is_user_addr_range_writable(buf_ptr, 4 * sizeof(long)))
      return (uint64_t)-14; // EFAULT
    uint64_t user_ns, system_ns, child_user_ns, child_system_ns;
    if (!sched_cputime_ns(t->tgid ? t->tgid : t->tid, true, &user_ns,
                          &system_ns))
      return (uint64_t)-22;
    sched_cputime_children_ns(&child_user_ns, &child_system_ns);
    /* Clock ticks at 100 Hz. */
    long tms[4] = {
        (long)(user_ns / 10000000ULL),
        (long)(system_ns / 10000000ULL),
        (long)(child_user_ns / 10000000ULL),
        (long)(child_system_ns / 10000000ULL),
    };
    if (copy_to_user((void *)buf_ptr, tms, sizeof(tms)))
      return (uint64_t)-14;
  }

  return lapic_timer_get_ticks() / 10; // boot-relative ticks at 100 Hz
}

// sys_sched_getscheduler (syscall 145)
// Returns the scheduling policy of the given process.
static uint64_t sys_sched_getscheduler(uint64_t pid, uint64_t a1, uint64_t a2,
                                       uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if ((int32_t)pid < 0) return (uint64_t)-22;

  struct thread *current = sched_get_current();
  struct thread *target =
      pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target)
    return (uint64_t)-3; // ESRCH

  return target->sched_policy | (target->sched_reset_on_fork ? 0x40000000U : 0);

}

// sys_sched_setscheduler (syscall 144)
// Sets the scheduling policy and parameters for a process.
// Shares the attribute syscall's validation, policy state and EEVDF mapping.
static uint64_t sys_sched_setscheduler(uint64_t pid, uint64_t policy,
                                       uint64_t param_ptr, uint64_t a3,
                                       uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if ((int32_t)pid < 0 || !param_ptr) return (uint64_t)-22;
  int priority;
  if (copy_from_user(&priority, (void *)param_ptr, sizeof(priority)))
    return (uint64_t)-14;
  struct thread *current = sched_get_current();
  struct thread *target = pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target) return (uint64_t)-3;
  return process_set_scheduler(current, target, (uint32_t)policy & ~0x40000000U,
                                process_base_nice(target), (uint32_t)priority,
                                ((uint32_t)policy & 0x40000000U) != 0);
}

// sys_setpriority (syscall 141)
// Sets the nice value for one process and maps it onto 32 kernel priorities.
#define PRIO_PROCESS 0
#define PRIO_PGRP 1
#define PRIO_USER 2

static uint64_t sys_setpriority(uint64_t which, uint64_t who, uint64_t prio,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (which != PRIO_PROCESS) return (uint64_t)-22;
  int nice = (int)(int64_t)prio;
  if (nice < -20) nice = -20;
  if (nice > 19) nice = 19;
  struct thread *current = sched_get_current();
  struct thread *target = who == 0 ? current :
      sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)who));
  if (!target) return (uint64_t)-3;
  if (!capability_has(current, CAP_SYS_NICE) && current->uid != target->uid &&
      current->euid != target->uid) return (uint64_t)-1;
  if (nice < process_base_nice(target) && !capability_has(current, CAP_SYS_NICE))
    return (uint64_t)-13;
  /* As on Linux, nice has no effect while a real-time policy is set. */
  if (target->sched_policy == SCHED_FIFO || target->sched_policy == SCHED_RR)
    return 0;
  if (!sched_set_priority(target, process_nice_to_sched_priority(nice), (int8_t)nice))
    return (uint64_t)-3;
  return 0;
}

/* Map Linux nice values onto the scheduler's internal priority range. */
uint8_t process_nice_to_sched_priority(int nice) {
  return (uint8_t)(((nice + 20) * (SCHED_PRIORITY_LEVELS - 1) + 19) / 39);
}

static uint64_t sys_getpriority(uint64_t which, uint64_t who, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if (which != PRIO_PROCESS) return (uint64_t)-22;
  struct thread *current = sched_get_current();
  struct thread *target = who == 0 ? current :
      sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)who));
  if (!target) return (uint64_t)-3;
  return (uint64_t)(20 - target->nice_value);
}

// ioprio_set (251) / ioprio_get (252).
// There is no block-I/O scheduler here, so priorities are validated for
// Linux-correct errors and otherwise accepted as no-ops; get reports the
// default best-effort/4. baloo_file sets IDLE on its indexer at startup and
// treats anything but success as fatal, so ENOSYS here breaks file indexing.
#define IOPRIO_WHO_PROCESS 1
#define IOPRIO_WHO_PGRP 2
#define IOPRIO_WHO_USER 3
#define IOPRIO_CLASS_RT 1
#define IOPRIO_CLASS_BE 2
#define IOPRIO_CLASS_IDLE 3
#define IOPRIO_DEFAULT_PRIO ((IOPRIO_CLASS_BE << 13) | 4)

static uint64_t sys_ioprio_set(uint64_t which, uint64_t who, uint64_t ioprio,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (which < IOPRIO_WHO_PROCESS || which > IOPRIO_WHO_USER)
    return (uint64_t)-22;
  uint64_t cls = ioprio >> 13;
  uint64_t data = ioprio & 0x1FFF;
  if (cls > IOPRIO_CLASS_IDLE)
    return (uint64_t)-22;
  if ((cls == IOPRIO_CLASS_RT || cls == IOPRIO_CLASS_BE) && data > 7)
    return (uint64_t)-22;
  struct thread *current = sched_get_current();
  if (which == IOPRIO_WHO_PROCESS && who != 0) {
    struct thread *target = sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)who));
    if (!target) return (uint64_t)-3;
    if (current && !capability_has(current, CAP_SYS_NICE) && current->uid != target->uid &&
        current->euid != target->uid) return (uint64_t)-1;
  }
  if (cls == IOPRIO_CLASS_RT && current && !capability_has(current, CAP_SYS_NICE))
    return (uint64_t)-1; // RT I/O class needs privilege, as on Linux
  return 0;
}

static uint64_t sys_ioprio_get(uint64_t which, uint64_t who, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if (which < IOPRIO_WHO_PROCESS || which > IOPRIO_WHO_USER)
    return (uint64_t)-22;
  if (which == IOPRIO_WHO_PROCESS && who != 0 &&
      !sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)who)))
    return (uint64_t)-3;
  return (uint64_t)IOPRIO_DEFAULT_PRIO;
}

// sys_reboot — syscall 169, mirrors Linux reboot(2)
// ---------------------------------------------------------------------------

// Linux reboot(2) magic values
#define LINUX_REBOOT_MAGIC1       0xfee1dead
#define LINUX_REBOOT_MAGIC2       0x28121969
#define LINUX_REBOOT_MAGIC2A      0x05121996
#define LINUX_REBOOT_MAGIC2B      0x16041998
#define LINUX_REBOOT_MAGIC2C      0x20112000

// reboot commands
#define LINUX_REBOOT_CMD_RESTART       0x01234567
#define LINUX_REBOOT_CMD_HALT          0xcdef0123
#define LINUX_REBOOT_CMD_POWER_OFF     0x4321fedc
#define LINUX_REBOOT_CMD_RESTART2      0xa1b2c3d4
#define LINUX_REBOOT_CMD_CAD_ON        0x89abcdef
#define LINUX_REBOOT_CMD_CAD_OFF       0x00000000
#define LINUX_REBOOT_CMD_KEXEC         0x45584543

static void reboot_prepare(void) {
  /* Deferred unmaps can still dirty shared file pages. Drain them before
   * syncing pages, then commit any journal transactions that writeback made. */
  vmm_defer_sync();
  sys_sync_all_open_files();
  ext3_journal_commit_all();
  ahci_shutdown();
#ifdef LINUXKPI_LINUX_IMPORTED
  linuxkpi_pci_shutdown();
#endif
  xhci_shutdown();
  e1000_shutdown();
  nvme_shutdown();
}

static uint64_t sys_reboot(uint64_t magic1, uint64_t magic2, uint64_t cmd,
                           uint64_t arg, uint64_t a4, uint64_t a5) {
  (void)arg;
  (void)a4;
  (void)a5;

  if (!capability_has(sched_get_current(), 22)) return (uint64_t)-1;

  // Both magic values must match; they are ints on Linux, so a caller may leave
  // anything in the upper halves.
  magic1 = (uint32_t)magic1;
  magic2 = (uint32_t)magic2;
  if (magic1 != LINUX_REBOOT_MAGIC1)
    return (uint64_t)-22; // EINVAL
  if (magic2 != LINUX_REBOOT_MAGIC2  && magic2 != LINUX_REBOOT_MAGIC2A &&
      magic2 != LINUX_REBOOT_MAGIC2B && magic2 != LINUX_REBOOT_MAGIC2C)
    return (uint64_t)-22; // EINVAL

  switch ((uint32_t)cmd) {
  case LINUX_REBOOT_CMD_RESTART:
  case LINUX_REBOOT_CMD_RESTART2:
    kprintf("%s", ("[REBOOT] System reboot requested via syscall.\n"));
    reboot_prepare();
    acpi_reboot();
    /* noreturn */
    break;

  case LINUX_REBOOT_CMD_POWER_OFF:
    kprintf("%s", ("[REBOOT] System power-off requested via syscall.\n"));
    reboot_prepare();
    acpi_poweroff();
    /* noreturn */
    break;

  case LINUX_REBOOT_CMD_HALT:
    kprintf("%s", ("[REBOOT] System halt requested via syscall.\n"));
    reboot_prepare();
    hal_irq_disable();
    for (;;) hal_cpu_halt();
    break;

  case LINUX_REBOOT_CMD_CAD_ON:
  case LINUX_REBOOT_CMD_CAD_OFF:
    // Ctrl-Alt-Delete enable/disable -- no-op for now
    return 0;

  default:
    return (uint64_t)-22; // EINVAL
  }

  /* Should never reach here */
  return 0;
}

// ---------------------------------------------------------------------------
// init_module / delete_module: no-ops with honest errors.
// This kernel has no loadable-module support, so after validating arguments
// these fail without side effects:
//   init_module   -> EPERM  (loading is not implemented)
//   delete_module -> ENOENT (no modules are ever loaded)
// ---------------------------------------------------------------------------

static uint64_t sys_init_module(uint64_t image_ptr, uint64_t len,
                                uint64_t param_ptr, uint64_t a3, uint64_t a4,
                                uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!image_ptr)
    return (uint64_t)-14; // EFAULT
  if (!vmm_is_user_addr_range_valid(image_ptr, len ? 1 : 0))
    return (uint64_t)-14; // EFAULT
  if (param_ptr && !vmm_is_user_addr_range_valid(param_ptr, 1))
    return (uint64_t)-14; // EFAULT
  return (uint64_t)-1; // EPERM: module loading is not supported
}

static uint64_t sys_delete_module(uint64_t name_ptr, uint64_t flags,
                                  uint64_t a2, uint64_t a3, uint64_t a4,
                                  uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!name_ptr || !vmm_is_user_addr_range_valid(name_ptr, 1))
    return (uint64_t)-14; // EFAULT
  // Linux delete_module flags: O_NONBLOCK | O_TRUNC.
  if (flags & ~(uint64_t)(0x800 | 0x200))
    return (uint64_t)-22; // EINVAL
  return (uint64_t)-2; // ENOENT: no modules are loaded, no name can match
}

// swapon / swapoff: see kernel/src/mm/zram. Both name a /dev block device.
static int64_t swap_path_from_user(uint64_t path_ptr, char *kpath, size_t size) {
  struct thread *cur = sched_get_current();
  if (!cur || !capability_has_init_ns(cur, CAP_SYS_ADMIN))
    return -1; /* EPERM */
  if (!path_ptr || !vmm_is_user_addr_range_valid(path_ptr, 1))
    return -14; /* EFAULT */
  long n = strncpy_from_user(kpath, (const char *)path_ptr, size);
  if (n < 0)
    return -14; /* EFAULT */
  return (size_t)n >= size ? -36 : 0; /* ENAMETOOLONG */
}

static uint64_t sys_swapon(uint64_t path_ptr, uint64_t flags, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  char kpath[256];
  int64_t ret = swap_path_from_user(path_ptr, kpath, sizeof(kpath));
  return (uint64_t)(ret ? ret : zram_swapon(kpath, flags));
}

static uint64_t sys_swapoff(uint64_t path_ptr, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  char kpath[256];
  int64_t ret = swap_path_from_user(path_ptr, kpath, sizeof(kpath));
  return (uint64_t)(ret ? ret : zram_swapoff(kpath));
}

// ---------------------------------------------------------------------------
// Capability operations use per-thread credentials and enforce irreversible drops.
static uint64_t sys_capget(uint64_t h, uint64_t d, uint64_t a, uint64_t b, uint64_t c, uint64_t e) {
  (void)a; (void)b; (void)c; (void)e; return capability_get(h, d);
}
static uint64_t sys_capset(uint64_t h, uint64_t d, uint64_t a, uint64_t b, uint64_t c, uint64_t e) {
  (void)a; (void)b; (void)c; (void)e; return capability_set(h, d);
}

// sys_seccomp (317)
//
// Verified classic-BPF filter installation and feature discovery.
// ---------------------------------------------------------------------------

#define SECCOMP_SET_MODE_STRICT    0
#define SECCOMP_SET_MODE_FILTER    1
#define SECCOMP_GET_ACTION_AVAIL   2

static uint64_t sys_seccomp(uint64_t op, uint64_t flags, uint64_t uargs,
                             uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a4; (void)a5; (void)a6;
  return (uint64_t)seccomp_control((uint32_t)op, (uint32_t)flags, uargs);
}

/* Explicit unsupported Landlock ABI, including version queries. Never
 * advertise an ABI version or return success without enforcing the rules. */
static uint64_t sys_landlock_unsupported(uint64_t a0, uint64_t a1, uint64_t a2,
                                        uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (uint64_t)-38; /* ENOSYS */
}

// Namespace preparation is transactional: commit only after all allocations succeed.
static uint64_t sys_unshare(uint64_t flags, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
  uint64_t known = CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS |
                   CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID |
                   CLONE_NEWNET | CLONE_NEWTIME | CLONE_SYSVSEM |
                   CLONE_FILES | CLONE_FS;
  if (flags & ~known) return (uint64_t)-22;
  if (flags & (CLONE_FS | CLONE_SYSVSEM)) return (uint64_t)-95;
  /* CLONE_NEWCGROUP is accepted without creating an object: cgroupfs is not
   * virtualised here, so the view is the same as the host's. bwrap requests it
   * with its pid-namespace clone and cannot continue if it is refused. */
  if (flags & CLONE_NEWTIME)
    return (uint64_t)-1;
  if (!flags) return 0;
  struct thread *current = sched_get_current();
  /* A new user namespace grants its creator the capabilities needed for the
   * other namespaces, so the check applies only without CLONE_NEWUSER. */
  bool new_user = (flags & CLONE_NEWUSER) != 0;
  uint64_t owned = flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
                            CLONE_NEWNET | CLONE_NEWPID);
  if (owned && !new_user && !capability_ns_has(current, CAP_SYS_ADMIN))
    return (uint64_t)-1;
  struct user_namespace *user __attribute__((cleanup(user_namespace_cleanup))) = NULL;
  struct uts_namespace *uts __attribute__((cleanup(uts_namespace_cleanup))) = NULL;
  struct ipc_namespace *ipc __attribute__((cleanup(ipc_namespace_cleanup))) = NULL;
  struct mount_namespace *mount __attribute__((cleanup(process_mount_cleanup))) = NULL;
  struct pid_namespace *pid __attribute__((cleanup(pid_namespace_cleanup))) = NULL;
  struct net_namespace *net __attribute__((cleanup(net_namespace_cleanup))) = NULL;
  if (new_user) {
    user = user_namespace_create(current->user_ns);
    if (!user) return (uint64_t)-28; /* ENOSPC: nesting limit */
  }
  if (flags & CLONE_NEWNET) { net = net_namespace_create(); if (!net) return (uint64_t)-12; }
  if (flags & CLONE_NEWUTS) { uts = uts_namespace_copy(current); if (!uts) return (uint64_t)-12; }
  if (flags & CLONE_NEWIPC) { ipc = ipc_namespace_create(); if (!ipc) return (uint64_t)-12; }
  if (flags & CLONE_NEWNS) { mount = vfs_namespace_prepare(current); if (!mount) return (uint64_t)-12; }
  if (flags & CLONE_NEWPID) { pid = pid_namespace_create(current); if (!pid) return (uint64_t)-12; }
  if ((flags & CLONE_FILES) && !sched_unshare_files(current)) return (uint64_t)-12;
  if (user) {
    user_namespace_install(current, user);
    user = NULL;
    capability_enter_user_ns(current);
  }
  if (net) { net_namespace_install(current, net); net = NULL; }
  if (uts) { uts_namespace_install(current, uts); uts = NULL; }
  if (ipc) { ipc_namespace_install(current, ipc); ipc = NULL; }
  if (mount) { vfs_namespace_install(current, mount); mount = NULL; }
  if (pid) { pid_namespace_unshare(current, pid); pid = NULL; }
  if (flags & CLONE_NEWNET) user_namespace_mark_owned(current, NS_OWN_NET);
  if (flags & CLONE_NEWUTS) user_namespace_mark_owned(current, NS_OWN_UTS);
  if (flags & CLONE_NEWIPC) user_namespace_mark_owned(current, NS_OWN_IPC);
  if (flags & CLONE_NEWNS) user_namespace_mark_owned(current, NS_OWN_MNT);
  return 0;
}

/* vhangup(2) — simulate hangup on controlling terminal (used by login). */
static uint64_t sys_vhangup(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *current = sched_get_current();
  if (!current)
    return 0;
  if (current->euid != 0)
    return (uint64_t)-1; /* EPERM */
  return 0;
}

void syscall_register_process(void) {

  syscall_register_process_exit();
  syscall_register_process_wait();
  syscall_register_process_clone();
  syscall_register_process_exec();
  syscall_register_pidfd();

  syscall_register(SYS_GETTID, sys_gettid);
  syscall_register(SYS_GETPID, sys_getpid);
  syscall_register(SYS_UNAME, sys_uname);
  syscall_register(SYS_SETHOSTNAME, sys_sethostname);
  syscall_register(SYS_SETDOMAINNAME, sys_setdomainname);
  syscall_register(SYS_SYSINFO, sys_sysinfo);
  syscall_register(SYS_UPTIME, sys_uptime);
  syscall_register(SYS_GETCWD, sys_getcwd);
  syscall_register(SYS_CHDIR, sys_chdir);
  syscall_register(SYS_PRCTL, sys_prctl);
  syscall_register(SYS_SETITIMER, sys_setitimer);
  syscall_register(SYS_ALARM, sys_alarm);
  syscall_register_raw(SYS_UMASK, sys_umask);
  syscall_register_raw(SYS_RSEQ, sys_rseq);
  syscall_register_raw(SYS_GETUID, sys_getuid);
  syscall_register_raw(SYS_GETGID, sys_getgid);
  syscall_register_raw(SYS_GETEUID, sys_geteuid);
  syscall_register_raw(SYS_GETEGID, sys_getegid);
  syscall_register_raw(SYS_GETRESUID, sys_getresuid);
  syscall_register_raw(SYS_GETRESGID, sys_getresgid);
  syscall_register_raw(SYS_SETRESUID, sys_setresuid);
  syscall_register_raw(SYS_SETRESGID, sys_setresgid);
  syscall_register_raw(SYS_GETPPID, sys_getppid);
  syscall_register_raw(SYS_SETPGID, sys_setpgid);
  syscall_register_raw(SYS_GETPGRP, sys_getpgrp);
  syscall_register(SYS_GETPGID, sys_getpgid);
  syscall_register(SYS_GETSID, sys_getsid);
  syscall_register_raw(SYS_SETSID, sys_setsid);
  syscall_register_raw(SYS_SETUID, sys_setuid);
  syscall_register_raw(SYS_SETGID, sys_setgid);
  syscall_register_raw(SYS_SETREUID, sys_setreuid);
  syscall_register_raw(SYS_SETREGID, sys_setregid);
  syscall_register_raw(SYS_GETGROUPS, sys_getgroups);
  syscall_register_raw(SYS_SETGROUPS, sys_setgroups);
  syscall_register_raw(SYS_SETFSUID, sys_setfsuid);
  syscall_register_raw(SYS_SETFSGID, sys_setfsgid);
  syscall_register(SYS_GETRLIMIT, sys_getrlimit);
  syscall_register(SYS_SETRLIMIT, sys_setrlimit);
  syscall_register(SYS_GETRUSAGE, sys_getrusage);
  syscall_register_raw(SYS_PRLIMIT64, sys_prlimit64);
  syscall_register(SYS_MEMBARRIER, sys_membarrier);
  syscall_register(SYS_SCHED_YIELD, sys_sched_yield);
  syscall_register(SYS_SCHED_GETAFFINITY, sys_sched_getaffinity);
  syscall_register(SYS_SCHED_SETAFFINITY, sys_sched_setaffinity);
  syscall_register(SYS_SCHED_GETPARAM, sys_sched_getparam);
  syscall_register(SYS_SCHED_SETPARAM, sys_sched_setparam);
  syscall_register(SYS_SCHED_SETATTR, sys_sched_setattr);
  syscall_register(SYS_SCHED_GETATTR, sys_sched_getattr);
  syscall_register(SYS_SCHED_GET_PRIORITY_MAX, sys_sched_get_priority_max);
  syscall_register(SYS_SCHED_GET_PRIORITY_MIN, sys_sched_get_priority_min);
  syscall_register(SYS_SCHED_RR_GET_INTERVAL, sys_sched_rr_get_interval);
  syscall_register(SYS_TIMES, sys_times);
  syscall_register(SYS_SCHED_GETSCHEDULER, sys_sched_getscheduler);
  syscall_register(SYS_SCHED_SETSCHEDULER, sys_sched_setscheduler);
  syscall_register(SYS_SETPRIORITY, sys_setpriority);
  syscall_register(SYS_GETPRIORITY, sys_getpriority);
  syscall_register(SYS_IOPRIO_SET, sys_ioprio_set);
  syscall_register(SYS_IOPRIO_GET, sys_ioprio_get);
  syscall_register(SYS_REBOOT, sys_reboot);
  syscall_register(SYS_INIT_MODULE, sys_init_module);
  syscall_register(SYS_DELETE_MODULE, sys_delete_module);
  syscall_register(SYS_SWAPON, sys_swapon);
  syscall_register(SYS_SWAPOFF, sys_swapoff);
  syscall_register(SYS_GETCPU, sys_getcpu);
  syscall_register(SYS_CAPGET, sys_capget);
  syscall_register(SYS_CAPSET, sys_capset);
  syscall_register(SYS_SECCOMP, sys_seccomp);
  syscall_register(SYS_LANDLOCK_CREATE_RULESET, sys_landlock_unsupported);
  syscall_register(SYS_LANDLOCK_ADD_RULE, sys_landlock_unsupported);
  syscall_register(SYS_LANDLOCK_RESTRICT_SELF, sys_landlock_unsupported);
  syscall_register(SYS_UNSHARE, sys_unshare);
  syscall_register(153, sys_vhangup); /* vhangup */
}
