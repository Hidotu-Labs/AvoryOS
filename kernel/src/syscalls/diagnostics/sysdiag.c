// sysdiag.c — Missing Syscalls and Unhandled Ioctls Diagnostic Subsystem

#include "sysdiag_internal.h"

spinlock_t g_sysdiag_lock = SPINLOCK_INIT;

sysdiag_syscall_entry_t g_syscall_misses[SYSDIAG_MAX_SYSCALL_MISSES];
size_t g_syscall_miss_count = 0;
uint64_t g_syscall_miss_total_calls = 0;

sysdiag_ioctl_entry_t g_ioctl_misses[SYSDIAG_MAX_IOCTL_MISSES];
size_t g_ioctl_miss_count = 0;
uint64_t g_ioctl_miss_total_calls = 0;

sysdiag_feature_entry_t g_feature_misses[SYSDIAG_MAX_FEATURE_MISSES];
size_t g_feature_miss_count = 0;
static uint64_t g_feature_miss_total_calls = 0;

sysdiag_fs_entry_t g_fs_misses[SYSDIAG_MAX_FS_MISSES];
size_t g_fs_miss_count = 0;
uint64_t g_fs_miss_total_calls = 0;

sysdiag_syscall_error_t g_syscall_errors[SYSDIAG_MAX_SYSCALL_ERRORS];
size_t g_syscall_error_count = 0;
uint64_t g_syscall_error_total_calls = 0;
uint64_t g_seen_sig[SYSDIAG_SEEN_SLOTS];
uint64_t g_seen_repeats[SYSDIAG_SEEN_SLOTS];
uint64_t g_seen_total;
uint64_t g_syscall_error_evictions = 0;

