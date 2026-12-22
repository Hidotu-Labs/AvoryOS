#include "procfs_internal.h"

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

// /proc/<pid>/stat
static bool procfs_pid_visible(uint32_t pid) {
  return pid_namespace_visible(sched_get_current(), pid) != 0;
}
static bool procfs_pid_ptrace_access(uint32_t pid) {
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

uint32_t procfs_pid_stat_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

  char buf[512];
  uint64_t user_jiffies = t.runtime_user_ms / 10;
  uint64_t system_jiffies = t.runtime_system_ms / 10;
  uint64_t start_ticks = t.start_time_ms / 10;
  if (start_ticks == 0)
    start_ticks = 1;

  // Fields:
  // 1:pid 2:(comm) 3:state 4:ppid 5:pgrp 6:session 7:tty 8:tpgid 9:flags
  // 10..13:flt 14:utime 15:stime 16:cutime 17:cstime 18:pri 19:nice 20:threads 21:itreal 22:starttime
  // 23..38: 16 zeroes
  // 39:processor 40..52: 13 zeroes
  int len = snprintf(buf, sizeof(buf),
      "%u (%s) %c %u %u %u 0 0 %u %llu 0 %llu 0 %llu %llu "
      "0 0 20 0 1 0 %llu "
      "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 %u "
      "0 0 0 0 0 0 0 0 0 0 0 0 0\n",
      pid_namespace_visible(sched_get_current(), pid),
      t.comm[0] ? t.comm : "unknown",
      t.job_stop_signal ? 'T' : thread_state_char(t.state),
      pid_namespace_visible(sched_get_current(), t.parent_tid),
      pid_namespace_visible(sched_get_current(), t.pgid),
      pid_namespace_visible(sched_get_current(), t.sid ? t.sid : t.pgid),
      t.is_kthread ? 0x00200000u /* PF_KTHREAD */ : 0u,
      (unsigned long long)(t.nr_faults - t.maj_flt),
      (unsigned long long)t.maj_flt,
      (unsigned long long)user_jiffies,
      (unsigned long long)system_jiffies,
      (unsigned long long)start_ticks,
      t.cpu_index);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

/* /proc/<pid>/task/<tid>/pollhist - the thread's last poll/ppoll waits,
 * oldest first: how long it was awake before the wait, how long it really
 * slept, the timeout it asked for, and which fd ended the wait (-1 =
 * timeout). An event loop that wakes late shows slept_us close to its
 * timeout with wake_fd -1; one woken on time shows the fd that fired. */
static uint32_t procfs_pid_pollhist_read(vfs_node_t *node, uint32_t offset,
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
  sched_get_mem_snapshot(pid, &virt_bytes, &res_bytes);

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
      pid_namespace_visible(sched_get_current(), t.parent_tid),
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

/*
 * /proc/<pid>/cmdline - the argv blob captured at exec, arguments NUL separated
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

  size_t total = sched_thread_cmdline_size(pid);
  if (total > 0) {
    node->length = (uint32_t)total;
    return (uint32_t)sched_read_thread_cmdline(pid, offset, size, buffer);
  }

  struct sched_thread_snapshot t;
  if (!sched_get_thread_snapshot(pid, &t))
    return 0;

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
  sched_get_mem_snapshot(pid, &virt_bytes, &res_bytes);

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

/* Only a process's own user-namespace mappings can be written, so these files
 * act on the calling thread. Other pids read as the initial namespace. */
static bool procfs_pid_is_self(uint32_t pid) {
  struct thread *current = sched_get_current();
  if (!current) return false;
  uint32_t self_tgid = current->tgid ? current->tgid : current->tid;
  return pid == self_tgid || pid == current->tid;
}

// /proc/<pid>/setgroups (used by bwrap, podman, flatpak, unshare)
uint32_t procfs_pid_setgroups_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  bool denied = procfs_pid_is_self(node->impl) &&
                user_namespace_setgroups_denied(sched_get_current());
  const char *val = denied ? "deny\n" : "allow\n";
  uint32_t len = denied ? 5 : 6;
  if (offset >= len || !buffer) return 0;
  if (offset + size > len) size = len - offset;
  memcpy(buffer, val + offset, size);
  return size;
}

uint32_t procfs_pid_setgroups_write(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  (void)offset;
  if (!procfs_pid_is_self(node->impl)) return 0;
  int64_t rc = user_namespace_write_setgroups(sched_get_current(), (const char *)buffer, size);
  return rc < 0 ? 0 : size;
}

// /proc/<pid>/uid_map and gid_map (used by bwrap, podman, flatpak)
uint32_t procfs_pid_id_map_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  bool gid = node->name[0] == 'g';
  const char *val = "         0          0 4294967295\n";
  uint32_t len = 34;
  char text[USER_NS_MAP_TEXT];
  struct thread *current = sched_get_current();
  if (procfs_pid_is_self(node->impl) && current && current->user_ns) {
    len = user_namespace_map_text(current, gid, text, sizeof(text));
    val = text;
  }
  if (offset >= len || !buffer) return 0;
  if (offset + size > len) size = len - offset;
  memcpy(buffer, val + offset, size);
  return size;
}

uint32_t procfs_pid_id_map_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  (void)offset;
  if (!procfs_pid_is_self(node->impl)) return 0;
  bool gid = node->name[0] == 'g';
  int64_t rc = user_namespace_write_map(sched_get_current(), gid, (const char *)buffer, size);
  return rc < 0 ? 0 : size;
}

// /proc/<pid>/oom_score_adj
uint32_t procfs_pid_oom_score_adj_read(vfs_node_t *node, uint32_t offset,
                                              uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  (void)node;
  const char *val = "0\n";
  uint32_t len = 2;
  if (offset >= len || !buffer) return 0;
  if (offset + size > len) size = len - offset;
  memcpy(buffer, val + offset, size);
  return size;
}

