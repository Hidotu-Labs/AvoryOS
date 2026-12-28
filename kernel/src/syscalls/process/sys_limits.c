#include "sys_process_internal.h"

// sys_setregid (syscall 114)
uint64_t sys_setregid(struct syscall_regs *regs) {
  uint32_t rgid = (uint32_t)regs->rdi;
  uint32_t egid = (uint32_t)regs->rsi;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  if (!capability_has(t, CAP_SETGID)) {
    if (rgid != UINT32_MAX && rgid != t->gid && rgid != t->egid)
      return (uint64_t)-1;
    if (egid != UINT32_MAX && egid != t->gid && egid != t->egid && egid != t->sgid)
      return (uint64_t)-1;
  }

  if (rgid != UINT32_MAX) {
    t->gid = rgid;
  }
  if (egid != UINT32_MAX) {
    t->egid = egid;
  }
  if (rgid != UINT32_MAX || (egid != UINT32_MAX && egid != t->gid)) {
    t->sgid = t->egid;
  }
  t->fsgid = t->egid;
  thread_update_fastpath_state(t);
  return 0;
}

// sys_setfsuid (syscall 122)
uint64_t sys_setfsuid(struct syscall_regs *regs) {
  uint32_t fsuid = (uint32_t)regs->rdi;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  // Return the previous fsuid value
  uint32_t old_fsuid = t->fsuid;
  if (capability_has(t, CAP_SETUID) || fsuid == t->uid || fsuid == t->euid ||
      fsuid == t->suid || fsuid == t->fsuid)
    t->fsuid = fsuid;
  return old_fsuid;
}

// sys_setfsgid (syscall 123)
uint64_t sys_setfsgid(struct syscall_regs *regs) {
  uint32_t fsgid = (uint32_t)regs->rdi;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  // Return the previous fsgid value
  uint32_t old_fsgid = t->fsgid;
  if (capability_has(t, CAP_SETGID) || fsgid == t->gid || fsgid == t->egid ||
      fsgid == t->sgid || fsgid == t->fsgid)
    t->fsgid = fsgid;
  return old_fsgid;
}

uint64_t sys_getgroups(struct syscall_regs *regs) {
  int size = (int)regs->rdi;
  uint32_t *list = (uint32_t *)regs->rsi;
  struct thread *t = sched_get_current();
  if (!t || size < 0) return (uint64_t)-22;
  if (size == 0) return t->supplementary_group_count;
  if ((uint32_t)size < t->supplementary_group_count) return (uint64_t)-22;
  size_t bytes = t->supplementary_group_count * sizeof(uint32_t);
  if (bytes && (!list || !is_user_range(list, bytes) ||
                copy_to_user(list, t->supplementary_groups, bytes) != 0))
    return (uint64_t)-14;
  return t->supplementary_group_count;
}

uint64_t sys_setgroups(struct syscall_regs *regs) {
  uint32_t size = (uint32_t)regs->rdi;
  const uint32_t *list = (const uint32_t *)regs->rsi;
  struct thread *t = sched_get_current();
  if (!t || !capability_has(t, CAP_SETGID)) return (uint64_t)-1;
  if (size > MAX_SUPPLEMENTARY_GROUPS) return (uint64_t)-22;
  size_t bytes = size * sizeof(uint32_t);
  if (bytes && (!list || !is_user_range(list, bytes) ||
                copy_from_user(t->supplementary_groups, list, bytes) != 0))
    return (uint64_t)-14;
  t->supplementary_group_count = size;
  return 0;
}

// sys_getppid
uint64_t sys_getppid(struct syscall_regs *regs) {
  (void)regs;
  struct thread *t = sched_get_current();
  if (!t) return 0;
  spinlock_acquire(&tid_lock);
  uint32_t pid = t->parent ? pid_namespace_visible_locked(t, t->parent->tgid) : 0;
  spinlock_release(&tid_lock);
  return pid;
}

