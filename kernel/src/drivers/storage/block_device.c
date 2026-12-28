#include "block_internal.h"
static uint32_t next_minor = 0;

/* Drop every partition of `disk` so a rescan does not register duplicates.
 * Fails with -EBUSY, removing nothing, while any of them is mounted. */
static int block_drop_partitions(struct block_device *disk) {
  struct block_device *parts[BLOCK_MAX_DEVICES];
  int n = 0;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices; i++) {
    struct block_device *d = block_registered[i];
    if (d && block_is_partition(d) && partition_parent(d) == disk)
      parts[n++] = block_ref(d);
  }
  spinlock_release(&block_table_lock);

  int rc = 0;
  for (int i = 0; i < n && rc == 0; i++)
    if (block_is_mounted(parts[i]))
      rc = -16; // -EBUSY
  for (int i = 0; i < n; i++) {
    if (rc == 0)
      block_unregister(parts[i]);
    block_put(parts[i]);
  }
  return rc;
}

/* BLKPG (linux/blkpg.h): parted, sfdisk and partx add or drop single
 * partitions after rewriting the table instead of rescanning the disk. */
struct blkpg_ioctl_arg {
  int op;
  int flags;
  int datalen;
  void *data;
};

struct blkpg_partition {
  long long start;  /* bytes */
  long long length; /* bytes */
  int pno;
  char devname[64];
  char volname[64];
};

#define BLKPG_ADD_PARTITION 1
#define BLKPG_DEL_PARTITION 2
#define BLKPG_RESIZE_PARTITION 3

static int block_blkpg(struct block_device *disk, uint64_t arg) {
  if (block_is_partition(disk))
    return -22; // -EINVAL
  if (!vmm_is_user_addr_range_valid(arg, sizeof(struct blkpg_ioctl_arg)))
    return -14;
  struct blkpg_ioctl_arg a = *(struct blkpg_ioctl_arg *)arg;
  if (a.datalen < (int)sizeof(struct blkpg_partition) ||
      !vmm_is_user_addr_range_valid((uint64_t)a.data,
                                    sizeof(struct blkpg_partition)))
    return -14;
  struct blkpg_partition p = *(struct blkpg_partition *)a.data;
  if (p.pno <= 0)
    return -22;

  uint32_t ss = disk->sector_size ? disk->sector_size : 512;
  struct block_device *cur = block_find_partition(disk, p.pno);
  int rc = 0;
  switch (a.op) {
  case BLKPG_ADD_PARTITION:
    if (cur) {
      rc = -16; // -EBUSY: slot taken
      break;
    }
    if (p.start < 0 || p.length <= 0 || p.start % ss || p.length % ss) {
      rc = -22;
      break;
    }
    if (block_add_partition_ex(disk, p.pno, (uint64_t)p.start / ss,
                               (uint64_t)p.length / ss, NULL) != 0)
      rc = -22;
    break;
  case BLKPG_DEL_PARTITION:
    if (!cur) {
      rc = -6; // -ENXIO: parted treats this as "already gone"
      break;
    }
    if (block_is_mounted(cur)) {
      rc = -16;
      break;
    }
    block_unregister(cur);
    break;
  case BLKPG_RESIZE_PARTITION: {
    if (!cur) {
      rc = -6;
      break;
    }
    uint64_t start = ((struct partition_wrapper *)cur->driver_data)->start_lba;
    if (p.length <= 0 || p.length % ss || (uint64_t)p.start != start * ss) {
      rc = -22;
      break;
    }
    if (block_is_mounted(cur)) {
      rc = -16;
      break;
    }
    block_unregister(cur);
    if (block_add_partition_ex(disk, p.pno, start, (uint64_t)p.length / ss,
                               NULL) != 0)
      rc = -22;
    break;
  }
  default:
    rc = -22;
  }
  block_put(cur);
  return rc;
}

