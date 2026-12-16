#include "drivers/storage/loop.h"
#include "drivers/storage/block.h"
#include "arch/uaccess.h"
#include "console/klog.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/fs/devfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/vfs.h>
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <linux/errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOOP_MAX_DEVICES 8
#define LOOP_DEFAULT_BLOCK_SIZE 512
#define LO_NAME_SIZE 64
#define LO_KEY_SIZE 32

#define LO_FLAGS_READ_ONLY 1
#define LO_FLAGS_AUTOCLEAR 4
#define LO_FLAGS_PARTSCAN 8
#define LO_FLAGS_DIRECT_IO 16

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define LOOP_SET_STATUS 0x4C02
#define LOOP_GET_STATUS 0x4C03
#define LOOP_SET_STATUS64 0x4C04
#define LOOP_GET_STATUS64 0x4C05
#define LOOP_CHANGE_FD 0x4C06
#define LOOP_SET_CAPACITY 0x4C07
#define LOOP_SET_DIRECT_IO 0x4C08
#define LOOP_SET_BLOCK_SIZE 0x4C09
#define LOOP_CONFIGURE 0x4C0A

#define LOOP_CTL_ADD 0x4C80
#define LOOP_CTL_REMOVE 0x4C81
#define LOOP_CTL_GET_FREE 0x4C82

struct loop_info64 {
  uint64_t lo_device;
  uint64_t lo_inode;
  uint64_t lo_rdevice;
  uint64_t lo_offset;
  uint64_t lo_sizelimit;
  uint32_t lo_number;
  uint32_t lo_encrypt_type;
  uint32_t lo_encrypt_key_size;
  uint32_t lo_flags;
  uint8_t lo_file_name[LO_NAME_SIZE];
  uint8_t lo_crypt_name[LO_NAME_SIZE];
  uint8_t lo_encrypt_key[LO_KEY_SIZE];
  uint64_t lo_init[2];
};

struct loop_config {
  uint32_t fd;
  uint32_t block_size;
  struct loop_info64 info;
  uint64_t __reserved[8];
};

/* Old 64-bit ABI.  On x86_64 Linux __kernel_old_dev_t and unsigned long are
 * both 8 bytes, giving sizeof(struct loop_info) == 168. */
struct loop_info_old {
  int32_t lo_number;
  int32_t __pad0;
  uint64_t lo_device;
  uint64_t lo_inode;
  uint64_t lo_rdevice;
  int32_t lo_offset;
  int32_t lo_encrypt_type;
  int32_t lo_encrypt_key_size;
  int32_t lo_flags;
  char lo_name[LO_NAME_SIZE];
  uint8_t lo_encrypt_key[LO_KEY_SIZE];
  uint64_t lo_init[2];
  char reserved[4];
};

_Static_assert(sizeof(struct loop_info64) == 232, "loop_info64 ABI");
_Static_assert(sizeof(struct loop_config) == 304, "loop_config ABI");
_Static_assert(sizeof(struct loop_info_old) == 168, "loop_info ABI");

typedef struct loop_device {
  struct block_device *bdev;
  uint32_t index;
  spinlock_t lock;
  bool active;
  vfs_node_t *backing; /* owned reference while active */
  uint64_t backing_size;
  uint64_t offset;
  uint64_t sizelimit;
  uint32_t block_size;
  uint32_t flags;
  bool read_only;
  uint64_t backing_inode;
  char file_name[LO_NAME_SIZE];
} loop_device_t;

static loop_device_t *loop_devices[LOOP_MAX_DEVICES];
static bool loop_initialized;

static bool loop_valid_block_size(uint32_t bs) {
  return bs == 512 || bs == 1024 || bs == 2048 || bs == 4096;
}

static int loop_copy_from_user(void *dst, uint64_t src, size_t size) {
  if (!src || !is_user_range((const void *)src, size))
    return -14;
  return copy_from_user(dst, (const void *)src, size) == 0 ? 0 : -14;
}

static int loop_copy_to_user(uint64_t dst, const void *src, size_t size) {
  if (!dst || !is_user_range((const void *)dst, size))
    return -14;
  return copy_to_user((void *)dst, src, size) == 0 ? 0 : -14;
}