// sys_setpgid
uint64_t sys_setpgid(struct syscall_regs *regs) {
  int32_t pid_arg = (int32_t)regs->rdi;
  int32_t pgid_arg = (int32_t)regs->rsi;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-3;
  if (pid_arg < 0 || pgid_arg < 0)
    return (uint64_t)-22; // EINVAL
  uint32_t pid = (uint32_t)pid_arg;
  uint32_t pgid = (uint32_t)pgid_arg;
  if (pid) { pid = pid_namespace_global(current, pid); if (!pid) return (uint64_t)-3; }
  if (pgid) { pgid = pid_namespace_global(current, pgid); if (!pgid) return (uint64_t)-1; }

  spinlock_acquire(&tid_lock);
  /* The target is the calling process or one of its children. Children of
   * any thread in the caller's group count, as for wait4(). */
  struct thread *target = NULL;
  if (pid == 0 || pid == current->tgid) {
    target = current;
  } else {
    for (struct thread *owner = global_thread_list; owner && !target;
         owner = owner->global_next) {
      if (owner->tgid != current->tgid)
        continue;
      for (struct thread *c = owner->children; c; c = c->sibling_next) {
        if (c->tgid == pid && c->state != THREAD_ZOMBIE && c->state != THREAD_DEAD) {
          target = c;
          break;
        }
      }
    }
  }
  uint64_t ret = 0;
  if (!target) {
    ret = (uint64_t)-3; // ESRCH
  } else if (target->tgid != current->tgid && target->sid != current->sid) {
    ret = (uint64_t)-1; // EPERM: child in another session
  } else if (target->sid == target->tgid) {
    ret = (uint64_t)-1; // EPERM: session leaders keep their group
  } else {
    if (pgid == 0)
      pgid = target->tgid;
    /* Joining an existing group requires one in the caller's session. */
    if (pgid != target->tgid &&
        !jobctl_pgrp_in_session_locked(pgid, current->sid)) {
      ret = (uint64_t)-1; // EPERM
    } else {
      uint32_t tgid = target->tgid;
      for (struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->tgid == tgid)
          t->pgid = pgid;
      }
    }
  }
  spinlock_release(&tid_lock);
  return ret;
}

uint64_t sys_getpgid(uint64_t pid, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *current = sched_get_current();
  if (pid == 0)
    return pid_namespace_visible(current, current->pgid);
  struct thread *target = sched_get_thread_by_tid(pid_namespace_global(current, (uint32_t)pid));
  if (!target)
    return (uint64_t)-3; // ESRCH
  return pid_namespace_visible(current, target->pgid);
}

uint64_t sys_getsid(uint64_t pid, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-3; // ESRCH
  if (pid == 0)
    return pid_namespace_visible(current, current->sid ? current->sid : current->tgid);
  struct thread *target = sched_get_thread_by_tid(pid_namespace_global(current, (uint32_t)pid));
  if (!target)
    return (uint64_t)-3; // ESRCH
  return pid_namespace_visible(current, target->sid ? target->sid : target->tgid);
}

// sys_getpgrp
uint64_t sys_getpgrp(struct syscall_regs *regs) {
  (void)regs;
  struct thread *t = sched_get_current();
  if (!t)
    return 0;
  return pid_namespace_visible(t, t->pgid);
}

