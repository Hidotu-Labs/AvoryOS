#include "procfs_pid_internal.h"

// Parse a decimal string; returns 0 if not a pure number.
uint32_t str_to_pid(const char *s) {
  if (!s || !*s)
    return 0;
  uint32_t v = 0;
  for (const char *p = s; *p; p++) {
    if (*p < '0' || *p > '9')
      return 0;
    v = v * 10 + (uint32_t)(*p - '0');
  }
  return v;
}

// Map thread_state_t to the single-char Linux stat state.
static char thread_state_char(thread_state_t s) {
  switch (s) {
  case THREAD_RUNNING: return 'R';
  case THREAD_READY:   return 'R';
  case THREAD_BLOCKED: return 'S';
  case THREAD_SLEEPING:return 'S';
  case THREAD_DEAD:    return 'Z';
  case THREAD_ZOMBIE:  return 'Z';
  default:             return 'S';
  }
}
bool procfs_pid_ptrace_access(uint32_t pid) {
  struct thread *current = sched_get_current();
  struct sched_thread_snapshot target;
  if (!current || !procfs_pid_visible(pid) ||
      !sched_get_thread_snapshot(pid, &target)) return false;
  if (target.tgid == current->tgid) return true;
  /* Linux ptrace_may_access(PTRACE_MODE_READ_FSCREDS): the caller's fs ids
   * must match all of the target's real, effective and saved ids, and the
   * target must be dumpable. Without this a user cannot inspect their own
   * processes' syscall/fd/maps (ps, lsof, gdb attach, hang triage). */
  if (!target.nondumpable &&
      current->fsuid == target.uid && current->fsuid == target.euid &&
      current->fsuid == target.suid && current->fsgid == target.gid &&
      current->fsgid == target.egid && current->fsgid == target.sgid)
    return true;
  return capability_has(current, CAP_SYS_PTRACE);
}

static uint32_t procfs_task_stat_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer, bool group) {
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  char buf[512];
  /* An exited thread keeps no time of its own; its process does. */
  uint64_t user_ns = 0, system_ns = 0;
  sched_cputime_ns(group && t.tgid ? t.tgid : pid, group, &user_ns, &system_ns);
  uint64_t user_jiffies = user_ns / 10000000ULL;
  uint64_t system_jiffies = system_ns / 10000000ULL;
  uint64_t start_ticks = t.start_time_ms / 10;
  if (start_ticks == 0)
    start_ticks = 1;

  // Fields:
  // 1:pid 2:(comm) 3:state 4:ppid 5:pgrp 6:session 7:tty 8:tpgid 9:flags
  // 10..13:flt 14:utime 15:stime 16:cutime 17:cstime 18:pri 19:nice 20:threads 21:itreal 22:starttime
  // 23:vsize (bytes) 24:rss (pages) 25..38: 14 zeroes
  // 39:processor 40..52: 13 zeroes
  uint64_t virt_bytes = 0, res_bytes = 0;
  sched_get_mem_recent(pid, &virt_bytes, &res_bytes);

  int len = snprintf(buf, sizeof(buf),
      "%u (%s) %c %u %u %u 0 0 %u %llu 0 %llu 0 %llu %llu "
      "0 0 20 0 1 0 %llu "
      "%llu %llu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 %u "
      "0 0 0 0 0 0 0 0 0 0 0 0 0\n",
      pid_namespace_visible(sched_get_current(), pid),
      t.comm[0] ? t.comm : "unknown",
      t.job_stop_signal ? 'T' : thread_state_char(t.state),
      pid_namespace_visible(sched_get_current(), t.parent_pid),
      pid_namespace_visible(sched_get_current(), t.pgid),
      pid_namespace_visible(sched_get_current(), t.sid ? t.sid : t.pgid),
      t.is_kthread ? 0x00200000u /* PF_KTHREAD */ : 0u,
      (unsigned long long)(t.nr_faults - t.maj_flt),
      (unsigned long long)t.maj_flt,
      (unsigned long long)user_jiffies,
      (unsigned long long)system_jiffies,
      (unsigned long long)start_ticks,
      (unsigned long long)virt_bytes,
      (unsigned long long)(res_bytes / PAGE_SIZE),
      t.cpu_index);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_pid_stat_read(vfs_node_t *node, uint32_t offset,
                              uint32_t size, uint8_t *buffer) {
  return procfs_task_stat_read(node, offset, size, buffer, true);
}

/* /proc/<pid>/task/<tid>/stat: this thread alone. */
uint32_t procfs_tid_stat_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  return procfs_task_stat_read(node, offset, size, buffer, false);
}