uint32_t procfs_pid_oom_score_adj_write(vfs_node_t *node, uint32_t offset,
                                               uint32_t size, uint8_t *buffer) {
  (void)node; (void)offset; (void)buffer;
  return size;
}

// Helper to recursively collect VMAs in address order into a flat array
static void procfs_vma_collect(struct vma *node, struct vma **arr, int *count, int max_count) {
  if (!node || *count >= max_count)
    return;
  procfs_vma_collect(node->left, arr, count, max_count);
  if (*count < max_count) {
    arr[*count] = node;
    (*count)++;
  }
  procfs_vma_collect(node->right, arr, count, max_count);
}

/* A VMA remembers the descriptor number it was mapped through, but ld.so closes
 * that descriptor right after mmap() and the number is soon reused by an
 * unrelated file. Naming the mapping from the current fd table then reports the
 * wrong file: libffi parses /proc/self/maps to find the file backing its
 * trampoline code and was handed the Minecraft jar, then mapped jar bytes as
 * executable code. Only trust the fd while it still refers to the mapped node;
 * otherwise rebuild the path from the node's own parent chain. */
static bool maps_fd_still_maps(struct thread *t, int fd, void *file_node) {
  bool same = false;
  if (!t->files || !file_node || fd < 0)
    return false;
  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd < t->files->capacity)
    same = (void *)t->files->fds[fd] == file_node;
  spinlock_release(&t->files->lock);
  return same;
}

static bool maps_node_path(vfs_node_t *node, char *out, size_t cap) {
  if (node->view_backing)
    return vfs_namespace_node_path(node, out, cap);

  size_t start = cap - 1;
  out[start] = '\0';
  vfs_node_ref(node);
  for (unsigned depth = 0; node && depth < 32; depth++) {
    size_t len = strlen(node->name);
    if (len && !(len == 1 && node->name[0] == '/')) {
      if (len >= start)
        break;
      start -= len;
      memcpy(out + start, node->name, len);
      out[--start] = '/';
    }
    vfs_node_t *parent = vfs_node_parent_ref(node);
    vfs_close(node);
    node = parent;
  }
  if (node || start == cap - 1) {
    vfs_close(node);
    out[0] = '\0';
    return false;
  }
  memmove(out, out + start, cap - start);
  return true;
}

// /proc/<pid>/maps
uint32_t procfs_pid_maps_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct thread *t = sched_get_thread_by_tid(pid);
  if (!t || !t->mm)
    return 0;

  spinlock_acquire(&t->mm->lock);

  int vma_count = t->mm->vmas.count;
  if (vma_count <= 0) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  // Allocate an array of vma pointers to snapshot the tree under lock
  int max_vmas = vma_count + 16;
  struct vma **vma_ptrs = kmalloc(sizeof(struct vma *) * max_vmas);
  if (!vma_ptrs) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  int collected = 0;
  procfs_vma_collect(t->mm->vmas.root, vma_ptrs, &collected, max_vmas);

  // Allocate snapshot entries so we can release t->mm->lock quickly
  struct vma_snap {
    uint64_t start;
    uint64_t end;
    uint64_t prot;
    uint64_t flags;
    uint64_t offset;
    int fd;
    void *file_node;
    uint32_t inode;
  };

  struct vma_snap *snaps = kmalloc(sizeof(struct vma_snap) * collected);
  if (!snaps) {
    kfree(vma_ptrs);
    spinlock_release(&t->mm->lock);
    return 0;
  }

  for (int i = 0; i < collected; i++) {
    struct vma *v = vma_ptrs[i];
    snaps[i].start = v->start;
    snaps[i].end = v->end;
    snaps[i].prot = v->prot;
    snaps[i].flags = v->flags;
    snaps[i].offset = v->offset;
    snaps[i].fd = v->fd;
    snaps[i].file_node = v->file_node;
    if (v->file_node && vfs_node_is_alive((vfs_node_t *)v->file_node)) {
      vfs_node_ref((vfs_node_t *)v->file_node);
      snaps[i].inode = ((vfs_node_t *)v->file_node)->inode;
    } else {
      snaps[i].file_node = NULL;
      snaps[i].inode = 0;
    }
  }

  uint64_t brk_base = t->mm->brk_base;
  uint64_t brk_current = t->mm->brk_current;

  kfree(vma_ptrs);
  spinlock_release(&t->mm->lock);

  // Now format each line into a dynamically sized buffer
  // Typical line length is ~80-120 bytes. Let's allocate 256 bytes per VMA.
  size_t buf_cap = (size_t)collected * 256 + 256;
  char *buf = kmalloc(buf_cap);
  if (!buf) {
    for (int i = 0; i < collected; i++)
      vfs_close((vfs_node_t *)snaps[i].file_node);
    kfree(snaps);
    return 0;
  }

  size_t pos = 0;
  for (int i = 0; i < collected; i++) {
    struct vma_snap *s = &snaps[i];

    char perms[5];
    perms[0] = (s->prot & 0x1) ? 'r' : '-';
    perms[1] = (s->prot & 0x2) ? 'w' : '-';
    perms[2] = (s->prot & 0x4) ? 'x' : '-';
    perms[3] = (s->flags & MAP_SHARED) ? 's' : 'p';
    perms[4] = '\0';

    char path_buf[256];
    path_buf[0] = '\0';

    if (s->flags & MAP_GROWSDOWN) {
      strcpy(path_buf, "[stack]");
    } else if (brk_base && s->start >= brk_base && s->end <= brk_current) {
      strcpy(path_buf, "[heap]");
    } else if (s->start == VDSO_USER_BASE) {
      strcpy(path_buf, "[vdso]");
    } else if (s->flags & MAP_SYSV_SHM) {
      snprintf(path_buf, sizeof(path_buf), "/SYSV%08x (deleted)", (unsigned)s->offset);
    } else if (s->fd >= 0) {
      if (!maps_fd_still_maps(t, s->fd, s->file_node) ||
          !sched_get_fd_path_snapshot(pid, (uint32_t)s->fd, path_buf, sizeof(path_buf))) {
        path_buf[0] = '\0';
        if (s->file_node && vfs_node_is_alive((vfs_node_t *)s->file_node))
          maps_node_path((vfs_node_t *)s->file_node, path_buf, sizeof(path_buf));
      }
    } else if (s->file_node && vfs_node_is_alive((vfs_node_t *)s->file_node)) {
      maps_node_path((vfs_node_t *)s->file_node, path_buf, sizeof(path_buf));
    }

    // Format line: address perms offset dev inode pathname\n
    // e.g., 00400000-00452000 r-xp 00000000 08:02 173521 /usr/bin/foo
    int written;
    if (path_buf[0]) {
      written = snprintf(buf + pos, buf_cap - pos,
                         "%08lx-%08lx %s %08lx 00:00 %u %s\n",
                         (unsigned long)s->start, (unsigned long)s->end,
                         perms, (unsigned long)s->offset,
                         s->inode, path_buf);
    } else {
      written = snprintf(buf + pos, buf_cap - pos,
                         "%08lx-%08lx %s %08lx 00:00 %u\n",
                         (unsigned long)s->start, (unsigned long)s->end,
                         perms, (unsigned long)s->offset,
                         s->inode);
    }

    if (written > 0 && pos + (size_t)written < buf_cap) {
      pos += (size_t)written;
    } else {
      break;
    }
  }

  for (int i = 0; i < collected; i++)
    vfs_close((vfs_node_t *)snaps[i].file_node);
  kfree(snaps);

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }

  uint32_t to_copy = (uint32_t)pos - offset;
  if (to_copy > size)
    to_copy = size;

  memcpy(buffer, buf + offset, to_copy);
  kfree(buf);
  return to_copy;
}