// sys_rseq: restartable sequences (Linux rseq(2) ABI).
//
// Registration model (matches Linux): each thread registers one 32-byte
// struct rseq { cpu_id_start, cpu_id, rseq_cs, flags, node_id, mm_cid }.
// The kernel keeps cpu_id/cpu_id_start/node_id current on every return to
// user mode (see rseq_update_cpu_id callers in syscall.c / isr.c) and
// redirects RIP to abort_ip when a preemption/signal/migration interrupts
// an active critical section (see rseq_maybe_abort).
//
// Preemption *between* user instructions always funnels back through a
// return-to-user path (syscall tail, interrupt return, signal delivery),
// so no user-memory access happens in sched_schedule() itself, where the
// runqueue lock is held and IRQs are masked.
#define RSEQ_LEN 32
#define RSEQ_FLAG_UNREGISTER 1
#define RSEQ_CPU_ID_UNINITIALIZED 0xFFFFFFFFu
#define RSEQ_CS_FLAG_NO_RESTART_ON_PREEMPT 1
#define RSEQ_CS_FLAG_NO_RESTART_ON_SIGNAL 2
#define RSEQ_CS_FLAG_NO_RESTART_ON_MIGRATE 4

struct rseq_cs_abi {
  uint32_t version;
  uint32_t flags;
  uint64_t start_ip;
  uint64_t post_commit_offset;
  uint64_t abort_ip;
};

bool rseq_update_cpu_id(struct thread *t) {
  if (!t || !t->rseq_addr)
    return true;
  struct cpu_info *cpu = cpu_get_current();
  uint32_t id = cpu ? cpu->cpu_id : 0;
  if (__builtin_expect(t->rseq_last_cpu_id == id, 1))
    return true;
  uint64_t ids = ((uint64_t)id << 32) | id;
  uint64_t node_mm = 0;
  // Fault-safe: an unmapped/torn-down rseq area just keeps stale values;
  // the next successful update fixes it. Offsets per Linux struct rseq:
  // cpu_id_start@0, cpu_id@4, flags@16, node_id@20, mm_cid@24.
  unsigned long left = 0;
  left |= copy_to_user((void *)(t->rseq_addr + 0), &ids, sizeof(ids));
  left |= copy_to_user((void *)(t->rseq_addr + 20), &node_mm, sizeof(node_mm));
  if (left == 0)
    t->rseq_last_cpu_id = id;
  return left == 0;
}

bool rseq_maybe_abort(struct thread *t, uint64_t *rip_inout) {
  if (!t || !t->rseq_addr || !rip_inout)
    return false;
  uint64_t cs_ptr = 0;
  if (copy_from_user(&cs_ptr, (const void *)(t->rseq_addr + 8),
                     sizeof(cs_ptr)) != 0)
    return false;
  if (!cs_ptr)
    return false; // Not inside a critical section.
  struct rseq_cs_abi cs;
  if (copy_from_user(&cs, (const void *)cs_ptr, sizeof(cs)) != 0)
    return false;
  if (cs.version != 0)
    return false;
  uint64_t rip = *rip_inout;
  if (rip < cs.start_ip || rip >= cs.start_ip + cs.post_commit_offset)
    return false; // Outside the critical section: nothing to abort.
  if (cs.flags & (RSEQ_CS_FLAG_NO_RESTART_ON_PREEMPT |
                  RSEQ_CS_FLAG_NO_RESTART_ON_SIGNAL |
                  RSEQ_CS_FLAG_NO_RESTART_ON_MIGRATE))
    return false; // Userspace asked to handle this event itself.
  if (t->rseq_sig != 0) {
    uint32_t sig_at_abort = 0;
    if (copy_from_user(&sig_at_abort, (const void *)cs.abort_ip,
                       sizeof(sig_at_abort)) != 0)
      return false;
    if (sig_at_abort != t->rseq_sig)
      return false; // Signature mismatch: refuse to redirect.
  }
  uint64_t zero = 0;
  copy_to_user((void *)(t->rseq_addr + 8), &zero, sizeof(zero));
  *rip_inout = cs.abort_ip;
  return true;
}