/* /proc/<pid>/task/<tid>/pollhist - the thread's last poll/ppoll waits,
 * oldest first: how long it was awake before the wait, how long it really
 * slept, the timeout it asked for, and which fd ended the wait (-1 =
 * timeout). An event loop that wakes late shows slept_us close to its
 * timeout with wake_fd -1; one woken on time shows the fd that fired. */
uint32_t procfs_pid_pollhist_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  struct sched_thread_snapshot *t = kmalloc(sizeof(*t));
  if (!t)
    return 0;
  if (!sched_get_thread_snapshot(node->impl, t)) {
    kfree(t);
    return 0;
  }
  char *buf = kmalloc(2048);
  if (!buf) {
    kfree(t);
    return 0;
  }
  int len = snprintf(buf, 2048, "%10s %10s %10s %10s %6s %7s\n", "end_ms",
                     "awake_us", "slept_us", "timeout_ms", "result", "wake_fd");
  uint32_t next = t->poll_hist_next;
  uint32_t count = next < THREAD_POLL_HIST ? next : THREAD_POLL_HIST;
  uint64_t prev_end = 0;
  for (uint32_t i = 0; i < count && len < 2000; i++) {
    const struct thread_poll_record *r =
        &t->poll_hist[(next - count + i) % THREAD_POLL_HIST];
    uint64_t start = r->end_us - r->slept_us;
    long long awake = prev_end && start >= prev_end ? (long long)(start - prev_end) : -1;
    len += snprintf(buf + len, 2048 - len, "%10llu %10lld %10u %10d %6d %7d\n",
                    (unsigned long long)(r->end_us / 1000ULL), awake,
                    r->slept_us, r->timeout_ms, r->result, r->wake_fd);
    prev_end = r->end_us;
  }
  kfree(t);
  if (len < 0)
    len = 0;
  if (len > 2047)
    len = 2047;
  node->length = (uint32_t)len;
  uint32_t ret = 0;
  if (offset < (uint32_t)len) {
    ret = size;
    if (offset + ret > (uint32_t)len)
      ret = (uint32_t)len - offset;
    memcpy(buffer, buf + offset, ret);
  }
  kfree(buf);
  return ret;
}

// /proc/<pid>/syscall - last dispatched syscall + args + return value.
// Sampling it twice on a 100% single-threaded spinner names the call:
// a stable number with an instant error return is the spin.
uint32_t procfs_pid_syscall_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  const char *name = syscall_get_name(t.last_syscall_num);
  char *buf = kmalloc(1024);
  if (!buf)
    return 0;
  int len;
  if (t.last_syscall_num == 271 || t.last_syscall_num == 7) {
    /* ppoll/poll: show the requested timeout and fd count so a spin
     * reads as timeout={0,0} (userspace busy-poll) vs a real wait. */
    len = snprintf(buf, 1024,
        "%llu %s ret=%lld nfds=%llu timeout=%lld.%09lld args=0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx\n"
        "pollset: %d(0x%x:%s) %d(0x%x:%s) %d(0x%x:%s) %d(0x%x:%s) %d(0x%x:%s) %d(0x%x:%s) %d(0x%x:%s) %d(0x%x:%s)\n",
        (unsigned long long)t.last_syscall_num,
        name ? name : "unknown",
        (long long)t.last_syscall_ret,
        (unsigned long long)t.last_poll_nfds,
        (long long)t.last_poll_sec, (long long)t.last_poll_nsec,
        (unsigned long long)t.last_syscall_args[0],
        (unsigned long long)t.last_syscall_args[1],
        (unsigned long long)t.last_syscall_args[2],
        (unsigned long long)t.last_syscall_args[3],
        (unsigned long long)t.last_syscall_args[4],
        (unsigned long long)t.last_syscall_args[5],
        t.last_poll_fds[0], t.last_poll_events[0], t.last_poll_paths[0],
        t.last_poll_fds[1], t.last_poll_events[1], t.last_poll_paths[1],
        t.last_poll_fds[2], t.last_poll_events[2], t.last_poll_paths[2],
        t.last_poll_fds[3], t.last_poll_events[3], t.last_poll_paths[3],
        t.last_poll_fds[4], t.last_poll_events[4], t.last_poll_paths[4],
        t.last_poll_fds[5], t.last_poll_events[5], t.last_poll_paths[5],
        t.last_poll_fds[6], t.last_poll_events[6], t.last_poll_paths[6],
        t.last_poll_fds[7], t.last_poll_events[7], t.last_poll_paths[7]);
  } else {
    len = snprintf(buf, 1024,
        "%llu %s ret=%lld args=0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx\n",
      (unsigned long long)t.last_syscall_num,
      name ? name : "unknown",
      (long long)t.last_syscall_ret,
      (unsigned long long)t.last_syscall_args[0],
      (unsigned long long)t.last_syscall_args[1],
      (unsigned long long)t.last_syscall_args[2],
      (unsigned long long)t.last_syscall_args[3],
      (unsigned long long)t.last_syscall_args[4],
      (unsigned long long)t.last_syscall_args[5]);
  }

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

