#include "sysdiag_internal.h"

/* Build variable-length diagnostics first, then dispatch each record once so
 * fields from simultaneous syscall paths never interleave on the serial log. */
static void sysdiag_appendf(char *buffer, size_t capacity, size_t *length,
                            const char *fmt, ...) {
  if (!buffer || !length || *length >= capacity)
    return;
  va_list ap;
  va_start(ap, fmt);
  int written = vsnprintf(buffer + *length, capacity - *length, fmt, ap);
  va_end(ap);
  if (written < 0)
    return;
  size_t remaining = capacity - *length;
  if ((size_t)written >= remaining)
    *length = capacity - 1;
  else
    *length += (size_t)written;
}

static bool sysdiag_is_severe_syscall_error(uint64_t num, int64_t err,
                                            const struct syscall_regs *regs) {
  int e = (int)(err < 0 ? -err : err);

  /* Rust's try_statx availability probe deliberately passes NULL for both
   * pointers and expects EFAULT. Ignore r9: statx has only five arguments.
   * Other statx faults remain severe, even from the same process. */
  if (num == 332 && err == -14 && regs && !regs->rdi && !regs->rsi &&
      !regs->rdx && regs->r10 == 0x0fff && !regs->r8)
    return false;

  // prctl(PR_CAPBSET_READ, >40) returning -EINVAL is the standard Linux cap loop end condition
  if (num == 157 /* prctl */ && regs && regs->rdi == 23 /* PR_CAPBSET_READ */ && regs->rsi > 40) {
    return false;
  }

  /* mincore(2) returns ENOMEM when any page in the queried range is unmapped.
   * Mesa and Qt render threads probe NULL/handle pointers with mincore(0, 4096, ...)
   * to test dereferenceability; ENOMEM is an expected probe result, not OOM. */
  if (num == 27 /* mincore */ && err == -12 /* ENOMEM */) {
    return false;
  }

  if (e == 38 /* ENOSYS */ ||
      e == 1  /* EPERM */  ||
      e == 12 /* ENOMEM */ ||
      e == 13 /* EACCES */ ||
      e == 14 /* EFAULT */ ||
      e == 25 /* ENOTTY */ ||
      e == 95 /* EOPNOTSUPP */ ||
      e == 97 /* EAFNOSUPPORT */ ||
      e == 92 /* ENOPROTOOPT */) {
    return true;
  }
  if (e == 22 /* EINVAL */) {
    switch (num) {
    case 56:  // clone
    case 435: // clone3
    case 272: // unshare
    case 308: // setns
    case 155: // pivot_root
    case 165: // mount
    case 166: // umount2
    case 157: // prctl
    case 116: // setgroups
    case 126: // capset
    case 321: // bpf
    case 318: // getrandom
    case 319: // memfd_create
    case 247: // waitid
    case 9:   // mmap
    case 10:  // mprotect
    case 202: // futex
      return true;
    default:
      return false;
    }
  }
  if (num == 272 /* unshare */ || num == 308 /* setns */ || num == 155 /* pivot_root */) {
    return true;
  }
  return false;
}

// Copy a user pathname (up to outsz-1 bytes) in fault-safe 16-byte chunks:
// a string running into an unmapped page still yields its valid prefix.
// Always NUL-terminated; "" means no usable bytes.
static void sysdiag_copy_user_path(uint64_t uptr, char *out, size_t outsz) {
  out[0] = '\0';
  if (!uptr || outsz < 2)
    return;
  size_t pos = 0;
  while (pos + 1 < outsz) {
    char chunk[16];
    if (copy_from_user(chunk, (const void *)(uptr + pos), sizeof(chunk)) != 0)
      break;
    for (size_t i = 0; i < sizeof(chunk) && pos + 1 < outsz; i++) {
      out[pos++] = chunk[i];
      if (chunk[i] == '\0')
        return;
    }
  }
  out[pos] = '\0';
}