static uint64_t loop_capacity_locked(const loop_device_t *lo) {
  if (!lo->backing || lo->block_size == 0 || lo->offset > lo->backing_size)
    return 0;
  uint64_t avail = lo->backing_size - lo->offset;
  if (lo->sizelimit && lo->sizelimit < avail)
    avail = lo->sizelimit;
  return (avail / lo->block_size) * lo->block_size;
}

static int loop_zero_region(uint8_t *dst, uint32_t len, bool user_dst) {
  if (len == 0)
    return 0;
  if (user_dst)
    return clear_user(dst, len) == 0 ? 0 : -1;
  memset(dst, 0, len);
  return 0;
}

/* Backing files are read through VFS with kernel bounce buffers when the loop
 * caller passed a user pointer. */
static int loop_backing_read(vfs_node_t *backing, uint64_t file_off,
                             uint32_t len, uint8_t *dst, uint64_t valid_end) {
  const uint32_t chunk_max = 64u * 1024u;
  bool user_dst = is_user_ptr((uint64_t)dst);
  uint8_t *bounce = NULL;
  if (user_dst) {
    bounce = kmalloc(chunk_max);
    if (!bounce)
      return -1;
  }

  int rc = 0;
  uint32_t done = 0;
  while (done < len) {
    uint32_t chunk = len - done;
    if (chunk > chunk_max)
      chunk = chunk_max;
    uint64_t pos = file_off + done;
    uint8_t *out = user_dst ? bounce : dst + done;
    uint32_t readable = 0;
    if (pos < valid_end) {
      uint64_t avail = valid_end - pos;
      readable = chunk;
      if (avail < readable)
        readable = (uint32_t)avail;
    }
    if (readable) {
      uint32_t got = vfs_read(backing, pos, readable, out);
      if ((int32_t)got < 0) {
        rc = -1;
        break;
      }
      if (got < readable && loop_zero_region(out + got, readable - got,
                                             false) != 0) {
        rc = -1;
        break;
      }
    }
    if (readable < chunk &&
        loop_zero_region(out + readable, chunk - readable, false) != 0) {
      rc = -1;
      break;
    }
    if (user_dst && copy_to_user(dst + done, out, chunk) != 0) {
      rc = -1;
      break;
    }
    done += chunk;
  }
  kfree(bounce);
  return rc;
}

static int loop_backing_write(vfs_node_t *backing, uint64_t file_off,
                              uint32_t len, const void *src) {
  const uint32_t chunk_max = 64u * 1024u;
  bool user_src = is_user_ptr((uint64_t)src);
  uint8_t *bounce = NULL;
  if (user_src) {
    bounce = kmalloc(chunk_max);
    if (!bounce)
      return -1;
  }

  int rc = 0;
  uint32_t done = 0;
  while (done < len) {
    uint32_t chunk = len - done;
    if (chunk > chunk_max)
      chunk = chunk_max;
    uint8_t *buf;
    if (user_src) {
      if (copy_from_user(bounce, (const uint8_t *)src + done, chunk) != 0) {
        rc = -1;
        break;
      }
      buf = bounce;
    } else {
      buf = (uint8_t *)src + done;
    }
    uint32_t got = vfs_write(backing, file_off + done, chunk, buf);
    if ((int32_t)got < 0 || got != chunk) {
      rc = -1;
      break;
    }
    done += chunk;
  }
  kfree(bounce);
  return rc;
}