uint64_t sys_rseq(struct syscall_regs *regs) {
  uint64_t addr = regs->rdi;
  uint64_t len = regs->rsi;
  uint64_t flags = regs->rdx;
  uint64_t sig = regs->r10; // 4th syscall arg arrives in r10, not rcx.
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-14; // EFAULT: no thread to register for.

  if (flags & (uint64_t)~(uint64_t)RSEQ_FLAG_UNREGISTER)
    return (uint64_t)-22; // EINVAL: unknown flags.

  if (flags & RSEQ_FLAG_UNREGISTER) {
    // Idempotent: unregistering when nothing is registered succeeds.
    current->rseq_addr = 0;
    current->rseq_len = 0;
    current->rseq_sig = 0;
    current->rseq_last_cpu_id = RSEQ_CPU_ID_UNINITIALIZED;
    return 0;
  }

  if (len != RSEQ_LEN)
    return (uint64_t)-22; // EINVAL: struct rseq is 32 bytes.
  if (addr & 31)
    return (uint64_t)-22; // EINVAL: 32-byte alignment required.
  if (!vmm_is_user_addr_range_writable(addr, RSEQ_LEN))
    return (uint64_t)-14; // EFAULT.
  if (current->rseq_addr && current->rseq_addr != addr)
    return (uint64_t)-16; // EBUSY: already registered elsewhere.

  current->rseq_addr = addr;
  current->rseq_len = RSEQ_LEN;
  current->rseq_sig = (uint32_t)sig;
  current->rseq_last_cpu_id = RSEQ_CPU_ID_UNINITIALIZED;

  // Publish the initial state so glibc never observes UNINITIALIZED:
  // flags/node/mm_cid zero, cpu ids = current CPU. Every copy is checked:
  // returning 0 while leaving cpu_id == UNINITIALIZED makes glibc abort
  // with the same "rseq registration failed" message as a syscall error.
  {
    uint32_t zero = 0;
    unsigned long left = 0;
    left |= copy_to_user((void *)(addr + 16), &zero, sizeof(zero)); // flags
    left |= copy_to_user((void *)(addr + 20), &zero, sizeof(zero)); // node_id
    left |= copy_to_user((void *)(addr + 24), &zero, sizeof(zero)); // mm_cid
    if (left != 0) {
      current->rseq_addr = 0;
      current->rseq_len = 0;
      current->rseq_sig = 0;
      return (uint64_t)-14; // EFAULT.
    }
  }
  if (!rseq_update_cpu_id(current)) {
    current->rseq_addr = 0;
    current->rseq_len = 0;
    current->rseq_sig = 0;
    return (uint64_t)-14; // EFAULT: could not publish cpu_id.
  }
  return 0;
}

// sys_setsid
uint64_t sys_setsid(struct syscall_regs *regs) {
  (void)regs;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  // POSIX: setsid() operates on the calling *process* (thread group), not an
  // individual thread. Use tgid (== tid for the group leader/single-threaded
  // case) so a non-leader thread of a group-leader process still gets EPERM.
  uint32_t pid = current->tgid ? current->tgid : current->tid;
  // POSIX: A process group leader cannot create a new session.
  // PID 1 (init) is pgid 1 by design (see kernel.c), so setsid() from init
  // correctly returns -EPERM; callers are expected to fork first.
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    /* EPERM if any process (including the caller) already uses pid as its
     * process group: the new session's group must be fresh. */
    if (t->pgid == pid && t->state != THREAD_ZOMBIE && t->state != THREAD_DEAD) {
      spinlock_release(&tid_lock);
      return (uint64_t)-1; // -EPERM
    }
  }
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->tgid != pid)
      continue;
    t->sid = pid;
    t->pgid = pid;
    t->ctty = NULL; // Clear controlling terminal
  }
  spinlock_release(&tid_lock);

  klog_debugf("[SETSID] New session created: %llu\n", (unsigned long long)current->sid);

  return pid_namespace_visible(current, current->sid);
}

struct kernel_timeval {
  int64_t tv_sec;
  int64_t tv_usec;
};

struct kernel_itimerval {
  struct kernel_timeval it_interval;
  struct kernel_timeval it_value;
};

#define ITIMER_REAL 0