// Best-effort pathname for a failing syscall, for the SYSDIAG report.
// open/stat-style syscalls take the path in rdi, *at-style in rsi;
// connect contributes AF_UNIX socket paths ("@name" for abstract).
// "" when the syscall takes no path.
static void sysdiag_capture_error_path(uint64_t num,
                                        const struct syscall_regs *regs,
                                        char *out, size_t outsz) {
  out[0] = '\0';
  if (!regs)
    return;
  uint64_t path_ptr = 0;
  switch (num) {
  case 9: { // file-backed mmap: pathname comes from its descriptor, not addr
    if (regs->r10 & 0x20 /* MAP_ANONYMOUS */)
      return;
    struct thread *t = sched_get_current();
    uint32_t fd = (uint32_t)regs->r8; /* mmap consumes only the low int. */
    if (t && fd < MAX_FDS)
      sched_get_fd_path_snapshot(t->tid, fd, out, outsz);
    return;
  }
  case 2:  // open
  case 4:  // stat
  case 6:  // lstat
  case 21: // access
  case 59: // execve
  case 83: // mkdir
  case 84: // rmdir
  case 87: // unlink
  case 89: // readlink
  case 188: // setxattr
  case 189: // lsetxattr
  case 191: // getxattr
  case 192: // lgetxattr
  case 194: // listxattr
  case 195: // llistxattr
  case 197: // removexattr
  case 198: // lremovexattr
    path_ptr = regs->rdi;
    break;
  case 82: { // rename: include both names so filesystem limitations are actionable
    char old_path[96], new_path[96];
    sysdiag_copy_user_path(regs->rdi, old_path, sizeof(old_path));
    sysdiag_copy_user_path(regs->rsi, new_path, sizeof(new_path));
    if (outsz > 1)
      snprintf(out, outsz, "%s -> %s", old_path, new_path);
    return;
  }
  case 257: // openat
  case 262: // newfstatat
  case 269: // faccessat
  case 439: // faccessat2
  case 267: // readlinkat
  case 332: // statx
  case 258: // mkdirat
  case 263: // unlinkat
    path_ptr = regs->rsi;
    break;
  case 42: { // connect: AF_UNIX pathname from the sockaddr
    if (!regs->rsi || regs->rdx < 3)
      return;
    uint8_t sa[128];
    uint64_t len = regs->rdx > sizeof(sa) ? sizeof(sa) : regs->rdx;
    if (copy_from_user(sa, (const void *)regs->rsi, (size_t)len) != 0)
      return;
    if (sa[0] != 1 || sa[1] != 0) // not AF_UNIX (LE)
      return;
    const char *sp = (const char *)&sa[2];
    size_t maxn = (size_t)len - 2;
    if (sp[0] == '\0') { // abstract namespace
      if (maxn < 2)
        return;
      size_t n = 0;
      out[0] = '@';
      while (n + 1 < maxn && n + 2 < outsz && sp[1 + n] != '\0') {
        out[1 + n] = sp[1 + n];
        n++;
      }
      out[1 + n] = '\0';
    } else {
      size_t n = 0;
      while (n < maxn && n + 1 < outsz && sp[n] != '\0') {
        out[n] = sp[n];
        n++;
      }
      out[n] = '\0';
    }
    return;
  }
  default:
    return;
  }
  sysdiag_copy_user_path(path_ptr, out, outsz);
}

/* Copy the attribute name before taking the diagnostic lock. Never classify
 * a faulted or truncated name as a known probe. listxattr has no name arg. */
static bool sysdiag_capture_xattr_name(uint64_t num,
                                      const struct syscall_regs *regs,
                                      char *out, size_t outsz) {
  out[0] = '\0';
  if (!regs || !regs->rsi || outsz < 2 ||
      !((num >= 188 && num <= 193) || (num >= 197 && num <= 199)))
    return false;
  long n = strncpy_from_user(out, (const char *)regs->rsi, (long)outsz);
  if (n < 0 || (size_t)n >= outsz) {
    out[0] = '\0';
    return false;
  }
  return true;
}

static bool sysdiag_is_acl_capability_probe(uint64_t num, int64_t err,
                                           const struct syscall_regs *regs,
                                           const char *name) {
  /* KIO probes ACLs both with a size query and with an allocated buffer.
   * Unsupported ACL reads are expected until storage/enforcement exists.
   * Keep writes and reads of other namespaces visible; do not advertise
   * ACL support by changing EOPNOTSUPP into ENODATA or fabricated data. */
  return err == -95 && num >= 191 && num <= 193 && regs &&
         (strcmp(name, "system.posix_acl_access") == 0 ||
          strcmp(name, "system.posix_acl_default") == 0);
}