// /proc/sysprof: read for the per-syscall time table, write anything to reset.
uint32_t procfs_sysprof_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
  enum { CAP = 4096 };
  char *buf = kmalloc(CAP);
  if (!buf)
    return 0;
  uint32_t len = syscall_prof_format(buf, CAP);
  node->length = len;
  if (offset >= len) {
    kfree(buf);
    return 0;
  }
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

uint32_t procfs_sysprof_write(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  (void)node;
  (void)offset;
  (void)buffer;
  syscall_prof_reset();
  return size;
}

// /proc/<pid>/status
uint32_t procfs_pid_status_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  char buf[1024];

  uint64_t virt_bytes = 0;
  uint64_t res_bytes = 0;
  sched_get_mem_recent(pid, &virt_bytes, &res_bytes);

  uint64_t virt_kb = virt_bytes / 1024;
  uint64_t rss_kb  = res_bytes / 1024;

  int len = snprintf(buf, sizeof(buf),
      "Name:\t%s\n"
      "State:\t%c\n"
      "Tgid:\t%u\n"
      "Pid:\t%u\n"
      "PPid:\t%u\n"
      "Uid:\t%u\t%u\t%u\t%u\n"
      "Gid:\t%u\t%u\t%u\t%u\n"
      "Threads:\t%u\n"
      "VmSize:\t%llu kB\n"
      "VmRSS:\t%llu kB\n"
      "KHeapAlloc:\t%llu B\n"
      "PmmAlloc:\t%llu B\n"
      "SigPnd:\t%016llx\n"
      "SigBlk:\t%016llx\n"
      "SigIgn:\t%016llx\n"
      "SigCgt:\t%016llx\n"
      "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\n"
      "CapBnd:\t%016llx\nCapAmb:\t%016llx\n"
      "NoNewPrivs:\t%u\nSeccomp:\t%u\n"
      "Faults:\t%llu (major %llu) %llu us since exec\n"
      "FaultTypes:\tread %llu/%lluus write %llu/%lluus cow %llu/%lluus\n"
      "Syscalls:\t%llu %llu us since exec\n",
      t.comm[0] ? t.comm : "unknown",
      t.job_stop_signal ? 'T' : thread_state_char(t.state),
      pid_namespace_visible(sched_get_current(), t.tgid ? t.tgid : t.tid),
      pid_namespace_visible(sched_get_current(), t.tid),
      pid_namespace_visible(sched_get_current(), t.parent_pid),
      t.uid, t.euid, t.suid, t.uid,
      t.gid, t.egid, t.sgid, t.gid,
      sched_get_group_threads(t.tgid ? t.tgid : t.tid, 0, NULL),
      (unsigned long long)virt_kb,
      (unsigned long long)rss_kb,
      (unsigned long long)t.kheap_alloc_bytes,
      (unsigned long long)t.pmm_alloc_bytes,
      (unsigned long long)t.pending_signals,
      (unsigned long long)t.blocked_signals,
      (unsigned long long)t.ignored_signals,
      (unsigned long long)t.caught_signals,
      (unsigned long long)t.cap_inheritable, (unsigned long long)t.cap_permitted,
      (unsigned long long)t.cap_effective, (unsigned long long)t.cap_bounding,
      (unsigned long long)t.cap_ambient, t.no_new_privs ? 1u : 0u, t.seccomp_mode,
      (unsigned long long)t.nr_faults, (unsigned long long)t.maj_flt,
      (unsigned long long)(tsc_cycles_to_ns(t.fault_cycles) / 1000),
      (unsigned long long)t.fault_class_count[0],
      (unsigned long long)(tsc_cycles_to_ns(t.fault_class_cycles[0]) / 1000),
      (unsigned long long)t.fault_class_count[1],
      (unsigned long long)(tsc_cycles_to_ns(t.fault_class_cycles[1]) / 1000),
      (unsigned long long)t.fault_class_count[2],
      (unsigned long long)(tsc_cycles_to_ns(t.fault_class_cycles[2]) / 1000),
      (unsigned long long)t.nr_syscalls,
      (unsigned long long)(tsc_cycles_to_ns(t.syscall_cycles) / 1000));

  if (len < 0)
    return 0;
  if (len >= (int)sizeof(buf))
    len = (int)sizeof(buf) - 1;

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