static void ms_to_timeval(uint64_t ms, struct kernel_timeval *tv) {
  tv->tv_sec = (int64_t)(ms / 1000);
  tv->tv_usec = (int64_t)((ms % 1000) * 1000);
}

static bool timeval_to_ms(const struct kernel_timeval *tv, uint64_t *ms) {
  if (tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000)
    return false;
  if ((uint64_t)tv->tv_sec > (UINT64_MAX - 999) / 1000)
    return false;
  *ms = (uint64_t)tv->tv_sec * 1000 +
        ((uint64_t)tv->tv_usec + 999) / 1000;
  return true;
}

uint64_t sys_setitimer(uint64_t which, uint64_t new_value_ptr,
                              uint64_t old_value_ptr, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  if (which != ITIMER_REAL)
    return (uint64_t)-22;
  if (!new_value_ptr ||
      !vmm_is_user_addr_range_valid(new_value_ptr,
                                    sizeof(struct kernel_itimerval)))
    return (uint64_t)-14;
  if (old_value_ptr &&
      !vmm_is_user_addr_range_writable(old_value_ptr,
                                    sizeof(struct kernel_itimerval)))
    return (uint64_t)-14;

  /* Copy input first because old_value is allowed to alias new_value. */
  struct kernel_itimerval new_value;
  if (copy_from_user(&new_value, (const void *)new_value_ptr, sizeof(new_value)) != 0)
    return (uint64_t)-14;

  uint64_t value_ms;
  uint64_t interval_ms;
  if (!timeval_to_ms(&new_value.it_value, &value_ms) ||
      !timeval_to_ms(&new_value.it_interval, &interval_ms))
    return (uint64_t)-22;

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-22;

  uint64_t now = lapic_timer_get_ms();
  uint64_t remaining_ms = 0;
  uint64_t old_interval_ms = 0;
  sched_itimer_set_group(t, now, value_ms, interval_ms, &remaining_ms,
                         &old_interval_ms);

  struct kernel_itimerval old_value = {0};
  ms_to_timeval(remaining_ms, &old_value.it_value);
  ms_to_timeval(old_interval_ms, &old_value.it_interval);

  if (old_value_ptr &&
      copy_to_user((void *)old_value_ptr, &old_value, sizeof(old_value)) != 0)
    return (uint64_t)-14;
  return 0;
}

uint64_t sys_alarm(uint64_t seconds, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  struct thread *t = sched_get_current();
  if (!t) return 0;
  uint64_t now = lapic_timer_get_ms();
  uint64_t remaining_ms = 0;
  sched_itimer_set_group(t, now, seconds * 1000, 0, &remaining_ms, NULL);
  return (remaining_ms + 999) / 1000;
}

// getrusage (syscall 98)
#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

static void rusage_set_times(struct rusage *ru, uint64_t user_ns,
                             uint64_t system_ns) {
  ru->ru_utime.tv_sec = (int64_t)(user_ns / 1000000000ULL);
  ru->ru_utime.tv_usec = (int64_t)(user_ns % 1000000000ULL / 1000);
  ru->ru_stime.tv_sec = (int64_t)(system_ns / 1000000000ULL);
  ru->ru_stime.tv_usec = (int64_t)(system_ns % 1000000000ULL / 1000);
}