// /proc/<pid>/numa_maps
uint32_t procfs_pid_numa_maps_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct thread *t = sched_get_thread_by_tid(pid);
  if (!t || !t->mm)
    return 0;

  spinlock_acquire(&t->mm->lock);
  int vma_count = t->mm->vmas.count;
  if (vma_count <= 0) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  int max_vmas = vma_count + 16;
  struct vma **vma_ptrs = kmalloc(sizeof(struct vma *) * max_vmas);
  if (!vma_ptrs) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  int collected = 0;
  procfs_vma_collect(t->mm->vmas.root, vma_ptrs, &collected, max_vmas);

  struct numa_vma_snap {
    uint64_t start;
    uint64_t end;
    int policy;
    uint64_t nodemask;
    bool is_anon;
  };

  struct numa_vma_snap *snaps = kmalloc(sizeof(struct numa_vma_snap) * collected);
  if (!snaps) {
    kfree(vma_ptrs);
    spinlock_release(&t->mm->lock);
    return 0;
  }

  for (int i = 0; i < collected; i++) {
    struct vma *v = vma_ptrs[i];
    snaps[i].start = v->start;
    snaps[i].end = v->end;
    snaps[i].policy = v->numa_policy;
    snaps[i].nodemask = v->numa_nodemask;
    snaps[i].is_anon = (v->file_node == NULL);
  }
  uint64_t cr3 = (t->cr3 != 0) ? t->cr3 : (uint64_t)vmm_get_active_pml4();
  kfree(vma_ptrs);
  spinlock_release(&t->mm->lock);

  size_t buf_cap = 65536;
  char *buf = kmalloc(buf_cap);
  if (!buf) {
    kfree(snaps);
    return 0;
  }

  size_t pos = 0;
  uint32_t ncount = numa_node_count();

  for (int i = 0; i < collected && pos + 256 < buf_cap; i++) {
    uint32_t node_pages[MAX_NUMA_NODES] = {0};
    uint32_t anon_pages = 0;

    for (uint64_t va = snaps[i].start; va < snaps[i].end; va += PAGE_SIZE) {
      uint64_t *pte_ptr = vmm_get_pte_ptr((uint64_t *)cr3, va);
      if (pte_ptr && (*pte_ptr & PAGE_FLAG_PRESENT)) {
        uint64_t phys = *pte_ptr & PAGE_MASK;
        int nd = numa_phys_to_node(phys);
        if (nd >= 0 && nd < MAX_NUMA_NODES) {
          node_pages[nd]++;
        }
        if (snaps[i].is_anon)
          anon_pages++;
      }
    }

    const char *pstr = "default";
    if (snaps[i].policy == MPOL_BIND) pstr = "bind";
    else if (snaps[i].policy == MPOL_PREFERRED) pstr = "prefer";
    else if (snaps[i].policy == MPOL_INTERLEAVE) pstr = "interleave";

    int w = snprintf(buf + pos, buf_cap - pos, "%lx %s", (unsigned long)snaps[i].start, pstr);
    if (w > 0) pos += (size_t)w;

    if (snaps[i].is_anon) {
      w = snprintf(buf + pos, buf_cap - pos, " anon=%u dirty=%u", anon_pages, anon_pages);
      if (w > 0) pos += (size_t)w;
    }

    for (uint32_t n = 0; n < ncount && n < MAX_NUMA_NODES; n++) {
      w = snprintf(buf + pos, buf_cap - pos, " N%u=%u", n, node_pages[n]);
      if (w > 0) pos += (size_t)w;
    }

    w = snprintf(buf + pos, buf_cap - pos, " kernelpagesize_kB=4\n");
    if (w > 0) pos += (size_t)w;
  }

  kfree(snaps);

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }

  uint32_t to_copy = (uint32_t)pos - offset;
  if (to_copy > size)
    to_copy = size;

  memcpy(buffer, buf + offset, to_copy);
  kfree(buf);
  return to_copy;
}

// /proc/<pid>/fd/ support