/* The arguments as they are in the program's memory now. Browsers and daemons
 * rewrite them after fork() to tell their processes apart, and the copy taken
 * at exec holds only 512 bytes. As on Linux, a last byte that is not NUL means
 * a longer title, which then ends at its first NUL. */
static size_t cmdline_live_read(uint32_t pid, uint32_t offset, uint32_t size,
                                uint8_t *buffer, size_t *total) {
  uint64_t cr3 = 0;
  struct mm_struct *mm = sched_pin_mm(pid, &cr3);
  if (!mm)
    return 0;
  uint64_t start = mm->arg_start, end = mm->arg_end;
  size_t got = 0;
  char last = 0;
  *total = 0;
  if (start && end > start && mm_read_remote(mm, cr3, end - 1, &last, 1) == 1) {
    if (!last) {
      *total = end - start;
      if (offset < *total) {
        if (size > *total - offset)
          size = (uint32_t)(*total - offset);
        got = mm_read_remote(mm, cr3, start + offset, buffer, size);
      }
    } else {
      char *page = kmalloc(PAGE_SIZE);
      size_t n = page ? mm_read_remote(mm, cr3, start, page, PAGE_SIZE) : 0;
      size_t len = 0;
      while (len < n && page[len])
        len++;
      *total = len < n ? len + 1 : len;
      if (offset < *total) {
        got = *total - offset < size ? *total - offset : size;
        memcpy(buffer, page + offset, got);
      }
      if (page)
        kfree(page);
    }
  }
  mm_put(mm, cr3);
  return got;
}

/*
 * /proc/<pid>/cmdline - the program's arguments, NUL separated
 * exactly like Linux.  Readers match command lines against this content
 * (pgrep/pkill -f, ps, jps, every "is it already running?" guard in the desktop
 * scripts), so it has to carry the full path the process was invoked with.
 *
 * Falls back to comm only when no argv was recorded - a kernel thread, or the
 * window after a fresh exec's address space was reset but before its stack was
 * built - so readers get a usable name instead of an empty file.
 */
uint32_t procfs_pid_cmdline_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = node->impl;

  size_t total = 0;
  size_t got = cmdline_live_read(pid, offset, size, buffer, &total);
  if (got || (total && offset >= total)) {
    node->length = (uint32_t)total;
    return (uint32_t)got;
  }
  /* Unreadable, or exited: the copy from exec. */
  total = sched_thread_cmdline_size(pid);
  if (total > 0) {
    node->length = (uint32_t)total;
    return (uint32_t)sched_read_thread_cmdline(pid, offset, size, buffer);
  }

  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  /* Match Linux ABI: kernel threads have an empty /proc/<pid>/cmdline so
   * ps displays them as [comm] (checked by eudev's container detector). */
  if (t.is_kthread) {
    node->length = 0;
    return 0;
  }

  const char *cmd = t.comm[0] ? t.comm : "unknown";
  uint32_t len = (uint32_t)strlen(cmd) + 1; // include NUL
  node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, cmd + offset, size);
  return size;
}