/* The callers without take_mm_lock hold tid_lock. */
void process_fill_thread_rusage(struct thread *t, struct rusage *ru,
                                bool take_mm_lock) {
  memset(ru, 0, sizeof(*ru));
  if (!t)
    return;

  uint64_t user_ns, system_ns;
  sched_cputime_group_ns(t, !take_mm_lock, &user_ns, &system_ns);
  rusage_set_times(ru, user_ns, system_ns);

  struct mm_struct *mm = t->mm;
  if (mm) {
    uint64_t faults = __atomic_load_n(&mm->nr_faults, __ATOMIC_RELAXED);
    uint64_t major = __atomic_load_n(&mm->maj_flt, __ATOMIC_RELAXED);
    ru->ru_minflt = (int64_t)(faults - major);
    ru->ru_majflt = (int64_t)major;
    uint64_t resident = 0;
    uint64_t brk_cur = __atomic_load_n(&mm->brk_current, __ATOMIC_RELAXED);
    uint64_t brk_base = __atomic_load_n(&mm->brk_base, __ATOMIC_RELAXED);
    (void)take_mm_lock;
    if (brk_cur > brk_base)
      resident += brk_cur - brk_base;
    ru->ru_maxrss = (int64_t)(resident / 1024);
    if (ru->ru_maxrss == 0)
      ru->ru_maxrss = 4;
  }
}

uint64_t sys_getrusage(uint64_t who, uint64_t usage_ptr, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (!usage_ptr || !is_user_range((const void *)usage_ptr, sizeof(struct rusage)))
    return (uint64_t)-14; // EFAULT

  int who_int = (int)(int64_t)who;
  if (who_int != RUSAGE_SELF && who_int != RUSAGE_CHILDREN &&
      who_int != RUSAGE_THREAD)
    return (uint64_t)-22; // EINVAL

  struct rusage kru;
  struct rusage *ru = &kru;
  memset(ru, 0, sizeof(*ru));

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-22;

  if (who_int == RUSAGE_SELF || who_int == RUSAGE_THREAD) {
    uint64_t user_ns, system_ns;
    bool group = who_int == RUSAGE_SELF;
    uint32_t id = group ? (t->tgid ? t->tgid : t->tid) : t->tid;
    if (!sched_cputime_ns(id, group, &user_ns, &system_ns))
      return (uint64_t)-22;
    rusage_set_times(ru, user_ns, system_ns);

    // Report resident memory if mm is available
    if (t->mm) {
      uint64_t faults = __atomic_load_n(&t->mm->nr_faults, __ATOMIC_RELAXED);
      uint64_t major = __atomic_load_n(&t->mm->maj_flt, __ATOMIC_RELAXED);
      ru->ru_minflt = (int64_t)(faults - major);
      ru->ru_majflt = (int64_t)major;
      // Convert bytes to KB for ru_maxrss (Linux convention)
      uint64_t resident = 0;
      spinlock_acquire(&t->mm->lock);
      // Estimate from brk range + mmap allocations
      if (t->mm->brk_current > t->mm->brk_base)
        resident += t->mm->brk_current - t->mm->brk_base;
      spinlock_release(&t->mm->lock);
      ru->ru_maxrss = (int64_t)(resident / 1024);
      if (ru->ru_maxrss == 0)
        ru->ru_maxrss = 4; // minimum 4 KB
    }
  } else {
    uint64_t user_ns, system_ns;
    sched_cputime_children_ns(&user_ns, &system_ns);
    rusage_set_times(ru, user_ns, system_ns);
  }

  if (copy_to_user((void *)usage_ptr, &kru, sizeof(kru)) != 0)
    return (uint64_t)-14;

  return 0;
}

// Resource Limits (getrlimit / prlimit64)
struct rlimit {
  uint64_t rlim_cur;
  uint64_t rlim_max;
};

#define RLIM_INFINITY ((uint64_t)-1)

/* The effective limits are still fixed, but every ABI transfer must use
 * fault-safe user copies: Chromium can pass buffers protected with mprotect. */
static struct rlimit resource_limit_value(uint32_t resource) {
  struct rlimit limit = {RLIM_INFINITY, RLIM_INFINITY};
  if (resource == 7) { /* RLIMIT_NOFILE */
    limit.rlim_cur = limit.rlim_max = MAX_FDS;
  } else if (resource == 4) { /* RLIMIT_CORE */
    limit.rlim_cur = 0;
  } else if (resource == 3) { /* RLIMIT_STACK */
    limit.rlim_cur = limit.rlim_max = 8 * 1024 * 1024;
  } else if (resource == 14) { /* RLIMIT_RTPRIO */
    limit.rlim_cur = limit.rlim_max = RTPRIO_LIMIT;
  }
  return limit;
}