static int procfs_pid_fd_link_readlink(vfs_node_t *node, char *buf,
                                       uint32_t size) {
  if (!procfs_pid_ptrace_access((uint32_t)node->inode)) return -13;
  uint32_t pid = (uint32_t)node->inode;
  uint32_t fd = node->impl;

  char path[256];
  if (!sched_get_fd_path_snapshot(pid, fd, path, sizeof(path)))
    return -2; // ENOENT

  uint32_t len = (uint32_t)strlen(path);
  if (len > size)
    len = size;
  memcpy(buf, path, len);
  return (int)len;
}

static vfs_node_t *procfs_pid_fd_link_get_link(vfs_node_t *node) {
  return sched_get_fd_node_snapshot((uint32_t)node->inode, node->impl, false);
}

/* The same read permission as readlink suffices for socket inode metadata.
 * Following a magic link for open keeps the stricter descriptor check. */
vfs_node_t *procfs_socket_fd_stat_target(vfs_node_t *link) {
  link = vfs_backing_node(link);
  if (!link || link->readlink != procfs_pid_fd_link_readlink ||
      !procfs_pid_ptrace_access((uint32_t)link->inode))
    return NULL;
  return sched_get_fd_node_snapshot((uint32_t)link->inode, link->impl, true);
}

vfs_node_t *procfs_pid_fd_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  uint32_t fd = str_to_pid(name);
  if (fd == 0 && name[0] != '0')
    return NULL;

  char ignored[1];
  if (!sched_get_fd_path_snapshot(pid, fd, ignored, sizeof(ignored)))
    return NULL;

  vfs_node_t *link = kmalloc(sizeof(vfs_node_t));
  if (!link)
    return NULL;
  procfs_node_init(link);
  strcpy(link->name, name);
  link->flags = FS_SYMLINK;
  link->mask = 0777;
  link->inode = pid;
  link->impl = fd;
  link->readlink = procfs_pid_fd_link_readlink;
  link->get_link = procfs_pid_fd_link_get_link;
  return link;
}

struct dirent *procfs_pid_fd_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }

  uint32_t fd;
  if (!sched_get_nth_open_fd(pid, index - 2, &fd))
    return NULL;
  snprintf(d->name, sizeof(d->name), "%u", fd);
  d->ino = (pid << 16) | fd;
  d->d_type = DT_LNK; // /proc/<pid>/fd/N entries are symlinks
  return d;
}

// /proc/<pid>/fdinfo/ support
// Polkit/pkexec and systemd inspect /proc/<pid>/fdinfo/<fd> to resolve
// process metadata (specifically "Pid:\t<pid>\n" for pidfds).

static uint32_t procfs_pid_fdinfo_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access((uint32_t)node->inode)) return 0;
  uint32_t pid = (uint32_t)node->inode;
  uint32_t fd = node->impl;

  uint64_t file_offset = 0;
  uint32_t flags = 0;
  uint32_t ino = fd;
  bool is_pidfd = false;
  uint32_t target_pid = 0;

  if (!sched_get_fd_info_snapshot(pid, fd, &file_offset, &flags, &ino,
                                  &is_pidfd, &target_pid))
    return 0;

  char out[256];
  int pos = 0;
  if (is_pidfd) {
    pos = snprintf(out, sizeof(out),
                   "pos:\t%llu\nflags:\t0%o\nmnt_id:\t9\nino:\t%u\nPid:\t%u\nNSpid:\t%u\n",
                   (unsigned long long)file_offset, flags, ino, pid_namespace_visible(sched_get_current(), target_pid), pid_namespace_visible(sched_get_current(), target_pid));
  } else {
    pos = snprintf(out, sizeof(out),
                   "pos:\t%llu\nflags:\t0%o\nmnt_id:\t9\nino:\t%u\n",
                   (unsigned long long)file_offset, flags, ino);
  }

  if (pos < 0) return 0;
  uint32_t len = (uint32_t)pos;
  if (offset >= len) return 0;
  if (offset + size > len) size = len - offset;
  memcpy(buffer, out + offset, size);
  return size;
}

vfs_node_t *procfs_pid_fdinfo_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  uint32_t fd = str_to_pid(name);
  if (fd == 0 && name[0] != '0')
    return NULL;

  uint64_t ignored_pos = 0;
  if (!sched_get_fd_info_snapshot(pid, fd, &ignored_pos, NULL, NULL, NULL, NULL))
    return NULL;

  vfs_node_t *finfo = kmalloc(sizeof(vfs_node_t));
  if (!finfo)
    return NULL;
  procfs_node_init(finfo);
  strcpy(finfo->name, name);
  finfo->flags = FS_FILE;
  finfo->mask = 0444;
  finfo->inode = pid;
  finfo->impl = fd;
  finfo->length = 128;
  finfo->read = procfs_pid_fdinfo_read;
  return finfo;
}

struct dirent *procfs_pid_fdinfo_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }

  uint32_t fd;
  if (!sched_get_nth_open_fd(pid, index - 2, &fd))
    return NULL;
  snprintf(d->name, sizeof(d->name), "%u", fd);
  d->ino = (pid << 16) | fd;
  d->d_type = DT_REG;
  return d;
}

// /proc/<pid>/ns/ support
//
// bwrap (and with it WebKitGTK's sandbox setup) opens /proc/<pid>/ns as a
// directory and fstatat()s the entries to read namespace IDs before it starts
// a sandbox; container runtimes do the same. UTS identity follows the task;
// other namespaces still have a single initial instance and cannot be cloned.
// The files have to exist and carry a stable inode number,
// because that number is how namespace identity is compared.  The entries are
// regular files rather than Linux's magic symlinks: the stat must succeed, and
// there is no meaningful target path to follow.
static const struct {
  const char *name;
  uint32_t inode;
} procfs_ns_entries[] = {
    {"cgroup", NS_INIT_INO_CGROUP}, {"ipc", NS_INIT_INO_IPC},
    {"mnt", 0x4E530003},            {"net", 0x4E530004},
    {"pid", NS_INIT_INO_PID},       {"time", NS_INIT_INO_TIME},
    {"user", NS_INIT_INO_USER},     {"uts", NS_INIT_INO_UTS},
};