/* Helper to decode common Linux ioctl request numbers */
static const char *sysdiag_lookup_ioctl_name(uint32_t req) {
  switch (req) {
  /* TTY / Terminal */
  case 0x5401: return "TCGETS";
  case 0x5402: return "TCSETS";
  case 0x5403: return "TCSETSW";
  case 0x5404: return "TCSETSF";
  case 0x540B: return "TCFLSH";
  case 0x540F: return "TIOCGPGRP";
  case 0x5410: return "TIOCSPGRP";
  case 0x5413: return "TIOCGWINSZ";
  case 0x5414: return "TIOCSWINSZ";
  case 0x541B: return "FIONREAD/TIOCINQ";
  case 0x541D: return "TIOCCONS";
  case 0x5421: return "FIONBIO";
  case 0x5422: return "TIOCNOTTY";
  case 0x5420: return "TIOCPKT";
  case 0x80045430: return "TIOCGPTN";
  case 0x40045431: return "TIOCSPTLCK";
  case 0x5430: return "TIOCPKT";
  case 0x5431: return "TIOCGPTN";
  case 0x5432: return "TIOCSPTLCK";
  case 0x80045432: return "TIOCGPTLCK";
  case 0x80045439: return "TIOCGPTLCK";
  case 0x5429: return "TIOCGSID";
  case 0x5440: return "TIOCGSID_LEGACY";
  case 0x802C542A: return "TCGETS2";
  case 0x5442: return "TCSETS2";
  case 0x5450: return "FIONCLEX";
  case 0x5451: return "FIOCLEX";
  case 0x5456: return "TIOCGLCKTRMIOS";
  case 0x5457: return "TIOCSLCKTRMIOS";

  /* Keyboard / Console */
  case 0x4B3A: return "KDSETMODE";
  case 0x4B3B: return "KDGETMODE";
  case 0x4B33: return "KDGKBTYPE";
  case 0x4B44: return "KDGKBMODE";
  case 0x4B64: return "KDGKBLED";
  case 0x4B45: return "KDSKBMODE";
  case 0x4B46: return "KDGKBENT";
  case 0x4B47: return "KDSKBENT";
  case 0x4B49: return "KDSKBSENT";
  case 0x4B4B: return "KDSKBDIACR";
  case 0x4BFB: return "KDSKBDIACRUC";
  case 0x4B70: return "GIO_CMAP";
  case 0x4B71: return "PIO_CMAP";
  case 0x4B72: return "KDFONTOP";

  /* Block storage */
  case 0x0301: return "HDIO_GETGEO";
  case 0x1260: return "BLKGETSIZE";
  case 0x1268: return "BLKSSZGET";
  case 0x1272:
  case 0x80081272: return "BLKGETSIZE64";
  case 0x1277: return "BLKDISCARD";

  /* Socket */
  case 0x8910: return "SIOCGIFNAME";
  case 0x8912: return "SIOCGIFCONF";
  case 0x8913: return "SIOCGIFFLAGS";
  case 0x8914: return "SIOCSIFFLAGS";
  case 0x8915: return "SIOCGIFADDR";
  case 0x891B: return "SIOCGIFNETMASK";
  case 0x8927: return "SIOCGIFHWADDR";
  case 0x8933: return "SIOCGIFINDEX";
  case 0x8946: return "SIOCETHTOOL";
  case 0x8947: return "SIOCGMIIPHY";
  case 0x8B07: return "SIOCGIWMODE";

  /* DRM */
  case 0xC0106400: return "DRM_IOCTL_VERSION";
  case 0xC0046402: return "DRM_IOCTL_GET_MAGIC";
  case 0x0000641E: return "DRM_IOCTL_SET_MASTER";
  case 0x0000641F: return "DRM_IOCTL_DROP_MASTER";
  case 0xC04064A0: return "DRM_IOCTL_MODE_GETRESOURCES";
  case 0xC06864A1: return "DRM_IOCTL_MODE_GETCRTC";
  case 0xC06864A2: return "DRM_IOCTL_MODE_SETCRTC";
  case 0xC05064A6: return "DRM_IOCTL_MODE_GETCONNECTOR";
  case 0xC01864A7: return "DRM_IOCTL_MODE_GETPROPERTY";
  case 0xC04064B2: return "DRM_IOCTL_MODE_CREATE_DUMB";
  case 0xC02064B3: return "DRM_IOCTL_MODE_MAP_DUMB";
  case 0xC01064B4: return "DRM_IOCTL_MODE_DESTROY_DUMB";
  case 0xC03864B8: return "DRM_IOCTL_MODE_ATOMIC";
  case 0xC01064C7: return "DRM_IOCTL_MODE_LIST_LESSEES";
  case 0xC00864D0: return "DRM_IOCTL_MODE_CLOSEFB";
  case 0xC0106443: return "DRM_IOCTL_VIRTGPU_GETPARAM";
  case 0xC0186449: return "DRM_IOCTL_VIRTGPU_GET_CAPS";

  /* Evdev */
  case 0x80044501: return "EVIOCGVERSION";
  case 0x80084502: return "EVIOCGID";
  case 0x40044590: return "EVIOCGRAB";
  case 0x40044591: return "EVIOCREVOKE";

  /* File / FS */
  case 0x40049409: return "FICLONE/BTRFS_IOC_CLONE";
  case 0x4020940D: return "FICLONERANGE";
  case 0x81009431: return "BTRFS_IOC_GET_FSLABEL";
  case 0x41009432: return "BTRFS_IOC_SET_FSLABEL";
  default: return NULL;
  }
}