static int loop_read(struct block_device *dev, uint64_t lba, uint32_t count,
                     void *buf) {
  if (!dev || !dev->driver_data || !buf || count == 0)
    return -1;
  loop_device_t *lo = (loop_device_t *)dev->driver_data;
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing || lo->block_size == 0) {
    spinlock_release(&lo->lock);
    return -1;
  }
  uint64_t capacity = loop_capacity_locked(lo);
  uint64_t total_sectors = capacity / lo->block_size;
  if (lba >= total_sectors || (uint64_t)count > total_sectors - lba) {
    spinlock_release(&lo->lock);
    return -1;
  }
  uint64_t len64 = (uint64_t)count * lo->block_size;
  if (len64 > UINT32_MAX) {
    spinlock_release(&lo->lock);
    return -1;
  }
  vfs_node_t *backing = lo->backing;
  vfs_node_ref(backing);
  uint64_t file_off = lo->offset + lba * lo->block_size;
  uint64_t valid_end = lo->offset + capacity;
  spinlock_release(&lo->lock);

  int rc = loop_backing_read(backing, file_off, (uint32_t)len64,
                             (uint8_t *)buf, valid_end);
  vfs_close(backing);
  if (rc == 0)
    block_stat_read(dev, count);
  return rc;
}

static int loop_write(struct block_device *dev, uint64_t lba, uint32_t count,
                      const void *buf) {
  if (!dev || !dev->driver_data || !buf || count == 0)
    return -1;
  loop_device_t *lo = (loop_device_t *)dev->driver_data;
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing || lo->read_only ||
      lo->block_size == 0) {
    spinlock_release(&lo->lock);
    return -1;
  }
  uint64_t capacity = loop_capacity_locked(lo);
  uint64_t total_sectors = capacity / lo->block_size;
  if (lba >= total_sectors || (uint64_t)count > total_sectors - lba) {
    spinlock_release(&lo->lock);
    return -1;
  }
  uint64_t len64 = (uint64_t)count * lo->block_size;
  if (len64 > UINT32_MAX) {
    spinlock_release(&lo->lock);
    return -1;
  }
  vfs_node_t *backing = lo->backing;
  vfs_node_ref(backing);
  uint64_t file_off = lo->offset + lba * lo->block_size;
  spinlock_release(&lo->lock);

  int rc = loop_backing_write(backing, file_off, (uint32_t)len64, buf);
  vfs_close(backing);
  if (rc == 0)
    block_stat_write(dev, count);
  return rc;
}

static void loop_publish_device_state(loop_device_t *lo) {
  struct block_device *dev = lo->bdev;
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing) {
    dev->sector_size = lo->block_size ? lo->block_size
                                      : LOOP_DEFAULT_BLOCK_SIZE;
    dev->total_sectors = 0;
    dev->read_only = true;
    dev->write_sectors = NULL;
    spinlock_release(&lo->lock);
    block_update_capacity(dev);
    return;
  }
  uint64_t capacity = loop_capacity_locked(lo);
  dev->sector_size = lo->block_size;
  dev->total_sectors = capacity / lo->block_size;
  dev->read_only = lo->read_only;
  dev->write_sectors = lo->read_only ? NULL : loop_write;
  dev->write_sectors_fua = NULL;
  spinlock_release(&lo->lock);
  block_update_capacity(dev);
}