#define PROCFS_NS_ENTRY_COUNT \
  (sizeof(procfs_ns_entries) / sizeof(procfs_ns_entries[0]))

static uint32_t procfs_pid_ns_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  uint32_t idx = node->impl;
  if (idx >= PROCFS_NS_ENTRY_COUNT || !buffer)
    return 0;

  char text[48];
  int len = snprintf(text, sizeof(text), "%s:[%u]",
                     procfs_ns_entries[idx].name, node->inode);
  if (len <= 0)
    return 0;

  uint32_t total = (uint32_t)len;
  if (offset >= total)
    return 0;
  uint32_t n = total - offset;
  if (n > size)
    n = size;
  memcpy(buffer, text + offset, n);
  return n;
}

vfs_node_t *procfs_pid_ns_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_visible(node->impl)) return NULL;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  for (uint32_t i = 0; i < PROCFS_NS_ENTRY_COUNT; i++) {
    if (strcmp(name, procfs_ns_entries[i].name) != 0)
      continue;

    vfs_node_t *entry = kmalloc(sizeof(vfs_node_t));
    if (!entry)
      return NULL;
    procfs_node_init(entry);
    strncpy(entry->name, name, sizeof(entry->name) - 1);
    entry->flags = FS_FILE;
    entry->mask = 0444;
    entry->inode = procfs_ns_entries[i].inode;
    if (strcmp(name, "uts") == 0 || strcmp(name, "ipc") == 0 || strcmp(name, "pid") == 0 || strcmp(name, "net") == 0 || strcmp(name, "mnt") == 0) {
      struct sched_thread_snapshot snapshot;
      if (!sched_get_thread_snapshot(node->impl, &snapshot)) {
        vfs_close(entry);
        return NULL;
      }
      entry->inode = strcmp(name, "uts") == 0 ? snapshot.uts_namespace_id :
                     strcmp(name, "ipc") == 0 ? snapshot.ipc_namespace_id : strcmp(name, "pid") == 0 ? snapshot.pid_namespace_id : strcmp(name, "net") == 0 ? snapshot.net_namespace_id : snapshot.mount_namespace_id;
    }
    entry->impl = i;
    entry->length = 32;
    entry->read = procfs_pid_ns_read;
    return entry;
  }
  return NULL;
}

struct dirent *procfs_pid_ns_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_visible(node->impl)) return NULL;
  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }

  uint32_t i = index - 2;
  if (i >= PROCFS_NS_ENTRY_COUNT)
    return NULL;
  strncpy(d->name, procfs_ns_entries[i].name, sizeof(d->name) - 1);
  d->ino = procfs_ns_entries[i].inode;
  if (strcmp(procfs_ns_entries[i].name, "uts") == 0 ||
      strcmp(procfs_ns_entries[i].name, "ipc") == 0 || strcmp(procfs_ns_entries[i].name, "pid") == 0 || strcmp(procfs_ns_entries[i].name, "net") == 0 || strcmp(procfs_ns_entries[i].name, "mnt") == 0) {
    struct sched_thread_snapshot snapshot;
    if (!sched_get_thread_snapshot(node->impl, &snapshot)) return NULL;
    d->ino = strcmp(procfs_ns_entries[i].name, "uts") == 0 ? snapshot.uts_namespace_id :
             strcmp(procfs_ns_entries[i].name, "ipc") == 0 ? snapshot.ipc_namespace_id : strcmp(procfs_ns_entries[i].name, "pid") == 0 ? snapshot.pid_namespace_id : strcmp(procfs_ns_entries[i].name, "net") == 0 ? snapshot.net_namespace_id : snapshot.mount_namespace_id;
  }
  d->d_type = DT_REG;
  return d;
}

// Synthesise a /proc/<pid>/ directory node on demand

typedef struct procfs_pid_cache_entry {
  uint32_t pid;
  vfs_node_t *dir;
  struct procfs_pid_cache_entry *next;
} procfs_pid_cache_entry_t;

static procfs_pid_cache_entry_t *procfs_pid_cache;
static spinlock_t procfs_pid_cache_lock = SPINLOCK_INIT;

/* Linux owns the writable /proc/<pid> files (comm, setgroups, uid_map,
 * gid_map) by the task's effective ids, so a non-root process can write its
 * own. The pid dir is cached across exec and setuid transitions, so refresh
 * the owner on each lookup. Each write handler accepts only the calling
 * thread's own pid, so the owner does not widen access. */
static void procfs_pid_owner_refresh(vfs_node_t *node, uint32_t pid) {
  struct sched_thread_snapshot snap;
  if (!sched_get_thread_snapshot(pid, &snap)) return;
  node->uid = snap.euid;
  node->gid = snap.egid;
}

/* Dynamic PID trees own one reference to every contained node. Unlike the
 * normal persistent ramfs nodes, lookups need a separate caller reference. */
static vfs_node_t *procfs_pid_ramfs_finddir(vfs_node_t *node, char *name) {
  if (!node || !procfs_pid_visible(node->impl)) return NULL;
  if (!node || !node->device)
    return NULL;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
  for (child_node_t *child = dir->children; child; child = child->next) {
    if (strcmp(child->node->name, name) == 0) {
      if (strcmp(name, "comm") == 0 || strcmp(name, "setgroups") == 0 ||
          strcmp(name, "uid_map") == 0 || strcmp(name, "gid_map") == 0)
        procfs_pid_owner_refresh(child->node, node->impl);
      vfs_open(child->node);
      return child->node;
    }
  }
  return NULL;
}