void block_scan_partitions(struct block_device *dev) {
  if (!dev)
    return;
  if (gpt_scan_partitions(dev) > 0)
    return;
  mbr_scan_partitions(dev);
}

/* Publish a block device as a /dev node.  devfs_register_node() is the
 * canonical registration path used by every other device: it records the node
 * so lookups stay valid and mounts it in the ramfs /dev directory.  Hand-rolling
 * ramfs_create()/vfs_finddir()/vfs_close() here used to free the node while it
 * was still linked in the directory. */
struct hd_geometry {
  unsigned char heads;
  unsigned char sectors;
  unsigned short cylinders;
  unsigned long start;
};

static int block_vfs_ioctl(struct vfs_node *node, uint32_t cmd, uint64_t arg) {
  struct block_device *dev = (struct block_device *)node->device;
  if (!dev)
    return -9; // -EBADF

  uint32_t sector_size = dev->sector_size ? dev->sector_size : 512;
  uint64_t total_sectors = dev->total_sectors;
  uint64_t total_bytes = total_sectors * sector_size;

  switch (cmd) {
  case 0x0301: { // HDIO_GETGEO
    struct hd_geometry *geo = (struct hd_geometry *)arg;
    if (!geo || !vmm_is_user_addr_range_valid(arg, sizeof(struct hd_geometry)))
      return -14; // -EFAULT

    geo->heads = 255;
    geo->sectors = 63;
    uint64_t cyl = total_sectors / (255 * 63);
    geo->cylinders = (cyl > 65535) ? 65535 : (unsigned short)cyl;

    uint64_t start_sect = 0;
    if (block_is_partition(dev)) {
      struct partition_wrapper *wrap =
          (struct partition_wrapper *)dev->driver_data;
      if (wrap)
        start_sect = wrap->start_lba;
    }
    geo->start = (unsigned long)start_sect;
    return 0;
  }

  case 0x1260: { // BLKGETSIZE (in 512-byte sectors, unsigned long *)
    unsigned long *out = (unsigned long *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned long)))
      return -14;
    *out = (unsigned long)(total_bytes / 512);
    return 0;
  }

  case 0x1272:
  case 0x80081272: { // BLKGETSIZE64 (in bytes, uint64_t *)
    uint64_t *out = (uint64_t *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(uint64_t)))
      return -14;
    *out = total_bytes;
    return 0;
  }

  case 0x1268: { // BLKSSZGET (logical sector size, int *)
    int *out = (int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    *out = (int)sector_size;
    return 0;
  }

  case 0x1270:
  case 0x126A:
  case 0x80081270: { // BLKBSZGET (block size, int * or size_t *)
    int *out = (int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    *out = (int)sector_size;
    return 0;
  }

  case 0x40081271:
  case 0x126B: { // BLKBSZSET
    return 0;
  }

  case 0x125E: { // BLKROGET (read only status, int *)
    int *out = (int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    *out = (dev->read_only || !dev->write_sectors) ? 1 : 0;
    return 0;
  }

  case 0x125D: { // BLKROSET (set read only status)
    return 0;
  }

  case 0x1278: { // BLKIOMIN (minimum I/O size, unsigned int *)
    unsigned int *out = (unsigned int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned int)))
      return -14;
    *out = sector_size;
    return 0;
  }

  case 0x1279: { // BLKIOOPT (optimal I/O size, unsigned int *)
    unsigned int *out = (unsigned int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned int)))
      return -14;
    *out = sector_size;
    return 0;
  }

  case 0x1276: { // BLKALIGNOFF (alignment offset, int *)
    int *out = (int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    *out = 0;
    return 0;
  }

  case 0x80041284:
  case 0x1284: { // BLKPBSZGET (physical block size, unsigned int *)
    unsigned int *out = (unsigned int *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned int)))
      return -14;
    *out = sector_size;
    return 0;
  }

  case 0x127E: { // BLKROTATIONAL (unsigned short *)
    unsigned short *out = (unsigned short *)arg;
    if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned short)))
      return -14;
    *out = 0; // Non-rotational
    return 0;
  }

  case 0x125F: { // BLKRRPART (re-read partition table)
    if (block_is_partition(dev))
      return -22; // -EINVAL on a partition
    int rc = block_drop_partitions(dev);
    if (rc == 0)
      block_scan_partitions(dev);
    return rc;
  }

  case 0x1269: // BLKPG
    return block_blkpg(dev, arg);

  case 0x1261: { // BLKFLSBUF (flush buffer cache)
    return block_flush(dev);
  }

  default:
    if (dev->ioctl)
      return dev->ioctl(dev, cmd, arg);
    return -25; // -ENOTTY
  }
}