static int resource_limit_read(uint64_t user, struct rlimit *limit) {
  if (copy_from_user(limit, (const void *)user, sizeof(*limit)) != 0)
    return -14;
  return limit->rlim_cur > limit->rlim_max ? -22 : 0;
}

uint64_t sys_getrlimit(uint64_t resource_arg, uint64_t rlim_ptr,
                              uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  uint32_t resource = (uint32_t)resource_arg;
  if (resource >= 16) return (uint64_t)-22;
  struct rlimit limit = resource_limit_value(resource);
  struct thread *t = sched_get_current();
  if (t && t->seccomp_compat_dispatch) {
    uint32_t narrow[2] = {
      limit.rlim_cur > UINT32_MAX ? UINT32_MAX : (uint32_t)limit.rlim_cur,
      limit.rlim_max > UINT32_MAX ? UINT32_MAX : (uint32_t)limit.rlim_max
    };
    return copy_to_user((void *)rlim_ptr, narrow, sizeof(narrow)) ? (uint64_t)-14 : 0;
  }
  return copy_to_user((void *)rlim_ptr, &limit, sizeof(limit)) != 0
             ? (uint64_t)-14 : 0;
}

uint64_t sys_prlimit64(struct syscall_regs *regs) {
  uint32_t pid = (uint32_t)regs->rdi;
  uint32_t resource = (uint32_t)regs->rsi;
  if (resource >= 16) return (uint64_t)-22;
  struct rlimit requested;
  if (regs->rdx) {
    int error = resource_limit_read(regs->rdx, &requested);
    if (error) return (uint64_t)(int64_t)error;
  }
  if (pid != 0) {
    struct thread *current = sched_get_current();
    struct sched_thread_snapshot target;
    if (!sched_get_thread_snapshot(pid_namespace_global(sched_get_current(), pid), &target)) return (uint64_t)-3;
    if (!current || (target.tgid ? target.tgid : target.tid) !=
                        (current->tgid ? current->tgid : current->tid))
      return (uint64_t)-1; /* Other processes remain unsupported. */
  }
  if (regs->r10) {
    struct rlimit previous = resource_limit_value(resource);
    if (copy_to_user((void *)regs->r10, &previous, sizeof(previous)) != 0)
      return (uint64_t)-14;
  }
  /* Preserve the existing fixed-limit policy for valid setter requests. */
  return 0;
}

uint64_t sys_setrlimit(uint64_t resource_arg, uint64_t rlim_ptr,
                              uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if ((uint32_t)resource_arg >= 16) return (uint64_t)-22;
  struct rlimit requested;
  return (uint64_t)(int64_t)resource_limit_read(rlim_ptr, &requested);
}

/* linux/membarrier.h. The SYNC_CORE and RSEQ variants are not supported, and
 * QUERY says so. */
enum {
  MEMBARRIER_QUERY = 0,
  MEMBARRIER_GLOBAL = 1 << 0,
  MEMBARRIER_GLOBAL_EXPEDITED = 1 << 1,
  MEMBARRIER_REGISTER_GLOBAL_EXPEDITED = 1 << 2,
  MEMBARRIER_PRIVATE_EXPEDITED = 1 << 3,
  MEMBARRIER_REGISTER_PRIVATE_EXPEDITED = 1 << 4,
  MEMBARRIER_GET_REGISTRATIONS = 1 << 9,
};

/* Makes every running thread of this process (private) or of the system
 * (global) pass a full memory barrier before it returns, so that programs can
 * leave the barrier out of their fast path.
 *
 * A page shootdown does exactly that: it interrupts the CPUs that run the
 * address space and waits for their answers. A CPU it skips publishes its next
 * thread with a full barrier before that thread reaches user mode. Which page
 * does not matter: losing one translation is cheap. */