static int loop_configure_device(loop_device_t *lo, int fd,
                                 uint32_t requested_block_size,
                                 const struct loop_info64 *info) {
  if (!lo || !lo->bdev)
    return -ENODEV;
  if (fd < 0)
    return -EBADF;
  if (block_is_mounted(lo->bdev))
    return -EBUSY;

  uint32_t block_size = requested_block_size
                            ? requested_block_size
                            : (lo->block_size ? lo->block_size
                                              : LOOP_DEFAULT_BLOCK_SIZE);
  if (!loop_valid_block_size(block_size))
    return -EINVAL;

  struct thread *t = sched_get_current();
  if (!t)
    return -ESRCH;
  uint32_t fd_flags = 0;
  vfs_node_t *backing = fd_node_get_with_flags(t, (uint64_t)fd, &fd_flags);
  if (!backing)
    return -EBADF;

  int rc = 0;
  if ((backing->flags & FS_TYPE_MASK) != FS_FILE) {
    rc = -EINVAL;
    goto fail;
  }
  uint32_t access = fd_flags & O_ACCMODE;
  if (access == O_WRONLY) {
    rc = -EACCES;
    goto fail;
  }

  uint64_t fsize = vfs_size(backing);
  uint64_t offset = info ? info->lo_offset : 0;
  uint64_t sizelimit = info ? info->lo_sizelimit : 0;
  if (offset > fsize) {
    rc = -EINVAL;
    goto fail;
  }

  uint32_t in_flags = info ? info->lo_flags : 0;
  uint32_t flags = in_flags &
                   (LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR |
                    LO_FLAGS_PARTSCAN | LO_FLAGS_DIRECT_IO);
  bool backing_writable =
      access == O_RDWR && !vfs_mount_readonly(backing) &&
      ((backing->io64 && backing->io64->write) || backing->write);
  bool read_only = !backing_writable || (flags & LO_FLAGS_READ_ONLY);
  if (read_only)
    flags |= LO_FLAGS_READ_ONLY;
  else
    flags &= ~LO_FLAGS_READ_ONLY;

  spinlock_acquire(&lo->lock);
  if (lo->active || lo->backing) {
    spinlock_release(&lo->lock);
    rc = -EBUSY;
    goto fail;
  }
  lo->backing = backing; /* transfer fd_node_get's reference */
  backing = NULL;
  lo->active = true;
  lo->backing_size = fsize;
  lo->offset = offset;
  lo->sizelimit = sizelimit;
  lo->block_size = block_size;
  lo->flags = flags;
  lo->read_only = read_only;
  lo->backing_inode = lo->backing->inode;
  memset(lo->file_name, 0, sizeof(lo->file_name));
  if (info && info->lo_file_name[0]) {
    memcpy(lo->file_name, info->lo_file_name, LO_NAME_SIZE - 1);
    lo->file_name[LO_NAME_SIZE - 1] = '\0';
  }
  spinlock_release(&lo->lock);

  loop_publish_device_state(lo);
  return 0;

fail:
  if (backing)
    vfs_close(backing);
  return rc;
}

static int loop_detach(loop_device_t *lo) {
  if (!lo || !lo->bdev)
    return -ENODEV;
  if (block_is_mounted(lo->bdev))
    return -EBUSY;
  vfs_node_t *backing = NULL;
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing) {
    spinlock_release(&lo->lock);
    return -ENXIO;
  }
  backing = lo->backing;
  lo->backing = NULL;
  lo->active = false;
  lo->backing_size = 0;
  lo->offset = 0;
  lo->sizelimit = 0;
  lo->block_size = LOOP_DEFAULT_BLOCK_SIZE;
  lo->flags = 0;
  lo->read_only = true;
  lo->backing_inode = 0;
  lo->file_name[0] = '\0';
  spinlock_release(&lo->lock);
  vfs_close(backing);
  loop_publish_device_state(lo);
  return 0;
}

static int loop_set_status64(loop_device_t *lo,
                             const struct loop_info64 *info) {
  if (!lo || !lo->bdev || !info)
    return -EINVAL;
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing) {
    spinlock_release(&lo->lock);
    return -ENXIO;
  }
  if (info->lo_offset > lo->backing_size) {
    spinlock_release(&lo->lock);
    return -EINVAL;
  }
  lo->offset = info->lo_offset;
  lo->sizelimit = info->lo_sizelimit;
  lo->flags = (lo->flags & ~(LO_FLAGS_AUTOCLEAR | LO_FLAGS_PARTSCAN)) |
              (info->lo_flags & (LO_FLAGS_AUTOCLEAR | LO_FLAGS_PARTSCAN));
  if (lo->read_only)
    lo->flags |= LO_FLAGS_READ_ONLY;
  if (info->lo_file_name[0]) {
    memcpy(lo->file_name, info->lo_file_name, LO_NAME_SIZE - 1);
    lo->file_name[LO_NAME_SIZE - 1] = '\0';
  }
  spinlock_release(&lo->lock);
  loop_publish_device_state(lo);
  return 0;
}