static void sysdiag_decode_ioctl_name(uint32_t req, char *out, size_t outsz) {
  const char *known = sysdiag_lookup_ioctl_name(req);
  if (known) {
    strncpy(out, known, outsz - 1);
    out[outsz - 1] = '\0';
    return;
  }

  /* Linux ioctl encoding: dir:2, size:14, type:8, nr:8 */
  uint8_t type = (req >> 8) & 0xff;
  uint8_t nr = req & 0xff;
  uint32_t size = (req >> 16) & 0x3fff;
  uint32_t dir = (req >> 30) & 0x3;

  const char *dir_str = (dir == 0) ? "IO" : ((dir == 1) ? "IOW" : ((dir == 2) ? "IOR" : "IOWR"));
  char type_char = (type >= 0x20 && type <= 0x7E) ? (char)type : '?';

  /* Format into out */
  char tmp[64];
  size_t p = 0;
  const char *prefix = "_";
  while (*prefix && p < sizeof(tmp) - 1) tmp[p++] = *prefix++;
  const char *d = dir_str;
  while (*d && p < sizeof(tmp) - 1) tmp[p++] = *d++;
  tmp[p++] = '(';
  tmp[p++] = '\'';
  tmp[p++] = type_char;
  tmp[p++] = '\'';
  tmp[p++] = ',';
  tmp[p++] = '0';
  tmp[p++] = 'x';

  /* hex nr */
  const char *hex = "0123456789ABCDEF";
  tmp[p++] = hex[(nr >> 4) & 0xF];
  tmp[p++] = hex[nr & 0xF];
  if (size > 0 && p < sizeof(tmp) - 10) {
    tmp[p++] = ',';
    tmp[p++] = 's';
    tmp[p++] = 'z';
    tmp[p++] = '=';
    char sdigits[8];
    int nd = 0;
    uint32_t s = size;
    do { sdigits[nd++] = (char)('0' + (s % 10)); s /= 10; } while (s && nd < 7);
    while (nd > 0 && p < sizeof(tmp) - 2) tmp[p++] = sdigits[--nd];
  }
  tmp[p++] = ')';
  tmp[p] = '\0';

  strncpy(out, tmp, outsz - 1);
  out[outsz - 1] = '\0';
}

const char *sysdiag_lookup_errno_name(int64_t err) {
  int e = (int)(err < 0 ? -err : err);
  switch (e) {
  case 1: return "EPERM";
  case 2: return "ENOENT";
  case 3: return "ESRCH";
  case 4: return "EINTR";
  case 5: return "EIO";
  case 6: return "ENXIO";
  case 7: return "E2BIG";
  case 8: return "ENOEXEC";
  case 9: return "EBADF";
  case 10: return "ECHILD";
  case 11: return "EAGAIN";
  case 12: return "ENOMEM";
  case 13: return "EACCES";
  case 14: return "EFAULT";
  case 16: return "EBUSY";
  case 17: return "EEXIST";
  case 18: return "EXDEV";
  case 19: return "ENODEV";
  case 20: return "ENOTDIR";
  case 21: return "EISDIR";
  case 22: return "EINVAL";
  case 23: return "ENFILE";
  case 24: return "EMFILE";
  case 25: return "ENOTTY";
  case 26: return "ETXTBSY";
  case 27: return "EFBIG";
  case 28: return "ENOSPC";
  case 29: return "ESPIPE";
  case 30: return "EROFS";
  case 31: return "EMLINK";
  case 32: return "EPIPE";
  case 33: return "EDOM";
  case 34: return "ERANGE";
  case 36: return "ENAMETOOLONG";
  case 38: return "ENOSYS";
  case 39: return "ENOTEMPTY";
  case 40: return "ELOOP";
  case 88: return "ENOTSOCK";
  case 90: return "EMSGSIZE";
  case 91: return "EPROTOTYPE";
  case 92: return "ENOPROTOOPT";
  case 93: return "EPROTONOSUPPORT";
  case 95: return "EOPNOTSUPP";
  case 97: return "EAFNOSUPPORT";
  case 98: return "EADDRINUSE";
  case 99: return "EADDRNOTAVAIL";
  case 100: return "ENETDOWN";
  case 101: return "ENETUNREACH";
  case 104: return "ECONNRESET";
  case 105: return "ENOBUFS";
  case 106: return "EISCONN";
  case 107: return "ENOTCONN";
  case 110: return "ETIMEDOUT";
  case 111: return "ECONNREFUSED";
  case 115: return "EINPROGRESS";
  default: return NULL;
  }
}

