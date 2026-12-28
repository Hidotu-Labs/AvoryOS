// sys_ioctl.c — ioctl syscall

#include "sys_ioctl_internal.h"

struct termios console_termios;
uint32_t console_foreground_pgid;

/* Keep one record per (device node, ioctl request), so GUI libraries that
 * repeatedly probe an unsupported ioctl produce a useful first report and
 * occasional counts instead of flooding serial output. */
#define IOCTL_MISS_SLOTS 128
struct ioctl_miss_record {
  uint32_t request;
  uint32_t node_hash;
  uint64_t calls;
  bool used;
};
static struct ioctl_miss_record ioctl_misses[IOCTL_MISS_SLOTS];
static spinlock_t ioctl_misses_lock = SPINLOCK_INIT;
static uint64_t ioctl_miss_overflow_calls;

static uint32_t ioctl_node_hash(const char *name) {
  uint32_t hash = 2166136261u;
  if (!name)
    return hash;
  while (*name) {
    hash = (hash ^ (uint8_t)*name++) * 16777619u;
  }
  return hash;
}

static const char *ioctl_request_name(uint32_t request) {
  switch (request) {
  case 0x82307201: return "VFAT_IOCTL_READDIR_BOTH";
  case 0x82307202: return "VFAT_IOCTL_READDIR_SHORT";
  case 0x0301: return "HDIO_GETGEO";
  case 0x540B: return "TCFLSH";
  case 0x8004F50C: return "F2FS_IOC_GET_FEATURES";
  case 0x80086601: return "FS_IOC_GETFLAGS";
  case 0x40086602: return "FS_IOC_SETFLAGS";
  case 0x5414: return "TIOCSWINSZ";
  case 0x541B: return "FIONREAD/TIOCINQ";
  case 0xC058FF0B: return "PIDFD_GET_INFO";
  case 0x80280215: return "FDGETFDCSTAT";
  case 0x5331: return "CDROM_GET_CAPABILITY";
  case 0x5395: return "CDROM_LAST_WRITTEN";
  case 0x541D: return "TIOCCONS";
  case 0x5456: return "TIOCGLCKTRMIOS";
  case 0x5457: return "TIOCSLCKTRMIOS";
  case 0x4B70: return "GIO_CMAP";
  case 0x4B71: return "PIO_CMAP";
  case 0x1260: return "BLKGETSIZE";
  case 0x1268: return "BLKSSZGET";
  case 0x1272:
  case 0x80081272: return "BLKGETSIZE64";
  case 0x8910: return "SIOCGIFNAME";
  case 0x8912: return "SIOCGIFCONF";
  case 0x8915: return "SIOCGIFADDR";
  case 0x8933: return "SIOCGIFINDEX";
  case 0x8946: return "SIOCETHTOOL";
  case 0x8B07: return "SIOCGIWMODE";
  case 0x80045430: return "TIOCGPTN";
  case 0x40045431: return "TIOCSPTLCK";
  case 0x80045432: return "TIOCGPTLCK";
  case 0xC0186449: return "DRM_IOCTL_VIRTGPU_GET_CAPS";
  case 0xC0106443: return "DRM_IOCTL_VIRTGPU_GETPARAM";
  case 0xC01064C7: return "DRM_IOCTL_MODE_LIST_LESSEES";
  case 0xC00864D0: return "DRM_IOCTL_MODE_CLOSEFB";
  case 0xC018643B: return "DRM_IOCTL_CRTC_GET_SEQUENCE";
  case 0xC018643C: return "DRM_IOCTL_CRTC_QUEUE_SEQUENCE";
  case 0x40049409: return "FICLONE/BTRFS_IOC_CLONE";
  case 0x4020940D: return "FICLONERANGE";
  case 0x81009431: return "BTRFS_IOC_GET_FSLABEL";
  case 0x41009432: return "BTRFS_IOC_SET_FSLABEL";
  default: return "unknown";
  }
}