static bool sysdiag_is_usr_share_write_probe(uint64_t num, int64_t err,
                                             const struct thread *t,
                                             const struct syscall_regs *regs) {
  /* Qt's QFileSystemEngine::fillMetaData() queries access(W_OK) on read-only
   * system data files under /usr/share/ (e.g. icon themes, knotifications6
   * .notifyrc files) and treats EACCES as a negative permission bit. Restrict
   * this to plain access(W_OK) returning EACCES on /usr/share/ paths; actual
   * open/write failures, R_OK denials, and user-path denials remain severe. */
  if (num != 21 || err != -13 || !t || !regs || regs->rsi != 2)
    return false;
  char path[128];
  long len = strncpy_from_user(path, (const char *)regs->rdi, sizeof(path));
  if (len < 0 || (size_t)len >= sizeof(path))
    return false;
  return strncmp(path, "/usr/share/", 11) == 0;
}

static bool sysdiag_is_userns_probe(uint64_t num, int64_t err,
                                           const struct thread *t,
                                           const struct syscall_regs *regs) {
  /* User-namespace support probes fork only to test kernel support.
   * Keep sandbox launches and other clone failures severe. */
  return num == 56 && err == -1 && t && regs &&
         regs->rdi == (CLONE_NEWUSER | 17 /* SIGCHLD */) &&
         !regs->rsi && !regs->rdx && !regs->r10 && !regs->r8;
}

static bool sysdiag_is_readonly_rlimit_probe(uint64_t num, int64_t err,
                                            struct thread *t,
                                            const struct syscall_regs *regs) {
  /* Chromium CheckMemoryReadOnly() calls getrlimit(RLIMIT_NPROC) on the
   * start of a protected page and requires EFAULT. glibc uses prlimit64.
   * Require mapping evidence as well as the ABI shape: a NULL/unmapped
   * buffer or a failure copying to writable memory remains a real error. */
  if (num != 302 || err != -14 || !t || !t->mm || !regs ||
      (uint32_t)regs->rdi != 0 || (uint32_t)regs->rsi != 6 || regs->rdx ||
      !regs->r10 || (regs->r10 & 4095) || regs->r10 > USER_SPACE_LIMIT - 15)
    return false;

  spinlock_acquire(&t->mm->lock);
  struct vma *v = vma_find(&t->mm->vmas, regs->r10);
  bool readonly = v && (v->prot & 1 /* PROT_READ */) &&
                  !(v->prot & 2 /* PROT_WRITE */) &&
                  v->end - regs->r10 >= 16 /* struct rlimit64 */;
  spinlock_release(&t->mm->lock);
  return readonly;
}

/* Read/write-family syscalls whose EAGAIN names a descriptor that also has a
 * poll() event.  Return the fd and the readiness bit the call consumed. */
static bool sysdiag_eagain_fd_event(uint64_t num,
                                    const struct syscall_regs *regs,
                                    uint64_t *fd_out, int *events_out) {
  if (!regs || !fd_out || !events_out)
    return false;
  switch (num) {
  case 0:  /* read */
  case 17: /* pread64 */
  case 45: /* recvfrom */
  case 47: /* recvmsg */
    *events_out = POLLIN;
    break;
  case 1:  /* write */
  case 18: /* pwrite64 */
  case 44: /* sendto */
  case 46: /* sendmsg */
    *events_out = POLLOUT;
    break;
  default:
    return false;
  }
  *fd_out = (uint32_t)regs->rdi;
  return true;
}