static void procfs_pid_dir_close(vfs_node_t *node) {
  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
  if (!dir)
    return;

  node->device = NULL;
  child_node_t *child = dir->children;
  while (child) {
    child_node_t *next = child->next;
    vfs_close(child->node);
    kfree(child);
    child = next;
  }
  vfs_dirindex_destroy(dir);
  kfree(dir);
}

int procfs_pid_exe_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!procfs_pid_visible(node->impl)) return -2;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return -2; // ENOENT
  const char *target = snapshot.exe_path[0] ? snapshot.exe_path : "/init";
  uint32_t len = (uint32_t)strlen(target);
  if (len > size)
    len = size;
  memcpy(buf, target, len);
  return (int)len;
}

int procfs_pid_cwd_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!procfs_pid_visible(node->impl)) return -2;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return -2; // ENOENT
  const char *target = snapshot.cwd_path[0] ? snapshot.cwd_path : "/";
  uint32_t len = (uint32_t)strlen(target);
  if (len > size)
    len = size;
  memcpy(buf, target, len);
  return (int)len;
}

// root symlink — /proc/<pid>/root. AvoryOS has a single global root
// (chroot confinement is unimplemented and returns EPERM), so the target
// is always "/". Needed by pipewire (peer-root checks via /proc/<pid>/root),
// containers, and anything resolving fds across processes.
int procfs_pid_root_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!procfs_pid_visible(node->impl)) return -2;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return -2; // ENOENT
  if (size < 1)
    return 0;
  buf[0] = '/';
  return 1;
}

extern void epoll_notify_event(struct vfs_node *node, uint32_t events);

struct procfs_mountinfo_file {
  struct list_head link;
  vfs_node_t *node;
  uint64_t generation;
};

static spinlock_t procfs_mountinfo_lock = SPINLOCK_INIT;
static struct list_head procfs_mountinfo_files = {
    .next = &procfs_mountinfo_files,
    .prev = &procfs_mountinfo_files,
};

static int procfs_pid_mountinfo_poll(vfs_node_t *node, int events) {
  struct procfs_mountinfo_file *file = node->device;
  uint64_t seen = __atomic_load_n(&file->generation, __ATOMIC_RELAXED);
  uint64_t generation = vfs_get_mount_generation();
  int revents = POLLIN;

  /* Acknowledge on poll: GLib monitors this fd and reads the table through
   * separate opens. Leaving the event asserted makes its main loop spin. */
  if (seen != generation &&
      __atomic_compare_exchange_n(&file->generation, &seen, generation, false,
                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    revents |= POLLPRI | POLLERR;
  return revents & (events | POLLERR);
}

static void procfs_pid_mountinfo_close(vfs_node_t *node) {
  struct procfs_mountinfo_file *file = node->device;
  spinlock_acquire(&procfs_mountinfo_lock);
  list_del(&file->link);
  spinlock_release(&procfs_mountinfo_lock);
  kfree(file);
}

vfs_node_t *procfs_pid_mountinfo_open(vfs_node_t *metadata) {
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node)
    return NULL;
  struct procfs_mountinfo_file *file = kmalloc(sizeof(*file));
  if (!file) {
    kfree(node);
    return NULL;
  }

  procfs_node_init(node);
  strcpy(node->name, metadata->name);
  node->flags = FS_FILE | FS_POLL_NOTIFY_EDGES;
  node->mask = metadata->mask;
  node->uid = metadata->uid;
  node->gid = metadata->gid;
  node->inode = metadata->inode;
  node->impl = metadata->impl;
  node->length = metadata->length;
  node->read = metadata->read;
  node->poll = procfs_pid_mountinfo_poll;
  node->close = procfs_pid_mountinfo_close;
  node->device = file;
  file->node = node;

  spinlock_acquire(&procfs_mountinfo_lock);
  file->generation = vfs_get_mount_generation();
  list_add_tail(&file->link, &procfs_mountinfo_files);
  spinlock_release(&procfs_mountinfo_lock);
  return node;
}

void procfs_notify_mountinfo(void) {
  spinlock_acquire(&procfs_mountinfo_lock);
  struct list_head *pos;
  list_for_each(pos, &procfs_mountinfo_files) {
    struct procfs_mountinfo_file *file =
        list_entry(pos, struct procfs_mountinfo_file, link);
    epoll_notify_event(file->node, POLLPRI | POLLERR);
  }
  spinlock_release(&procfs_mountinfo_lock);
}

/* /proc/<pid>/mountinfo — libmount's kernel monitor opens _PATH_PROC_MOUNTINFO
 * (/proc/self/mountinfo). Without it open() fails with ENOENT and every KDE
 * Solid / systemsettings mount query takes untested error paths. Emit minimal
 * mountinfo-format lines from the same table as /proc/mounts. */
uint32_t procfs_pid_mountinfo_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  int count;
  vfs_mount_info_t *mounts = procfs_mount_snapshot(node->impl, &count);
  if (!mounts)
    return 0;
  const size_t cap = procfs_mount_buffer_size(count);
  char *buf = kmalloc_fallback(cap);
  if (!buf) {
    kfree(mounts);
    return 0;
  }
  size_t pos = 0;

  for (int i = 0; i < count && pos < cap - 256; i++) {
    const char *mnt = mounts[i].mountpoint[0] ? mounts[i].mountpoint : "/";
    const char *rawdev = mounts[i].dev_name[0] ? mounts[i].dev_name : "none";
    const char *fst = mounts[i].fs_type[0] ? mounts[i].fs_type : "auto";
    const char *root = "/";
    /* Source must be the /dev/ path UDisks advertises ("/dev/nvme0n1p1"),
     * not the bare kernel name, or Solid's libmount string match
     * (mnt_fs_get_srcpath == Device) fails and the volume gets no
     * MountPoints. Devno must be the real block major:minor for the same
     * reason; pseudo filesystems keep 0:N like Linux. */
    char srcbuf[80];
    const char *dev = procfs_mount_src(rawdev, srcbuf, sizeof(srcbuf));
    uint32_t major = 0, minor = mounts[i].anonymous_minor;
    if (!minor) minor = (uint32_t)(i + 1);
    struct block_device *bd = NULL;
    if (rawdev[0] != '/' && strcmp(rawdev, "none") != 0)
      bd = block_get_by_name(rawdev);
    if (bd) {
      /* procfs_mount_src already rewrote dev to /dev/<name> when bd exists. */
      major = bd->linux_major;
      minor = bd->linux_minor;
      block_put(bd);
    }
    /* id parent major:minor root mountpoint opts optional - fstype src super */
    char options[80]; procfs_mount_options(mounts[i].flags, options);
    int w = snprintf(buf + pos, cap - pos,
        "%llu %llu %u:%u %s %s %s - %s %s %s%s\n",
        (unsigned long long)mounts[i].mount_id,
        (unsigned long long)mounts[i].parent_id, major, minor, root, mnt, options, fst, dev,
        mounts[i].flags & 1 ? "ro" : "rw", mounts[i].fs_opts);
    if (w < 0 || (size_t)w >= cap - pos)
      break;
    pos += (size_t)w;
  }

  if (count == 0 && pos < cap - 128) {
    int w = snprintf(buf + pos, cap - pos,
                     "1 1 0:1 / / rw,relatime - ext4 none rw\n");
    if (w > 0 && (size_t)w < cap - pos)
      pos += (size_t)w;
  }

  kfree(mounts);
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)pos)
    size = (uint32_t)pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