/*
 * /proc/<pid>/comm - the thread name, newline terminated.  This is the file
 * pgrep/pkill match against when -f is NOT given, and it is deliberately
 * distinct from cmdline: comm is capped at 15 characters and holds a bare
 * name, never a path.
 */
/* /proc/<pid>/cgroup — hybrid: v1 multi-controller stub line + real v2 line.
 * v1 named hierarchies appear as "name=NAME"; queries may use bare ("elogind")
 * or prefixed ("name=elogind") form depending on call site. List bare cpu/
 * memory/pids/systemd/elogind/openrc plus name= variants so any legacy query
 * matches; that stub stays at "/". The "0::" line is the process's real
 * cgroup2 path: systemd derives its own cgroup root from it, and a user
 * manager told "/" tries to join /init.scope and dies with EACCES. */
uint32_t procfs_pid_cgroup_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  static const char v1_line[] = "2:cpu,memory,pids,systemd,elogind,openrc,name=elogind,name=systemd:/\n0::";
  char cgroup_line[sizeof(v1_line) + 512];
  memcpy(cgroup_line, v1_line, sizeof(v1_line) - 1);
  uint32_t len = sizeof(v1_line) - 1;
  struct sched_thread_snapshot t;
  uint32_t tgid = node->impl;
  if (sched_get_thread_snapshot(node->impl, &t) && t.tgid)
    tgid = t.tgid;
  len += cgroupfs_format_path(tgid, cgroup_line + len, sizeof(cgroup_line) - len - 1);
  cgroup_line[len++] = '\n';

  if (node)
    node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, cgroup_line + offset, size);
  return size;
}

uint32_t procfs_pid_comm_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  char line[18]; // comm (15) + '\n' + slack
  uint32_t len = (uint32_t)strlen(t.comm);
  if (len > sizeof(t.comm) - 1)
    len = sizeof(t.comm) - 1;
  memcpy(line, t.comm, len);
  line[len++] = '\n';

  node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, line + offset, size);
  return size;
}

uint32_t procfs_pid_comm_write(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  (void)offset;
  if (!node || !buffer || size == 0) return 0;
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = (uint32_t)node->impl;
  struct thread *t = sched_get_thread_by_tid(pid);
  if (!t) return 0;
  uint32_t len = size;
  if (len > 15) len = 15;
  memcpy(t->comm, buffer, len);
  while (len > 0 && (t->comm[len - 1] == '\n' || t->comm[len - 1] == '\r')) {
    len--;
  }
  t->comm[len] = '\0';
  return size;
}

// /proc/<pid>/statm — memory in pages
uint32_t procfs_pid_statm_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  char buf[64];

  /* Field 2 (resident) is what WTF::memoryFootprint() reads to decide whether
   * to kill a WebKit web process, so it has to be the real count - see
   * vmm_user_resident_bytes(). */
  uint64_t virt_bytes = 0;
  uint64_t res_bytes = 0;
  sched_get_mem_recent(pid, &virt_bytes, &res_bytes);

  uint64_t vp = virt_bytes / 4096;
  uint64_t rp = res_bytes / 4096;

  int len = snprintf(buf, sizeof(buf),
      "%llu %llu 0 0 0 0 0\n",
      (unsigned long long)vp,
      (unsigned long long)rp);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

// /proc/<pid>/io read
// htop 3.x reads this for I/O accounting. Stub with zeros.
uint32_t procfs_pid_io_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  (void)node;
  const char *io = "rchar: 0\n"
                   "wchar: 0\n"
                   "syscr: 0\n"
                   "syscw: 0\n"
                   "read_bytes: 0\n"
                   "write_bytes: 0\n"
                   "cancelled_write_bytes: 0\n";
  uint32_t len = (uint32_t)strlen(io);
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, io + offset, size);
  return size;
}

// /proc/<pid>/auxv
uint32_t procfs_pid_auxv_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  uint32_t pid = node->impl;
  return (uint32_t)sched_read_thread_auxv(pid, offset, size, buffer);
}