static int loop_get_status64(loop_device_t *lo, struct loop_info64 *info) {
  if (!lo || !lo->bdev || !info)
    return -EINVAL;
  memset(info, 0, sizeof(*info));
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing) {
    spinlock_release(&lo->lock);
    return -ENXIO;
  }
  info->lo_device = block_device_userspace_rdev(lo->bdev);
  info->lo_inode = lo->backing_inode;
  info->lo_rdevice = 0;
  info->lo_offset = lo->offset;
  info->lo_sizelimit = lo->sizelimit;
  info->lo_number = lo->index;
  info->lo_encrypt_type = 0;
  info->lo_encrypt_key_size = 0;
  info->lo_flags = lo->flags;
  memcpy(info->lo_file_name, lo->file_name, LO_NAME_SIZE);
  spinlock_release(&lo->lock);
  return 0;
}

static int loop_set_block_size(loop_device_t *lo, uint32_t block_size) {
  if (!lo || !lo->bdev || !loop_valid_block_size(block_size))
    return -EINVAL;
  spinlock_acquire(&lo->lock);
  lo->block_size = block_size;
  if (!lo->active) {
    lo->bdev->sector_size = block_size;
    lo->bdev->total_sectors = 0;
    spinlock_release(&lo->lock);
    block_update_capacity(lo->bdev);
    return 0;
  }
  spinlock_release(&lo->lock);
  loop_publish_device_state(lo);
  return 0;
}

static int loop_set_capacity(loop_device_t *lo) {
  if (!lo || !lo->bdev)
    return -ENODEV;
  spinlock_acquire(&lo->lock);
  if (!lo->active || !lo->backing) {
    spinlock_release(&lo->lock);
    return -ENXIO;
  }
  vfs_node_t *backing = lo->backing;
  vfs_node_ref(backing);
  spinlock_release(&lo->lock);

  uint64_t new_size = vfs_size(backing);
  spinlock_acquire(&lo->lock);
  if (!lo->active || lo->backing != backing) {
    spinlock_release(&lo->lock);
    vfs_close(backing);
    return -ENXIO;
  }
  if (lo->offset <= new_size)
    lo->backing_size = new_size;
  spinlock_release(&lo->lock);
  vfs_close(backing);
  loop_publish_device_state(lo);
  return 0;
}

static int loop_device_ioctl(struct block_device *dev, uint32_t cmd,
                             uint64_t arg) {
  if (!dev || !dev->driver_data)
    return -ENODEV;
  loop_device_t *lo = (loop_device_t *)dev->driver_data;
  switch (cmd) {
  case LOOP_SET_FD:
    return loop_configure_device(lo, (int)(uint32_t)arg,
                                 LOOP_DEFAULT_BLOCK_SIZE, NULL);
  case LOOP_CLR_FD:
    return loop_detach(lo);
  case LOOP_CONFIGURE: {
    struct loop_config cfg;
    int rc = loop_copy_from_user(&cfg, arg, sizeof(cfg));
    if (rc)
      return rc;
    return loop_configure_device(lo, (int)cfg.fd, cfg.block_size, &cfg.info);
  }
  case LOOP_SET_STATUS64: {
    struct loop_info64 info;
    int rc = loop_copy_from_user(&info, arg, sizeof(info));
    if (rc)
      return rc;
    return loop_set_status64(lo, &info);
  }
  case LOOP_GET_STATUS64: {
    struct loop_info64 info;
    int rc = loop_get_status64(lo, &info);
    if (rc)
      return rc;
    return loop_copy_to_user(arg, &info, sizeof(info));
  }
  case LOOP_SET_STATUS: {
    struct loop_info_old old;
    int rc = loop_copy_from_user(&old, arg, sizeof(old));
    if (rc)
      return rc;
    struct loop_info64 info;
    memset(&info, 0, sizeof(info));
    info.lo_offset = (uint32_t)old.lo_offset;
    info.lo_flags = (uint32_t)old.lo_flags;
    memcpy(info.lo_file_name, old.lo_name, LO_NAME_SIZE);
    return loop_set_status64(lo, &info);
  }
  case LOOP_GET_STATUS: {
    struct loop_info64 info;
    int rc = loop_get_status64(lo, &info);
    if (rc)
      return rc;
    struct loop_info_old old;
    memset(&old, 0, sizeof(old));
    old.lo_number = (int32_t)info.lo_number;
    old.lo_device = info.lo_device;
    old.lo_inode = info.lo_inode;
    old.lo_rdevice = info.lo_rdevice;
    old.lo_offset = (int32_t)info.lo_offset;
    old.lo_flags = (int32_t)info.lo_flags;
    memcpy(old.lo_name, info.lo_file_name, LO_NAME_SIZE);
    return loop_copy_to_user(arg, &old, sizeof(old));
  }
  case LOOP_SET_CAPACITY:
    return loop_set_capacity(lo);
  case LOOP_SET_BLOCK_SIZE:
    return loop_set_block_size(lo, (uint32_t)arg);
  case LOOP_SET_DIRECT_IO:
    return arg <= 1 ? 0 : -EINVAL;
  default:
    return -ENOTTY;
  }
}