/* /proc/<pid>/mountstats — Linux exposes this alongside mountinfo; tools
 * that poll per-mount I/O (nfsiostat-style monitors, some Qt storage
 * probes) open it unconditionally and fall into error paths on ENOENT.
 * Emit the standard "device ... mounted on ... with fstype ..." line per
 * mount so parsers see a Linux-shaped file. Usage numbers come from
 * statfs; this file stays strictly compatible. */
uint32_t procfs_pid_mountstats_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  int count;
  vfs_mount_info_t *mounts = procfs_mount_snapshot(node->impl, &count);
  if (!mounts)
    return 0;
  const size_t cap = procfs_mount_buffer_size(count);
  char *buf = kmalloc_fallback(cap);
  if (!buf) {
    kfree(mounts);
    return 0;
  }
  size_t pos = 0;

  for (int i = 0; i < count && pos < cap - 256; i++) {
    const char *mnt = mounts[i].mountpoint[0] ? mounts[i].mountpoint : "/";
    const char *fst = mounts[i].fs_type[0] ? mounts[i].fs_type : "auto";
    const char *rawsrc =
        mounts[i].dev_name[0] ? mounts[i].dev_name : "none";
    char srcbuf[80];
    const char *src = procfs_mount_src(rawsrc, srcbuf, sizeof(srcbuf));
    int w = snprintf(buf + pos, cap - pos,
        "device %s mounted on %s with fstype %s\n",
        src, mnt, fst);
    if (w < 0 || (size_t)w >= cap - pos)
      break;
    pos += (size_t)w;
  }

  if (count == 0 && pos < cap - 64) {
    int w = snprintf(buf + pos, cap - pos,
                     "device none mounted on / with fstype ext4\n");
    if (w > 0 && (size_t)w < cap - pos)
      pos += (size_t)w;
  }

  kfree(mounts);
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)pos)
    size = (uint32_t)pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

int procfs_thread_self_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  (void)node;
  struct thread *t = sched_get_current();
  if (!t)
    return -1;
  char link_str[32];
  uint32_t tgid = pid_namespace_visible(t, t->tgid ? t->tgid : t->tid);
  snprintf(link_str, sizeof(link_str), "%u/task/%u", tgid, pid_namespace_tid(t, t));
  uint32_t len = (uint32_t)strlen(link_str);
  if (len > size)
    len = size;
  memcpy(buf, link_str, len);
  return (int)len;
}

void procfs_make_pid_ramfs_ephemeral(vfs_node_t *dir) {
  /* ramfs_mount_on() defaults to persistent nodes. The proc cache owns these
   * instead, while open paths/FDs may keep them alive past cache removal. */
  dir->flags &= ~FS_PERSISTENT;
  dir->finddir = procfs_pid_ramfs_finddir;
  dir->close = procfs_pid_dir_close;
}

/* Linux's task directory has two base links plus one per live thread.
 * Chromium uses this count to check that sandbox setup is single-threaded.
 * Both lookup and readdir must stay live even through an already-open fd. */
uint32_t procfs_task_nlink(vfs_node_t *node) {
  return 2 + sched_get_group_threads(node->impl, 0, NULL);
}

struct dirent *procfs_task_readdir(vfs_node_t *node, uint64_t index) {
  struct dirent *dent = vfs_readdir_buffer();
  memset(dent, 0, sizeof(*dent));
  dent->d_type = DT_DIR;
  if (index < 2) {
    strcpy(dent->name, index ? ".." : ".");
    dent->ino = node->inode;
  } else {
    uint32_t tid;
    sched_get_group_threads(node->impl, index - 2, &tid);
    if (!tid) return NULL;
    snprintf(dent->name, sizeof(dent->name), "%u", pid_namespace_visible(sched_get_current(), tid));
    dent->ino = 0x10000 + tid;
  }
  return dent;
}