/* Publish a block device as a /dev node.  devfs_register_node() is the
 * canonical registration path used by every other device: it records the node
 * so lookups stay valid and mounts it in the ramfs /dev directory.  Hand-rolling
 * ramfs_create()/vfs_finddir()/vfs_close() here used to free the node while it
 * was still linked in the directory. */
/* The /dev vnode's reference on its device.  Runs on the vnode's final
 * release, which after block_unregister() unlinks it is the last close. */
static void block_node_destroy(vfs_node_t *node) {
  block_put((struct block_device *)node->device);
  node->device = NULL;
}

static void block_publish_node(struct block_device *dev) {
  if (!fs_root || !dev || !devfs_is_ready())
    return;
  if (dev->published_root == (void *)fs_root)
    return; /* already in this root's /dev */

  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node)
    return;
  vfs_node_init(node);
  strncpy(node->name, dev->name, 127);
  node->flags = FS_BLOCKDEV;
  node->mask = 0600;
  node->length =
      dev->total_sectors * (dev->sector_size ? dev->sector_size : 512);
  node->device = block_ref(dev);
  node->destroy = block_node_destroy;
  node->read = block_vfs_read;
  node->write = block_vfs_write;
  node->ioctl = block_vfs_ioctl;
  /* stat() on /dev/<name> must report the same major:minor that
   * /sys/block, /proc/partitions and /proc/self/mountinfo advertise,
   * otherwise UDisks2/libmount cannot match the device to its mount and
   * Plasma's Disk Usage stays at 0 B. fill_kstat() reports inode verbatim
   * as st_rdev, so store the userspace dev_t encoding here. */
  node->inode = block_device_userspace_rdev(dev);

  devfs_register_node(dev->name, node);
  dev->published_root = (void *)fs_root;
}

uint32_t block_device_userspace_rdev(const struct block_device *dev) {
  if (!dev)
    return 0;
  uint32_t major = dev->linux_major;
  uint32_t minor = dev->linux_minor;
  return (minor & 0xffu) | (major << 8) | ((minor & ~0xffu) << 12);
}

struct block_device *block_get_by_name(const char *name) {
  if (!name || !*name)
    return NULL;
  /* Accept "/dev/nvme0n1p1" as well as bare "nvme0n1p1". */
  if (strncmp(name, "/dev/", 5) == 0)
    name += 5;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices; i++) {
    struct block_device *dev = block_registered[i];
    if (dev && strcmp(dev->name, name) == 0) {
      block_ref(dev);
      spinlock_release(&block_table_lock);
      return dev;
    }
  }
  spinlock_release(&block_table_lock);
  return NULL;
}

bool block_name_in_use(const char *name) {
  struct block_device *dev = block_get_by_name(name);
  block_put(dev);
  return dev != NULL;
}

/* Disk index to its Linux name: 0 -> sda, 25 -> sdz, 26 -> sdaa, 701 -> sdzz,
 * 702 -> sdaaa.  The suffix is bijective base 26 (no zero digit). */