void sysdiag_record_syscall_error(uint64_t syscall_num, int64_t error_code,
                                  struct thread *t,
                                  const struct syscall_regs *regs) {
  if (error_code >= 0) return;

  /* futex() answers EAGAIN (value changed), ETIMEDOUT and EINTR on every
   * contended lock handoff: a Java process does hundreds of thousands per
   * minute. They are protocol results, never failures, and recording each one
   * serialized every CPU on g_sysdiag_lock (a 536 ms wait was caught in a hang
   * report) with interrupts masked, delaying TLB shootdown acks. */
  if (syscall_num == 202 /* futex */ &&
      (error_code == -11 || error_code == -110 || error_code == -4)) {
    if (t) {
      t->last_access_nonexec_probe = false;
      __atomic_store_n(&t->seccomp_deny_pending, false, __ATOMIC_RELAXED);
    }
    return;
  }

  /* Repeat of an already-reported key: count it and stop.  The per-thread
   * probe markers are consumed exactly as the full path would. */
  {
    const char *rcomm = (t && t->comm[0]) ? t->comm : "?";
    uint64_t sig = sysdiag_err_sig(syscall_num, error_code, rcomm);
    uint32_t slot = sysdiag_seen_slot(sig);
    if (__atomic_load_n(&g_seen_sig[slot], __ATOMIC_ACQUIRE) == sig) {
      if (t) {
        t->last_access_nonexec_probe = false;
        __atomic_store_n(&t->seccomp_deny_pending, false, __ATOMIC_RELAXED);
      }
      __atomic_add_fetch(&g_seen_repeats[slot], 1, __ATOMIC_RELAXED);
      __atomic_add_fetch(&g_seen_total, 1, __ATOMIC_RELAXED);
      return;
    }
  }

  uint64_t now_ms = lapic_timer_get_ms();
  bool first_time = false;
  bool severe = sysdiag_is_severe_syscall_error(syscall_num, error_code, regs);
  /* The access handler supplies resolved inode/type evidence. Keep normal
   * negative execute probes counted, but avoid alarming live warnings.
   * Check the ABI mode too: aggregation may mix probes and real denials. */
  bool nonexec_probe = t && t->last_access_nonexec_probe;
  if (t) t->last_access_nonexec_probe = false;
  /* A seccomp RET_ERRNO decision answers the call without running its
   * handler, so the recorded errno belongs to the application's own filter,
   * not to any kernel permission check. Consume the per-thread marker here
   * and carry the attribution through the entry and every report line. */
  bool via_seccomp = t &&
      __atomic_exchange_n(&t->seccomp_deny_pending, false, __ATOMIC_ACQ_REL);
  if (via_seccomp)
    severe = false;
  if (nonexec_probe && error_code == -13 && regs &&
      ((syscall_num == 21 && regs->rsi == 1) ||
       ((syscall_num == 269 || syscall_num == 439) && regs->rdx == 1)))
    severe = false;
  if (sysdiag_is_usr_share_write_probe(syscall_num, error_code, t, regs))
    severe = false;
  if (sysdiag_is_userns_probe(syscall_num, error_code, t, regs))
    severe = false;
  if (sysdiag_is_readonly_rlimit_probe(syscall_num, error_code, t, regs))
    severe = false;
  const char *comm = (t && t->comm[0]) ? t->comm : "?";
  char cap_attr[256];
  if (sysdiag_capture_xattr_name(syscall_num, regs, cap_attr, sizeof(cap_attr)) &&
      sysdiag_is_acl_capability_probe(syscall_num, error_code, regs, cap_attr))
    severe = false;

  /* Known-benign probes that Linux also answers with an error: never severe.
   * - getsockopt(SOL_SOCKET, SO_PEERSEC=31) with no LSM (dbus-daemon peer
   *   labeling; fails ENOPROTOOPT on Linux too).
   * - TCFLSH on evdev input nodes (Xorg terminal probe; the evdev handler
   *   intentionally returns ENOTTY and sysdiag_record_missing_ioctl already
   *   filters it — this quiets the generic error line as well). */
  if (severe && regs && t) {
    if (syscall_num == 444 /* landlock_create_ruleset */ && error_code == -38 &&
        !regs->rdi && !regs->rsi && (uint32_t)regs->rdx == 1) {
      /* Explicit unsupported ABI-version query, not failed enforcement. */
      severe = false;
    } else if (syscall_num == 55 && error_code == -92 &&
               (int)regs->rsi == 6 && (int)regs->rdx == 11 /* TCP_INFO */) {
      /* Optional TCP statistics are not implemented by our network stack. */
      severe = false;
    } else if (syscall_num == 16 && error_code == -25 &&
               (uint32_t)regs->rsi == 0x8004F50C) {
      vfs_node_t *probe = fd_node_get(t, (uint32_t)regs->rdi);
      if (probe && (probe->flags & FS_TYPE_MASK) == FS_FILE)
        severe = false; /* F2FS_IOC_GET_FEATURES on a non-F2FS file. */
      fd_node_put(&probe);
    } else if (syscall_num == 55 /* getsockopt */ && error_code == -92 &&
        regs->rsi == 1 /* SOL_SOCKET */ &&
        (regs->rdx == 31 /* SO_PEERSEC */ || regs->rdx == 59 /* SO_PEERGROUPS */ ||
         regs->rdx == 77 /* SO_PEERPIDFD */)) {
      severe = false;
    } else if (syscall_num == 54 /* setsockopt */ && error_code == -92 &&
               regs->rsi == 6 /* IPPROTO_TCP / SOL_TCP */ &&
               regs->rdx == 1 /* TCP_NODELAY */) {
      severe = false;
    } else if ((syscall_num == 303 /* name_to_handle_at */ ||
                syscall_num == 304 /* open_by_handle_at */) &&
               error_code == -95 /* EOPNOTSUPP */) {
      severe = false;
    } else if (syscall_num == 227 /* clock_settime */ && error_code == -1 /* EPERM */) {
      /* No RTC write path in AvoryOS. */
      severe = false;
    } else if (syscall_num == 16 /* ioctl */ && error_code == -25 &&
               (uint32_t)regs->rsi == 0x540B /* TCFLSH */ &&
               FD_IN_RANGE(t, regs->rdi)) {
      vfs_node_t *node = t->files->fds[regs->rdi];
      if (fd_is_valid_node(node) && (node->flags & FS_TYPE_MASK) == FS_CHARDEV &&
          (strcmp(node->name, "event0") == 0 ||
           strcmp(node->name, "event1") == 0))
        severe = false;
    } else if (error_code == -95 /* EOPNOTSUPP */) {
      /* O_TMPFILE create probe (Qt QSaveFile/QQmlThread writing qmlcache):
       * sys_open answers EOPNOTSUPP like a pre-3.11 kernel and Qt falls back
       * to a named temporary file, which it fully implements. flags carry
       * O_TMPFILE (__O_TMPFILE|O_DIRECTORY = 0x410000) with write access:
       * rsi for open, rdx for openat. */
      uint64_t oflags = 0;
      if (syscall_num == 2 /* open */)
        oflags = regs->rsi;
      else if (syscall_num == 257 /* openat */)
        oflags = regs->rdx;
      if ((oflags & 0x410000) == 0x410000 && (oflags & 3) != 0)
        severe = false;
    } else if (syscall_num == 112 /* setsid */ && error_code == -1) {
      /* POSIX mandates EPERM when the caller is already a process group
       * leader; PID 1 (pgid 1 by design) can never setsid. Busybox init
       * calls it unconditionally and ignores the failure — same on Linux. */
      severe = false;
    } else if (syscall_num == 202 /* futex */ && error_code == -1 &&
               (regs->rsi & 0x7f) == 7 /* FUTEX_UNLOCK_PI */) {
      /* Non-owner PI unlock (fork/robust handoff at thread startup):
       * pipewire, pipewire-pulse and wireplumber each trip this once while
       * initializing their RT threads and continue normally — Linux answers
       * the same EPERM and the callers handle it. */
      severe = false;
    } else if (error_code == -38 /* ENOSYS */ &&
               (syscall_num == 428 /* open_tree */ ||
                syscall_num == 429 /* move_mount */ ||
                syscall_num == 430 /* fsopen */ ||
                syscall_num == 431 /* fsconfig */ ||
                syscall_num == 432 /* fsmount */ ||
                syscall_num == 433 /* fspick */ ||
                syscall_num == 442 /* mount_setattr */ ||
                syscall_num == 323 /* userfaultfd */ ||
                syscall_num == 444 /* landlock_create_ruleset */ ||
                syscall_num == 445 /* landlock_add_rule */ ||
                syscall_num == 446 /* landlock_restrict_self */)) {
      /* Deliberate stubs (no fs-context, userfaultfd, or landlock yet). */
      severe = false;
    } else if (error_code == -38 /* ENOSYS */ &&
               (syscall_num == 425 /* io_uring_setup */ ||
                syscall_num == 426 /* io_uring_enter */ ||
                syscall_num == 427 /* io_uring_register */)) {
      /* io_uring setup rejects feature requests the sync executor does
       * not provide (SQPOLL/IOPOLL and friends); callers fall back,
       * same as a Linux kernel without that configuration. */
      severe = false;
    } else if (syscall_num == 16 /* ioctl */ && error_code == -25 &&
               (uint32_t)regs->rsi == 0x80045430 /* TIOCGPTN */) {
      /* PTY-number probe on a non-PTY descriptor (Electron stdio/log
       * isatty check). Linux also answers ENOTTY here; only a PTY
       * master implements TIOCGPTN. */
      severe = false;
    } else if (syscall_num == 16 /* ioctl */ && error_code == -25 &&
               ((uint32_t)regs->rsi == 0x5401 /* TCGETS */ ||
                (uint32_t)regs->rsi == 0x802C542A /* TCGETS2 */)) {
      /* isatty() probe: glibc issues TCGETS/TCGETS2 on stdio streams and
       * reads ENOTTY as "not a terminal". Linux answers exactly this for
       * pipes, sockets, regular files and /dev/null, so it is not an error. */
      severe = false;
    } else if (syscall_num == 16 /* ioctl */ && error_code == -25 &&
               (((uint32_t)regs->rsi & 0xFF00) == 0x8B00)) {
      /* Wireless-extension probe (kdeconnectd SIOCGIWMODE): no wireless
       * hardware exists, so ENOTTY is the expected answer. */
      severe = false;
    } else if (syscall_num == 16 /* ioctl */ && error_code == -25 &&
               ((uint32_t)regs->rsi == 0x80280215 /* FDGETFDCSTAT */ ||
                (uint32_t)regs->rsi == 0x5331 /* CDROM_GET_CAPABILITY */ ||
                (uint32_t)regs->rsi == 0x5395 /* CDROM_LAST_WRITTEN */)) {
      /* parted/blkid probe block devices for floppy/CD-ROM capabilities;
       * ENOTTY is the expected Linux response on disks/NVMe. */
      severe = false;
    } else if (syscall_num == 54 /* setsockopt */ && error_code == -92 &&
               regs->rsi == 1 /* SOL_SOCKET */ &&
               (regs->rdx == 2 /* SO_REUSEADDR */ ||
                regs->rdx == 15 /* SO_REUSEPORT */)) {
      /* Unsupported on AF_UNIX, same as Linux; GLib/GVFS probes these
       * unconditionally and handles ENOPROTOOPT. */
      severe = false;
    }
  }

  // Phase 1: is this (num,err,comm) key already tracked? Path capture uses
  // copy_from_user, which must not run under the sysdiag spinlock.
  bool key_known = false;
  /* Routine errors must never queue behind the global table: if another CPU
   * holds it, drop this sample (the counters are statistical anyway). */
  if (severe)
    spinlock_acquire(&g_sysdiag_lock);
  else if (!spinlock_try_acquire(&g_sysdiag_lock))
    return;
  for (size_t i = 0; i < g_syscall_error_count; i++) {
    if (g_syscall_errors[i].used &&
        g_syscall_errors[i].syscall_num == syscall_num &&
        g_syscall_errors[i].error_code == error_code &&
        strcmp(g_syscall_errors[i].comm, comm) == 0) {
      key_known = !severe || g_syscall_errors[i].is_severe;
      break;
    }
  }
  spinlock_release(&g_sysdiag_lock);

  /* EAGAIN from a descriptor-bearing read/write call: record poll()'s view of
   * the same fd.  A readiness source that keeps reporting POLLIN/POLLOUT
   * while the matching syscall keeps returning EAGAIN is exactly the stale
   * readiness loop that burns a CPU in an event thread.  Sample at most once
   * per second per (syscall,errno,comm) key so a hot loop stays cheap. */
  char cap_detail[160] = {0};
  bool detail_sampled = false;
  bool poll_claims_ready = false;
  uint64_t detail_fd = 0;
  int detail_events = 0;
  if (error_code == -11 && t &&
      sysdiag_eagain_fd_event(syscall_num, regs, &detail_fd, &detail_events)) {
    bool due = true;
    if (!spinlock_try_acquire(&g_sysdiag_lock))
      return;
    for (size_t i = 0; i < g_syscall_error_count; i++) {
      if (g_syscall_errors[i].used &&
          g_syscall_errors[i].syscall_num == syscall_num &&
          g_syscall_errors[i].error_code == error_code &&
          strcmp(g_syscall_errors[i].comm, comm) == 0) {
        if (now_ms - g_syscall_errors[i].last_detail_ms < 1000)
          due = false;
        break;
      }
    }
    spinlock_release(&g_sysdiag_lock);

    if (due) {
      detail_sampled = true;
      vfs_node_t *node = fd_node_get(t, detail_fd);
      if (node) {
        if ((node->flags & FS_TYPE_MASK) == FS_SOCKET && node->device) {
          int revents = vfs_poll(node, detail_events) &
                        (POLLIN | POLLOUT | POLLERR | POLLHUP | POLLNVAL);
          socket_t *sock = (socket_t *)node->device;
          char desc[120] = {0};
          socket_diag_describe(sock, desc, sizeof(desc));
          if (desc[0]) {
            snprintf(cap_detail, sizeof(cap_detail),
                     "fd=%llu ev=0x%x r=0x%x %s",
                     (unsigned long long)detail_fd, detail_events, revents,
                     desc);
            poll_claims_ready = (revents & detail_events) != 0;
          }
        }
        fd_node_put(&node);
      }
    }
  }

  // Best-effort pathname, captured at most once per unique key.
  char cap_path[96] = {0};
  if (!key_known && regs)
    sysdiag_capture_error_path(syscall_num, regs, cap_path, sizeof(cap_path));

  if (severe || first_time)
    spinlock_acquire(&g_sysdiag_lock);
  else if (!spinlock_try_acquire(&g_sysdiag_lock))
    return;
  g_syscall_error_total_calls++;

  sysdiag_syscall_error_t *entry = NULL;
  for (size_t i = 0; i < g_syscall_error_count; i++) {
    if (g_syscall_errors[i].used &&
        g_syscall_errors[i].syscall_num == syscall_num &&
        g_syscall_errors[i].error_code == error_code &&
        strcmp(g_syscall_errors[i].comm, comm) == 0) {
      entry = &g_syscall_errors[i];
      break;
    }
  }

  if (!entry) {
    if (g_syscall_error_count < SYSDIAG_MAX_SYSCALL_ERRORS) {
      entry = &g_syscall_errors[g_syscall_error_count++];
    } else {
      /* Startup probes must not permanently hide errors from applications
       * launched later. Retain recently observed keys in the bounded table. */
      entry = &g_syscall_errors[0];
      for (size_t i = 1; i < g_syscall_error_count; i++) {
        if (g_syscall_errors[i].last_seen_ms < entry->last_seen_ms)
          entry = &g_syscall_errors[i];
      }
      g_syscall_error_evictions++;
      /* The victim's repeats would otherwise keep landing on a key the
       * report no longer lists. */
      uint64_t vsig = sysdiag_err_sig(entry->syscall_num, entry->error_code,
                                      entry->comm);
      uint32_t vslot = sysdiag_seen_slot(vsig);
      if (__atomic_load_n(&g_seen_sig[vslot], __ATOMIC_RELAXED) == vsig) {
        __atomic_store_n(&g_seen_sig[vslot], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_seen_repeats[vslot], 0, __ATOMIC_RELAXED);
      }
    }
    memset(entry, 0, sizeof(*entry));
    entry->used = true;
    entry->syscall_num = syscall_num;
    entry->error_code = error_code;
    const char *sname = syscall_get_name(syscall_num);
    strncpy(entry->name, sname ? sname : "unknown", sizeof(entry->name) - 1);
    entry->name[sizeof(entry->name) - 1] = '\0';
    strncpy(entry->comm, comm, sizeof(entry->comm) - 1);
    entry->comm[sizeof(entry->comm) - 1] = '\0';
    if (cap_path[0]) {
      strncpy(entry->path, cap_path, sizeof(entry->path) - 1);
      entry->path[sizeof(entry->path) - 1] = '\0';
    }
    entry->is_severe = severe;
    if (via_seccomp)
      entry->via_seccomp = true;
    entry->first_seen_ms = now_ms;
    entry->total_calls = 0;
    first_time = true;
  }

  if (entry) {
    /* Names are not part of the aggregation key. An expected ACL probe must
     * not hide a later real xattr failure from the same worker. */
    if (severe && !entry->is_severe) {
      entry->is_severe = true;
      first_time = true;
      if (cap_path[0]) {
        strncpy(entry->path, cap_path, sizeof(entry->path) - 1);
        entry->path[sizeof(entry->path) - 1] = '\0';
      }
    }
    if (via_seccomp)
      entry->via_seccomp = true;
    entry->total_calls++;
    entry->last_seen_ms = now_ms;
    if (t) {
      entry->last_tgid = t->tgid;
      entry->last_tid = t->tid;
    }
    if (regs) {
      entry->last_rip = regs->rip;
      entry->last_args[0] = regs->rdi;
      entry->last_args[1] = regs->rsi;
      entry->last_args[2] = regs->rdx;
      entry->last_args[3] = regs->r10;
      entry->last_args[4] = regs->r8;
      entry->last_args[5] = regs->r9;
    }
    if (detail_sampled) {
      entry->last_detail_ms = now_ms;
      if (cap_detail[0]) {
        strncpy(entry->detail, cap_detail, sizeof(entry->detail) - 1);
        entry->detail[sizeof(entry->detail) - 1] = '\0';
      }
    }
    /* Publish the key for the lock-free repeat path.  EAGAIN keys keep
     * the slow path: they sample poll() readiness once a second to catch
     * stale-readiness spin loops.  A slot owned by another key stays put
     * (that key just keeps the slow path). */
    if (error_code != -11) {
      uint64_t sig = sysdiag_err_sig(syscall_num, error_code, entry->comm);
      uint32_t slot = sysdiag_seen_slot(sig);
      uint64_t empty = 0;
      __atomic_compare_exchange_n(&g_seen_sig[slot], &empty, sig, false,
                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
  }
  spinlock_release(&g_sysdiag_lock);

  if (first_time && severe) {
    const char *sname = syscall_get_name(syscall_num);
    const char *ename = sysdiag_lookup_errno_name(error_code);
    bool unsupported_namespace = syscall_num == 56 && error_code == -1 &&
        regs && (regs->rdi & (CLONE_NEWCGROUP | CLONE_NEWUSER | CLONE_NEWTIME));
    bool unsupported_strict_check = syscall_num == 54 && error_code == -92 &&
        regs && regs->rsi == 270 && regs->rdx == 12;
    /* Rate-limit before formatting: a suppressed line costs nothing. */
    if (!KLOG_RATELIMITED("SYSDIAG syscall error"))
      return;
    /* Per-CPU line buffer, filled with IRQs off: this runs on every failed
     * syscall, and 1.5 KiB on the 16 KiB guard-less kernel stack on top of a
     * deep syscall frame is how kernel stacks overflow into user pages. */
    static char sysdiag_lines[MAX_CPUS][1536];
    hal_irq_state_t line_irq = hal_irq_save();
    struct cpu_info *line_cpu = cpu_get_current();
    uint32_t line_idx = line_cpu ? line_cpu->cpu_id : 0;
    if (line_idx >= MAX_CPUS)
      line_idx = 0;
    char *line = sysdiag_lines[line_idx];
    const size_t line_cap = sizeof(sysdiag_lines[0]);
    size_t line_len = 0;
    sysdiag_appendf(line, line_cap, &line_len, "%s%s(#%llu) returned -%llu",
        unsupported_namespace
            ? KLOG_CLR_YELLOW "[SYSDIAG] UNSUPPORTED NAMESPACES: " KLOG_CLR_RESET
            : KLOG_CLR_YELLOW "[SYSDIAG] SYSCALL ERROR: " KLOG_CLR_RESET,
        sname ? sname : "syscall", (unsigned long long)syscall_num,
        (unsigned long long)-error_code);
    if (ename)
      sysdiag_appendf(line, line_cap, &line_len, " (%s)", ename);
    if (via_seccomp)
      sysdiag_appendf(line, line_cap, &line_len,
          " via seccomp deny (the handler never ran; errno came from the caller's own filter)");
    sysdiag_appendf(line, line_cap, &line_len, " called by comm='%s' pid=%u",
                    comm, t ? t->tgid : 0);
    if (regs) {
      sysdiag_appendf(line, line_cap, &line_len,
          " args=(0x%016llX, 0x%016llX, 0x%016llX, 0x%016llX, 0x%016llX, 0x%016llX)",
          (unsigned long long)regs->rdi, (unsigned long long)regs->rsi,
          (unsigned long long)regs->rdx, (unsigned long long)regs->r10,
          (unsigned long long)regs->r8, (unsigned long long)regs->r9);
    }
    sysdiag_appendf(line, line_cap, &line_len, " rip=0x%016llX",
                    (unsigned long long)(regs ? regs->rip : 0));
    if (cap_path[0])
      sysdiag_appendf(line, line_cap, &line_len, " path='%s'", cap_path);
    if (cap_attr[0])
      sysdiag_appendf(line, line_cap, &line_len, " xattr='%s'", cap_attr);
    if (unsupported_namespace)
      sysdiag_appendf(line, line_cap, &line_len,
                      " reason='requested namespace isolation is not implemented'");
    if (unsupported_strict_check)
      sysdiag_appendf(line, line_cap, &line_len,
          " option='NETLINK_GET_STRICT_CHK' reason='strict Netlink request validation is not implemented'");
    if (syscall_num == 9 && error_code == -22 && regs && !regs->rsi)
      sysdiag_appendf(line, line_cap, &line_len,
                      " reason='zero-length mapping requested'");
    sysdiag_appendf(line, line_cap, &line_len, "\n");
    kprintf("%s", line);
    hal_irq_restore(line_irq);
  }
}