vfs_node_t *procfs_task_finddir(vfs_node_t *node, char *name) {
  uint32_t tid = pid_namespace_global(sched_get_current(), str_to_pid(name));
  struct sched_thread_snapshot snap;
  if (!tid || !sched_get_thread_snapshot(tid, &snap) ||
      (snap.tgid ? snap.tgid : snap.tid) != node->impl ||
      snap.state == THREAD_DEAD || snap.state == THREAD_ZOMBIE)
    return NULL;

  vfs_node_t *dir = kmalloc(sizeof(*dir));
  if (!dir) return NULL;
  procfs_node_init(dir);
  snprintf(dir->name, sizeof(dir->name), "%u", tid);
  dir->flags = FS_DIRECTORY;
  dir->mask = 0555;
  ramfs_mount_on(dir);
  dir->impl = tid;
  procfs_make_pid_ramfs_ephemeral(dir);
  dir->flags |= FS_DENTRY_NOCACHE;
  /* top -H / ps -L read a thread's user from this directory's owner and its
   * VIRT/RES from statm; without them every thread showed as root with 0. */
  procfs_pid_owner_refresh(dir, tid);
  vfs_node_t *statm = kmalloc(sizeof(*statm));
  if (statm) {
    procfs_node_init(statm);
    strcpy(statm->name, "statm");
    statm->flags = FS_FILE;
    statm->mask = 0444;
    statm->impl = tid;
    statm->length = 64;
    statm->read = procfs_pid_statm_read;
    ramfs_mount_node(dir, statm);
  }
  vfs_node_t *stat = kmalloc(sizeof(*stat));
  if (stat) {
    procfs_node_init(stat);
    strcpy(stat->name, "stat");
    stat->flags = FS_FILE;
    stat->mask = 0444;
    stat->impl = tid;
    stat->length = 128;
    stat->read = procfs_pid_stat_read;
    ramfs_mount_node(dir, stat);
  }
  vfs_node_t *status = kmalloc(sizeof(*status));
  if (status) {
    procfs_node_init(status);
    strcpy(status->name, "status");
    status->flags = FS_FILE;
    status->mask = 0444;
    status->impl = tid;
    status->length = 768;
    status->read = procfs_pid_status_read;
    ramfs_mount_node(dir, status);
  }
  /* Per-thread comm and syscall: the readers already work on a TID, and
   * tools inspecting multi-threaded programs (ps -L, gdb, hang triage via
   * /proc/PID/task/TID/syscall) read these for every thread. */
  vfs_node_t *comm = kmalloc(sizeof(*comm));
  if (comm) {
    procfs_node_init(comm);
    strcpy(comm->name, "comm");
    comm->flags = FS_FILE;
    comm->mask = 0644;
    comm->impl = tid;
    comm->length = 16;
    comm->read = procfs_pid_comm_read;
    comm->write = procfs_pid_comm_write;
    ramfs_mount_node(dir, comm);
  }
  vfs_node_t *syscall = kmalloc(sizeof(*syscall));
  if (syscall) {
    procfs_node_init(syscall);
    strcpy(syscall->name, "syscall");
    syscall->flags = FS_FILE;
    syscall->mask = 0444;
    syscall->impl = tid;
    syscall->length = 256;
    syscall->read = procfs_pid_syscall_read;
    ramfs_mount_node(dir, syscall);
  }
  vfs_node_t *pollhist = kmalloc(sizeof(*pollhist));
  if (pollhist) {
    procfs_node_init(pollhist);
    strcpy(pollhist->name, "pollhist");
    pollhist->flags = FS_FILE;
    pollhist->mask = 0444;
    pollhist->impl = tid;
    pollhist->length = 2048;
    pollhist->read = procfs_pid_pollhist_read;
    ramfs_mount_node(dir, pollhist);
  }
  return dir;
}


vfs_node_t *procfs_get_pid_dir(uint32_t pid) {
  spinlock_acquire(&procfs_pid_cache_lock);
  for (procfs_pid_cache_entry_t *e = procfs_pid_cache; e; e = e->next) {
    if (e->pid == pid) {
      vfs_node_t *dir = e->dir;
      vfs_open(dir);
      spinlock_release(&procfs_pid_cache_lock);
      procfs_pid_owner_refresh(dir, pid);
      return dir;
    }
  }
  spinlock_release(&procfs_pid_cache_lock);

  vfs_node_t *new_dir = make_pid_dir(pid);
  if (!new_dir)
    return NULL;
  procfs_pid_cache_entry_t *new_entry =
      kmalloc(sizeof(procfs_pid_cache_entry_t));
  if (!new_entry) {
    vfs_close(new_dir);
    return NULL;
  }

  spinlock_acquire(&procfs_pid_cache_lock);
  /* Another CPU may have populated this PID while allocations were made. */
  for (procfs_pid_cache_entry_t *e = procfs_pid_cache; e; e = e->next) {
    if (e->pid == pid) {
      vfs_node_t *dir = e->dir;
      vfs_open(dir);
      spinlock_release(&procfs_pid_cache_lock);
      vfs_close(new_dir);
      kfree(new_entry);
      procfs_pid_owner_refresh(dir, pid);
      return dir;
    }
  }
  new_entry->pid = pid;
  new_entry->dir = new_dir;
  new_entry->next = procfs_pid_cache;
  procfs_pid_cache = new_entry;
  vfs_open(new_dir); /* reference returned to the path walker */
  spinlock_release(&procfs_pid_cache_lock);
  procfs_pid_owner_refresh(new_dir, pid);
  return new_dir;
}

void procfs_release_pid_dir(uint32_t pid) {
  procfs_pid_cache_entry_t *victim = NULL;

  spinlock_acquire(&procfs_pid_cache_lock);
  procfs_pid_cache_entry_t **link = &procfs_pid_cache;
  while (*link) {
    if ((*link)->pid == pid) {
      victim = *link;
      *link = victim->next;
      break;
    }
    link = &(*link)->next;
  }
  spinlock_release(&procfs_pid_cache_lock);

  if (victim) {
    /* Drop the cache reference. Open paths and descriptors keep the tree
     * alive until their final vfs_close(). */
    vfs_close(victim->dir);
    kfree(victim);
  }
}