static bool ioctl_miss_should_log(const char *node_name, uint32_t request,
                                 uint64_t *calls_out) {
  uint32_t node_hash = ioctl_node_hash(node_name);
  bool should_log = false;
  spinlock_acquire(&ioctl_misses_lock);
  struct ioctl_miss_record *free_record = NULL;
  for (size_t i = 0; i < IOCTL_MISS_SLOTS; i++) {
    struct ioctl_miss_record *record = &ioctl_misses[i];
    if (record->used && record->request == request &&
        record->node_hash == node_hash) {
      record->calls++;
      *calls_out = record->calls;
      should_log = record->calls == 1 || (record->calls % 256) == 0;
      spinlock_release(&ioctl_misses_lock);
      return should_log;
    }
    if (!record->used && !free_record)
      free_record = record;
  }
  if (free_record) {
    free_record->used = true;
    free_record->request = request;
    free_record->node_hash = node_hash;
    free_record->calls = 1;
    *calls_out = 1;
    should_log = true;
  } else {
    ioctl_miss_overflow_calls++;
    *calls_out = ioctl_miss_overflow_calls;
    should_log = ioctl_miss_overflow_calls == 1 ||
                 (ioctl_miss_overflow_calls % 256) == 0;
  }
  spinlock_release(&ioctl_misses_lock);
  return should_log;
}

void ioctl_log_unhandled(struct thread *thread, uint64_t fd,
                                uint32_t request, uint64_t arg,
                                vfs_node_t *node, bool handler_called) {
  sysdiag_record_missing_ioctl(fd, request, arg, thread, node, handler_called);

  /* Xorg probes evdev descriptors with TCFLSH. It is a terminal-only ioctl,
   * and the evdev handler intentionally returns ENOTTY for this probe. */
  if (request == 0x540B && node &&
      (node->flags & FS_TYPE_MASK) == FS_CHARDEV &&
      (strcmp(node->name, "event0") == 0 ||
       strcmp(node->name, "event1") == 0))
    return;

  /* SQLite probes F2FS atomic-write support on ordinary database files.
   * ENOTTY is the correct answer on our non-F2FS filesystems. */
  if (request == 0x8004F50C && node &&
      (node->flags & FS_TYPE_MASK) == FS_FILE)
    return;

  /* TIOCGPTN on a non-PTY descriptor (Electron stdio/log isatty probe).
   * Only PTY masters implement it; ENOTTY elsewhere is correct Linux
   * behavior, not an unhandled ioctl. */
  if (request == 0x80045430)
    return;

  /* Wireless-extension probes (kdeconnectd checks SIOCGIWMODE on its
   * sockets). This machine has no wireless hardware, so failure is the
   * expected answer, not an unhandled ioctl. */
  if ((request & 0xFF00) == 0x8B00)
    return;

  /* parted/blkid probe every block device with floppy and CD-ROM ioctls;
   * ENOTTY is the expected Linux response on non-floppy/non-CDROM disks. */
  if (node && (node->flags & FS_TYPE_MASK) == FS_BLOCKDEV &&
      (request == 0x80280215 /* FDGETFDCSTAT */ ||
       request == 0x5331 /* CDROM_GET_CAPABILITY */ ||
       request == 0x5395 /* CDROM_LAST_WRITTEN */))
    return;

  uint64_t calls = 0;
  if (!ioctl_miss_should_log(node ? node->name : NULL, request, &calls))
    return;

  const char *comm = thread ? thread->comm : "?";
  const char *node_name = node && node->name[0] ? node->name : "<anonymous>";
  const char *path = FD_IN_RANGE(thread, fd) && thread->files->fd_paths &&
                             thread->files->fd_paths[fd]
                         ? thread->files->fd_paths[fd]->value
                         : NULL;
  kprintf("[IOCTL-MISS] comm=%s tid=%u tgid=%u fd=%llu node=%s node_type=%u path=%s request=0x%08X name=%s type=0x%02X nr=0x%02X dir=%u size=%u arg=0x%016llX result=-ENOTTY handler=%s occurrences=%llu\n",
        comm, thread ? thread->tid : 0, thread ? thread->tgid : 0,
        (unsigned long long)fd, node_name,
        node ? node->flags & FS_TYPE_MASK : 0, path ? path : "-", request,
        ioctl_request_name(request), (request >> 8) & 0xff, request & 0xff,
        (request >> 30) & 3, (request >> 16) & 0x3fff,
        (unsigned long long)arg,
        handler_called ? "present-returned-ENOTTY" : "absent",
        (unsigned long long)calls);
}

static int ioctl_arg_is_scalar(uint32_t request) {
  switch (request) {
  case 0x40044590: // EVIOCGRAB: _IOW('E', 0x90, int)
  case 0x40044591: // EVIOCREVOKE: _IOW('E', 0x91, int)
  case 0x80045705: // WDIOC_KEEPALIVE: _IOR('W', 5, int)
  case 0x40049409: // FICLONE / BTRFS_IOC_CLONE
    return 1;
  default:
    return 0;
  }
}