void sysdiag_init(void) {
  spinlock_acquire(&g_sysdiag_lock);
  memset(g_syscall_misses, 0, sizeof(g_syscall_misses));
  g_syscall_miss_count = 0;
  g_syscall_miss_total_calls = 0;

  memset(g_ioctl_misses, 0, sizeof(g_ioctl_misses));
  g_ioctl_miss_count = 0;
  g_ioctl_miss_total_calls = 0;

  memset(g_feature_misses, 0, sizeof(g_feature_misses));
  g_feature_miss_count = 0;
  g_feature_miss_total_calls = 0;

  memset(g_fs_misses, 0, sizeof(g_fs_misses));
  g_fs_miss_count = 0;
  g_fs_miss_total_calls = 0;

  memset(g_syscall_errors, 0, sizeof(g_syscall_errors));
  g_syscall_error_count = 0;
  g_syscall_error_total_calls = 0;
  g_syscall_error_evictions = 0;
  memset(g_seen_sig, 0, sizeof(g_seen_sig));
  memset(g_seen_repeats, 0, sizeof(g_seen_repeats));
  g_seen_total = 0;
  spinlock_release(&g_sysdiag_lock);
}

void sysdiag_record_missing_syscall(uint64_t syscall_num, struct thread *t,
                                    const struct syscall_regs *regs) {
  uint64_t now_ms = lapic_timer_get_ms();
  bool first_time = false;
  const char *name = syscall_get_name(syscall_num);

  spinlock_acquire(&g_sysdiag_lock);
  g_syscall_miss_total_calls++;

  sysdiag_syscall_entry_t *entry = NULL;
  for (size_t i = 0; i < g_syscall_miss_count; i++) {
    if (g_syscall_misses[i].used && g_syscall_misses[i].syscall_num == syscall_num) {
      entry = &g_syscall_misses[i];
      break;
    }
  }

  if (!entry && g_syscall_miss_count < SYSDIAG_MAX_SYSCALL_MISSES) {
    entry = &g_syscall_misses[g_syscall_miss_count++];
    entry->used = true;
    entry->syscall_num = syscall_num;
    strncpy(entry->name, name ? name : "unknown", sizeof(entry->name) - 1);
    entry->name[sizeof(entry->name) - 1] = '\0';
    entry->first_seen_ms = now_ms;
    entry->total_calls = 0;
    first_time = true;
  }

  if (entry) {
    entry->total_calls++;
    entry->last_seen_ms = now_ms;
    if (t) {
      entry->last_tgid = t->tgid;
      entry->last_tid = t->tid;
      strncpy(entry->comm, t->comm[0] ? t->comm : "?", sizeof(entry->comm) - 1);
      entry->comm[sizeof(entry->comm) - 1] = '\0';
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
  }
  spinlock_release(&g_sysdiag_lock);

  if (first_time) {
    kprintf(KLOG_CLR_YELLOW "[SYSDIAG] MISSING SYSCALL: #" KLOG_CLR_RESET
          "%llu (%s) called by comm='%s' pid=%u rip=0x%016llX\n",
          (unsigned long long)syscall_num, name ? name : "unknown",
          (t && t->comm[0]) ? t->comm : "?", t ? t->tgid : 0,
          (unsigned long long)(regs ? regs->rip : 0));
  }
}

void sysdiag_record_missing_ioctl(uint64_t fd, uint32_t request, uint64_t arg,
                                  struct thread *t, struct vfs_node *node,
                                  bool handler_called) {
  /* Filter out known benign probes (e.g. TCFLSH on evdev) */
  if (request == 0x540B && node &&
      (node->flags & FS_TYPE_MASK) == FS_CHARDEV &&
      (strcmp(node->name, "event0") == 0 || strcmp(node->name, "event1") == 0)) {
    return;
  }

  /* F2FS capability probing is expected to fail on regular non-F2FS files. */
  if (request == 0x8004F50C && node &&
      (node->flags & FS_TYPE_MASK) == FS_FILE)
    return;

  /* TIOCGPTN on a non-PTY descriptor: ENOTTY is the correct Linux answer
   * (isatty-style PTY detection by Electron/Chromium on stdio and log
   * files). Only PTY master nodes implement it; anything else reaching
   * here is a benign probe, not an unhandled ioctl. */
  if (request == 0x80045430)
    return;

  /* Wireless-extension probes (e.g. kdeconnectd SIOCGIWMODE on sockets).
   * No wireless hardware exists here; failure is expected. */
  if ((request & 0xFF00) == 0x8B00)
    return;

  /* parted/blkid probe every block device with floppy and CD-ROM ioctls;
   * ENOTTY is the expected Linux response on non-floppy/non-CDROM disks. */
  if (node && (node->flags & FS_TYPE_MASK) == FS_BLOCKDEV &&
      (request == 0x80280215 /* FDGETFDCSTAT */ ||
       request == 0x5331 /* CDROM_GET_CAPABILITY */ ||
       request == 0x5395 /* CDROM_LAST_WRITTEN */))
    return;

  uint64_t now_ms = lapic_timer_get_ms();
  bool first_time = false;
  const char *node_name = (node && node->name[0]) ? node->name : "anon";

  spinlock_acquire(&g_sysdiag_lock);
  g_ioctl_miss_total_calls++;

  sysdiag_ioctl_entry_t *entry = NULL;
  for (size_t i = 0; i < g_ioctl_miss_count; i++) {
    if (g_ioctl_misses[i].used && g_ioctl_misses[i].request == request &&
        strcmp(g_ioctl_misses[i].node_name, node_name) == 0) {
      entry = &g_ioctl_misses[i];
      break;
    }
  }

  if (!entry && g_ioctl_miss_count < SYSDIAG_MAX_IOCTL_MISSES) {
    entry = &g_ioctl_misses[g_ioctl_miss_count++];
    entry->used = true;
    entry->request = request;
    sysdiag_decode_ioctl_name(request, entry->name, sizeof(entry->name));
    strncpy(entry->node_name, node_name, sizeof(entry->node_name) - 1);
    entry->node_name[sizeof(entry->node_name) - 1] = '\0';
    entry->node_type = node ? (node->flags & FS_TYPE_MASK) : 0;
    entry->first_seen_ms = now_ms;
    entry->total_calls = 0;
    first_time = true;
  }

  if (entry) {
    entry->total_calls++;
    entry->last_seen_ms = now_ms;
    entry->fd = fd;
    entry->last_arg = arg;
    entry->handler_called = handler_called;
    if (t) {
      entry->last_tgid = t->tgid;
      entry->last_tid = t->tid;
      strncpy(entry->comm, t->comm[0] ? t->comm : "?", sizeof(entry->comm) - 1);
      entry->comm[sizeof(entry->comm) - 1] = '\0';
    }
  }
  spinlock_release(&g_sysdiag_lock);

  if (first_time) {
    char name_buf[48];
    sysdiag_decode_ioctl_name(request, name_buf, sizeof(name_buf));
    kprintf(KLOG_CLR_YELLOW "[SYSDIAG] UNHANDLED IOCTL: " KLOG_CLR_RESET
          "0x%08X (%s) node='%s' comm='%s' pid=%u arg=0x%016llX %s\n",
          request, name_buf, node_name,
          (t && t->comm[0]) ? t->comm : "?", t ? t->tgid : 0,
          (unsigned long long)arg,
          handler_called ? "[returned ENOTTY]" : "[no handler]");
  }
}

void sysdiag_record_unimplemented_feature(const char *subsystem,
                                          const char *feature, struct thread *t,
                                          int64_t error_code) {
  uint64_t now_ms = lapic_timer_get_ms();
  bool first_time = false;

  spinlock_acquire(&g_sysdiag_lock);
  g_feature_miss_total_calls++;

  sysdiag_feature_entry_t *entry = NULL;
  for (size_t i = 0; i < g_feature_miss_count; i++) {
    if (g_feature_misses[i].used &&
        strcmp(g_feature_misses[i].subsystem, subsystem ? subsystem : "?") == 0 &&
        strcmp(g_feature_misses[i].feature, feature ? feature : "?") == 0) {
      entry = &g_feature_misses[i];
      break;
    }
  }

  if (!entry && g_feature_miss_count < SYSDIAG_MAX_FEATURE_MISSES) {
    entry = &g_feature_misses[g_feature_miss_count++];
    entry->used = true;
    strncpy(entry->subsystem, subsystem ? subsystem : "?", sizeof(entry->subsystem) - 1);
    entry->subsystem[sizeof(entry->subsystem) - 1] = '\0';
    strncpy(entry->feature, feature ? feature : "?", sizeof(entry->feature) - 1);
    entry->feature[sizeof(entry->feature) - 1] = '\0';
    entry->first_seen_ms = now_ms;
    entry->total_calls = 0;
    first_time = true;
  }

  if (entry) {
    entry->total_calls++;
    entry->last_seen_ms = now_ms;
    entry->return_code = error_code;
    if (t) {
      entry->last_tgid = t->tgid;
      entry->last_tid = t->tid;
      strncpy(entry->comm, t->comm[0] ? t->comm : "?", sizeof(entry->comm) - 1);
      entry->comm[sizeof(entry->comm) - 1] = '\0';
    }
  }
  spinlock_release(&g_sysdiag_lock);

  if (first_time) {
    kprintf(KLOG_CLR_YELLOW "[SYSDIAG] UNIMPLEMENTED FEATURE: " KLOG_CLR_RESET
          "%s::%s called by comm='%s' pid=%u ret=%lld\n",
          subsystem ? subsystem : "?", feature ? feature : "?",
          (t && t->comm[0]) ? t->comm : "?", t ? t->tgid : 0,
          (long long)error_code);
  }
}

void sysdiag_record_missing_fs_node(const char *path, struct thread *t,
                                    int64_t error_code, const char *op) {
  if (!path || !path[0]) return;
  // Ignore query to /proc/sysdiag itself
  if (strcmp(path, "/proc/sysdiag") == 0) return;

  uint64_t now_ms = lapic_timer_get_ms();
  bool first_time = false;
  const char *comm = (t && t->comm[0]) ? t->comm : "?";

  spinlock_acquire(&g_sysdiag_lock);
  g_fs_miss_total_calls++;

  sysdiag_fs_entry_t *entry = NULL;
  for (size_t i = 0; i < g_fs_miss_count; i++) {
    if (g_fs_misses[i].used &&
        strcmp(g_fs_misses[i].path, path) == 0 &&
        strcmp(g_fs_misses[i].op, op ? op : "?") == 0) {
      entry = &g_fs_misses[i];
      break;
    }
  }

  if (!entry && g_fs_miss_count < SYSDIAG_MAX_FS_MISSES) {
    entry = &g_fs_misses[g_fs_miss_count++];
    entry->used = true;
    strncpy(entry->path, path, sizeof(entry->path) - 1);
    entry->path[sizeof(entry->path) - 1] = '\0';
    strncpy(entry->op, op ? op : "?", sizeof(entry->op) - 1);
    entry->op[sizeof(entry->op) - 1] = '\0';
    strncpy(entry->comm, comm, sizeof(entry->comm) - 1);
    entry->comm[sizeof(entry->comm) - 1] = '\0';
    entry->first_seen_ms = now_ms;
    entry->total_calls = 0;
    first_time = true;
  }

  if (entry) {
    entry->total_calls++;
    entry->last_seen_ms = now_ms;
    entry->error_code = error_code;
    if (t) {
      entry->last_tgid = t->tgid;
      entry->last_tid = t->tid;
      strncpy(entry->comm, comm, sizeof(entry->comm) - 1);
      entry->comm[sizeof(entry->comm) - 1] = '\0';
    }
  }
  spinlock_release(&g_sysdiag_lock);

  if (first_time) {
    const char *ename = sysdiag_lookup_errno_name(error_code);
    kprintf(KLOG_CLR_YELLOW "[SYSDIAG] MISSING PSEUDO-FS: " KLOG_CLR_RESET
          "op='%s' path='%s' comm='%s' pid=%u ret=%lld%s%s%s\n",
          op ? op : "?", path, comm, t ? t->tgid : 0,
          (long long)error_code, ename ? " (" : "", ename ? ename : "",
          ename ? ")" : "");
  }
}