static int loop_control_ioctl(vfs_node_t *node, uint32_t cmd, uint64_t arg) {
  (void)node;
  switch (cmd) {
  case LOOP_CTL_GET_FREE:
    for (uint32_t i = 0; i < LOOP_MAX_DEVICES; i++) {
      loop_device_t *lo = loop_devices[i];
      if (!lo)
        continue;
      spinlock_acquire(&lo->lock);
      bool active = lo->active;
      spinlock_release(&lo->lock);
      if (!active)
        return (int)i;
    }
    return -ENXIO;
  case LOOP_CTL_ADD: {
    if (arg >= LOOP_MAX_DEVICES)
      return -ENXIO;
    loop_device_t *lo = loop_devices[arg];
    if (!lo)
      return -ENXIO;
    spinlock_acquire(&lo->lock);
    bool active = lo->active;
    spinlock_release(&lo->lock);
    return active ? -EEXIST : (int)arg;
  }
  case LOOP_CTL_REMOVE: {
    if (arg >= LOOP_MAX_DEVICES)
      return -ENXIO;
    loop_device_t *lo = loop_devices[arg];
    if (!lo)
      return -ENXIO;
    spinlock_acquire(&lo->lock);
    bool active = lo->active;
    spinlock_release(&lo->lock);
    return active ? -EBUSY : 0;
  }
  default:
    return -ENOTTY;
  }
}

void loop_init(void) {
  if (loop_initialized)
    return;
  loop_initialized = true;

  for (uint32_t i = 0; i < LOOP_MAX_DEVICES; i++) {
    loop_device_t *lo = kcalloc(1, sizeof(*lo));
    struct block_device *dev = kcalloc(1, sizeof(*dev));
    if (!lo || !dev) {
      kfree(lo);
      kfree(dev);
      break;
    }
    spinlock_init(&lo->lock);
    lo->index = i;
    lo->bdev = dev;
    lo->block_size = LOOP_DEFAULT_BLOCK_SIZE;
    lo->read_only = true;

    char name[16];
    snprintf(name, sizeof(name), "loop%u", i);
    strncpy(dev->name, name, sizeof(dev->name) - 1);
    dev->sector_size = LOOP_DEFAULT_BLOCK_SIZE;
    dev->total_sectors = 0;
    dev->read_sectors = loop_read;
    dev->write_sectors = NULL;
    dev->read_only = true;
    dev->driver_data = lo;
    dev->ioctl = loop_device_ioctl;
    dev->linux_major = 7;
    dev->linux_minor = i;

    if (block_register(dev) != 0) {
      kfree(lo);
      kfree(dev);
      break;
    }
    loop_devices[i] = lo;
  }

  vfs_node_t *ctl = kcalloc(1, sizeof(*ctl));
  if (ctl) {
    vfs_node_init(ctl);
    strcpy(ctl->name, "loop-control");
    ctl->flags = FS_CHARDEV | FS_PERSISTENT;
    ctl->mask = 0600;
    ctl->inode = (1u << 8) | 237u;
    ctl->ioctl = loop_control_ioctl;
    devfs_register_node("loop-control", ctl);
  }
  kprintf("[OK] Loop devices initialized (loop0-loop%u).\n",
          (unsigned)(LOOP_MAX_DEVICES - 1));
}