static void block_sd_name(uint32_t index, char name[16]) {
  char suffix[8];
  int len = 0;
  uint32_t n = index + 1;
  while (n > 0 && len < (int)sizeof(suffix)) {
    n--;
    suffix[len++] = (char)('a' + n % 26);
    n /= 26;
  }
  name[0] = 's';
  name[1] = 'd';
  for (int i = 0; i < len; i++)
    name[2 + i] = suffix[len - 1 - i];
  name[2 + len] = '\0';
}

/* Registration is single-threaded per driver, so no reservation is needed
 * between the check and block_register().  At most BLOCK_MAX_DEVICES names can
 * be taken, so one of the first BLOCK_MAX_DEVICES + 1 is free whenever the
 * registry has room. */
bool block_pick_sd_name(char name[16]) {
  for (uint32_t i = 0; i <= BLOCK_MAX_DEVICES; i++) {
    block_sd_name(i, name);
    if (!block_name_in_use(name))
      return true;
  }
  return false;
}

void block_put(struct block_device *dev) {
  if (!dev)
    return;
  if (__atomic_sub_fetch(&dev->refs, 1, __ATOMIC_ACQ_REL) == 0 && dev->release)
    dev->release(dev);
}

int block_register_early(struct block_device *dev) {
  if (!dev)
    return -1;
  dev->published_root = NULL; /* not every driver zeroes its struct */
  spinlock_acquire(&block_table_lock);
  if (num_devices >= BLOCK_MAX_DEVICES) {
    spinlock_release(&block_table_lock);
    return -1;
  }
  /* Assign a stable Linux-compatible device number once. NVMe uses major
   * 259 like Linux; everything else uses major 8. Minor comes from a counter
   * that is never reused, so removal cannot make two live devices collide. */
  if (dev->linux_major == 0 && dev->linux_minor == 0) {
    if (strncmp(dev->name, "nvme", 4) == 0)
      dev->linux_major = 259;
    else
      dev->linux_major = 8;
    dev->linux_minor = next_minor++;
  }
  block_ref(dev); /* the registry's */
  block_registered[num_devices++] = dev;
  spinlock_release(&block_table_lock);
  return 0;
}

int block_register(struct block_device *dev) {
  if (block_register_early(dev) != 0)
    return -1;

  // Register to VFS if root exists
  if (fs_root)
    block_publish_node(dev);

  // Hot-plug: announce the node with an "add" uevent.  A no-op during early
  // boot, where the sysfs populate pass publishes it instead.  Done before
  // the partition scan so a disk's "add" always precedes its partitions'.
  sysfs_block_device_added(dev);

  // Auto-scan for partitions if this isn't already a partition
  if (!block_is_partition(dev)) {
    block_scan_partitions(dev);
  }

  return 0;
}

/* Remove a device and, first, every partition on it.  Order: stop I/O (gone),
 * drop the /dev node, emit "remove" and drop the sysfs entries, then free the
 * registry slot and drop the registry's reference.  The struct is freed by the
 * last block_put(): partitions, /dev vnodes and mounts that still point at it
 * keep it alive, and they all see gone. */
void block_unregister(struct block_device *dev) {
  if (!dev)
    return;
  __atomic_store_n(&dev->gone, true, __ATOMIC_SEQ_CST);

  for (;;) {
    struct block_device *child = NULL;
    spinlock_acquire(&block_table_lock);
    for (int i = 0; i < num_devices && !child; i++) {
      struct block_device *d = block_registered[i];
      if (d && d != dev && block_is_partition(d) && partition_parent(d) == dev)
        child = block_ref(d);
    }
    spinlock_release(&block_table_lock);
    if (!child)
      break;
    block_unregister(child);
    block_put(child);
  }

  spinlock_acquire(&block_table_lock);
  bool present = false;
  for (int i = 0; i < num_devices; i++)
    if (block_registered[i] == dev) {
      present = true;
      break;
    }
  spinlock_release(&block_table_lock);
  if (!present)
    return;

  vfs_node_t *node = devfs_lookup(dev->name);
  if (node && node->device == dev)
    devfs_unregister_node(dev->name, node);

  sysfs_block_device_removed(dev);

  bool removed = false;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices; i++) {
    if (block_registered[i] == dev) {
      for (int j = i + 1; j < num_devices; j++)
        block_registered[j - 1] = block_registered[j];
      num_devices--;
      block_registered[num_devices] = NULL;
      removed = true;
      break;
    }
  }
  spinlock_release(&block_table_lock);
  /* Only the caller that took the slot out drops the registry's reference,
   * so racing unregisters cannot drop it twice. */
  if (removed)
    block_put(dev);
}