uint64_t sys_membarrier(uint64_t cmd_arg, uint64_t flags, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  int cmd = (int)cmd_arg;
  struct thread *t = sched_get_current();
  if ((uint32_t)flags || !t || !t->mm)
    return (uint64_t)-22; // EINVAL

  switch (cmd) {
  case MEMBARRIER_QUERY:
    return MEMBARRIER_GLOBAL | MEMBARRIER_GLOBAL_EXPEDITED |
           MEMBARRIER_REGISTER_GLOBAL_EXPEDITED | MEMBARRIER_PRIVATE_EXPEDITED |
           MEMBARRIER_REGISTER_PRIVATE_EXPEDITED | MEMBARRIER_GET_REGISTRATIONS;
  case MEMBARRIER_REGISTER_GLOBAL_EXPEDITED:
  case MEMBARRIER_REGISTER_PRIVATE_EXPEDITED:
    __atomic_or_fetch(&t->mm->membarrier_registered, (uint32_t)cmd,
                      __ATOMIC_SEQ_CST);
    return 0;
  case MEMBARRIER_GET_REGISTRATIONS:
    return __atomic_load_n(&t->mm->membarrier_registered, __ATOMIC_SEQ_CST);
  case MEMBARRIER_PRIVATE_EXPEDITED:
    if (!(__atomic_load_n(&t->mm->membarrier_registered, __ATOMIC_SEQ_CST) &
          MEMBARRIER_REGISTER_PRIVATE_EXPEDITED))
      return (uint64_t)-1; // EPERM
    break;
  case MEMBARRIER_GLOBAL:
  case MEMBARRIER_GLOBAL_EXPEDITED:
    break;
  default:
    return (uint64_t)-22; // EINVAL
  }

  /* With interrupts masked the shootdown would only be queued. */
  hal_irq_state_t irq = hal_irq_save();
  hal_irq_enable();
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  tlb_shootdown_page_for(cmd == MEMBARRIER_PRIVATE_EXPEDITED ? 4096
                                                            : KERNEL_SPACE_BASE,
                         t->cr3);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  hal_irq_restore(irq);
  return 0;
}

// Registration
uint64_t sys_sched_yield(uint64_t a0, uint64_t a1, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  sched_yield_user();
  return 0;
}

uint64_t sys_sched_setaffinity(uint64_t pid, uint64_t len,
                                      uint64_t user_mask_ptr, uint64_t a3,
                                      uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!user_mask_ptr)
    return (uint64_t)-14; // EFAULT
  if (len < sizeof(uint64_t))
    return (uint64_t)-22; // EINVAL

  struct thread *current = sched_get_current();
  struct thread *target =
      pid == 0 ? current : sched_get_thread_by_tid(pid_namespace_global(sched_get_current(), (uint32_t)pid));
  if (!target)
    return (uint64_t)-3; // ESRCH

  if (!vmm_is_user_addr_range_valid(user_mask_ptr, sizeof(uint64_t)))
    return (uint64_t)-14;

  /* SMAP-safe copy: the old direct dereference faulted under SMAP and made
   * every affinity request fail silently. */
  uint64_t mask = 0;
  if (copy_from_user(&mask, (const void *)user_mask_ptr, sizeof(mask)) != 0)
    return (uint64_t)-14;

  // Sanity check: must have at least one valid CPU in the mask
  uint32_t cpu_count = cpu_get_count();
  uint64_t all_cpus_mask = (1ULL << cpu_count) - 1;
  if (cpu_count >= 64)
    all_cpus_mask = ~0ULL;

  if (!(mask & all_cpus_mask))
    return (uint64_t)-22; // EINVAL

  __atomic_store_n(&target->cpu_affinity, mask & all_cpus_mask, __ATOMIC_RELEASE);
  sched_enforce_affinity(target);
  return 0;
}