// /proc/<pid>/setgroups (used by bwrap, podman, flatpak, unshare, systemd)
uint32_t procfs_pid_setgroups_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  struct user_namespace *ns = user_namespace_get_by_tid(node->impl);
  bool denied = ns && user_namespace_setgroups_denied(ns);
  user_namespace_put(ns);
  const char *val = denied ? "deny\n" : "allow\n";
  uint32_t len = denied ? 5 : 6;
  if (offset >= len || !buffer) return 0;
  if (size > len - offset) size = len - offset;
  memcpy(buffer, val + offset, size);
  return size;
}

uint32_t procfs_pid_setgroups_write(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  if (offset) return (uint32_t)-22;
  if (!procfs_pid_visible(node->impl)) return (uint32_t)-1;
  struct user_namespace *ns = user_namespace_get_by_tid(node->impl);
  int64_t rc = user_namespace_write_setgroups(ns, sched_get_current(),
                                              (const char *)buffer, size);
  user_namespace_put(ns);
  return (uint32_t)rc;
}

// /proc/<pid>/uid_map and gid_map. A parent or helper process often writes
// these for the target (systemd PrivateUsers=, podman).
uint32_t procfs_pid_id_map_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  bool gid = node->name[0] == 'g';
  const char *val = "         0          0 4294967295\n";
  uint32_t len = 33;
  char text[USER_NS_MAP_TEXT];
  struct user_namespace *ns = user_namespace_get_by_tid(node->impl);
  if (ns) {
    len = user_namespace_map_text(ns, gid, text, sizeof(text));
    val = text;
    user_namespace_put(ns);
  }
  if (offset >= len || !buffer) return 0;
  if (size > len - offset) size = len - offset;
  memcpy(buffer, val + offset, size);
  return size;
}

uint32_t procfs_pid_id_map_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  if (offset) return (uint32_t)-22;
  if (!procfs_pid_visible(node->impl)) return (uint32_t)-1;
  struct user_namespace *ns = user_namespace_get_by_tid(node->impl);
  int64_t rc = user_namespace_write_map(ns, sched_get_current(), node->name[0] == 'g',
                                        (const char *)buffer, size);
  user_namespace_put(ns);
  return (uint32_t)rc;
}

// /proc/<pid>/oom_score and oom_score_adj
static uint32_t procfs_int_read(int value, uint32_t offset, uint32_t size,
                                uint8_t *buffer) {
  char text[16];
  uint32_t len = (uint32_t)snprintf(text, sizeof(text), "%d\n", value);
  if (offset >= len || !buffer) return 0;
  if (size > len - offset) size = len - offset;
  memcpy(buffer, text + offset, size);
  return size;
}

uint32_t procfs_pid_oom_score_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  return procfs_int_read(oom_score(node->impl), offset, size, buffer);
}

uint32_t procfs_pid_oom_score_adj_read(vfs_node_t *node, uint32_t offset,
                                              uint32_t size, uint8_t *buffer) {
  int adj = 0;
  if (!procfs_pid_visible(node->impl) || !oom_score_adj_get(node->impl, &adj))
    return 0;
  return procfs_int_read(adj, offset, size, buffer);
}

uint32_t procfs_pid_oom_score_adj_write(vfs_node_t *node, uint32_t offset,
                                               uint32_t size, uint8_t *buffer) {
  if (offset || !buffer) return (uint32_t)-22;
  if (!procfs_pid_visible(node->impl)) return (uint32_t)-3;
  uint32_t i = 0;
  bool negative = false;
  int value = 0;
  while (i < size && (buffer[i] == ' ' || buffer[i] == '\t')) i++;
  if (i < size && (buffer[i] == '-' || buffer[i] == '+'))
    negative = buffer[i++] == '-';
  uint32_t digits = i;
  while (i < size && buffer[i] >= '0' && buffer[i] <= '9' && value <= 1000)
    value = value * 10 + (buffer[i++] - '0');
  if (i == digits || (i < size && buffer[i] != '\n' && buffer[i] != 0))
    return (uint32_t)-22;
  int rc = oom_score_adj_set(node->impl, negative ? -value : value);
  return rc < 0 ? (uint32_t)rc : size;
}