struct block_device *block_get(int index) {
  spinlock_acquire(&block_table_lock);
  struct block_device *dev =
      (index < 0 || index >= num_devices) ? NULL : block_ref(block_registered[index]);
  spinlock_release(&block_table_lock);
  return dev;
}

int block_count(void) {
  spinlock_acquire(&block_table_lock);
  int n = num_devices;
  spinlock_release(&block_table_lock);
  return n;
}

int block_flush(struct block_device *dev) {
  if (!dev || block_device_gone(dev))
    return -1;
  return dev->flush ? dev->flush(dev) : 0;
}

int block_write_fua(struct block_device *dev, uint64_t lba, uint32_t count,
                    const void *buf) {
  if (!dev || !buf || block_device_gone(dev))
    return -1;
  if (dev->write_sectors_fua)
    return dev->write_sectors_fua(dev, lba, count, buf);
  if (!dev->write_sectors || dev->write_sectors(dev, lba, count, buf) != 0)
    return -1;
  return block_flush(dev);
}

/* Most severe member result: 0 when every member succeeded, -1 on any member
 * error, -2 when a transport failure left no verdict for some member. */
static int block_batch_result(const struct block_io_req *reqs, unsigned n) {
  int worst = 0;
  for (unsigned i = 0; i < n; i++)
    if (reqs[i].result < worst)
      worst = reqs[i].result;
  return worst;
}

int block_read_batch(struct block_device *dev, struct block_io_req *reqs,
                     unsigned n) {
  if (!dev || !reqs || n == 0)
    return -1;
  if (block_device_gone(dev)) {
    block_batch_fail(reqs, n);
    return -1;
  }
  if (dev->read_batch)
    return dev->read_batch(dev, reqs, n);
  for (unsigned i = 0; i < n; i++)
    reqs[i].result = dev->read_sectors
                         ? dev->read_sectors(dev, reqs[i].lba, reqs[i].count,
                                             reqs[i].buf)
                         : -1;
  return block_batch_result(reqs, n);
}

int block_write_batch(struct block_device *dev, struct block_io_req *reqs,
                      unsigned n) {
  if (!dev || !reqs || n == 0)
    return -1;
  if (block_device_gone(dev)) {
    block_batch_fail(reqs, n);
    return -1;
  }
  if (dev->write_batch)
    return dev->write_batch(dev, reqs, n);
  for (unsigned i = 0; i < n; i++)
    reqs[i].result = dev->write_sectors
                         ? dev->write_sectors(dev, reqs[i].lba, reqs[i].count,
                                              reqs[i].buf)
                         : -1;
  return block_batch_result(reqs, n);
}

void block_repopulate_devices(void) {
  if (!fs_root)
    return;

  for (int i = 0;; i++) {
    struct block_device *dev = block_get(i);
    if (!dev)
      break;
    block_publish_node(dev);
    block_put(dev);
  }
}

void block_update_capacity(struct block_device *dev) {
  if (!dev || !fs_root)
    return;
  vfs_node_t *node = devfs_lookup(dev->name);
  if (!node || node->device != dev)
    return;
  uint32_t ss = dev->sector_size ? dev->sector_size : 512;
  node->length = (uint32_t)(dev->total_sectors * ss);
}
