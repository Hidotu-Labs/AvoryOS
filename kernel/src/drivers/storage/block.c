#include "block_internal.h"

/* registered[] is compacted on removal.  next_minor only grows, so a
 * replugged disk never reuses the minor of a live device. */
struct block_device *block_registered[BLOCK_MAX_DEVICES];
int num_devices = 0;
spinlock_t block_table_lock = SPINLOCK_INIT;

/* Copy between the caller's buffer, which may be user memory, and a kernel
 * bounce sector. */
static int block_copy_out(uint8_t *dst, const uint8_t *src, uint32_t n) {
  if (is_user_ptr((uint64_t)dst))
    return copy_to_user(dst, src, n) ? -1 : 0;
  memcpy(dst, src, n);
  return 0;
}

static int block_copy_in(uint8_t *dst, const uint8_t *src, uint32_t n) {
  if (is_user_ptr((uint64_t)src))
    return copy_from_user(dst, src, n) ? -1 : 0;
  memcpy(dst, src, n);
  return 0;
}

/* Raw block-device I/O at any byte offset and length, like Linux's buffered
 * block devices (mtools, for one, reads its boot sector unaligned). Whole
 * aligned sectors go straight to the driver, which bounces user buffers
 * itself; partial sectors at either edge go through a kernel bounce sector,
 * read-modify-write for writes. Transfers stop at the end of the device. */
static uint32_t block_vfs_rw(struct vfs_node *node, uint64_t offset,
                             uint32_t size, uint8_t *buffer, bool write) {
  struct block_device *dev = (struct block_device *)node->device;
  if (!dev || !dev->read_sectors || (write && !dev->write_sectors))
    return 0;

  uint32_t ss = dev->sector_size ? dev->sector_size : 512;
  uint64_t total = dev->total_sectors * ss;
  if (offset >= total || size == 0)
    return 0;
  if (size > total - offset)
    size = (uint32_t)(total - offset);

  uint8_t *bounce = NULL;
  uint32_t done = 0;
  int err_code = 0;
  while (done < size) {
    uint64_t pos = offset + done;
    uint64_t sector = pos / ss;
    uint32_t in = (uint32_t)(pos % ss);
    uint32_t left = size - done;

    if (in == 0 && left >= ss) {
      uint32_t count = left / ss;
      int err = write ? dev->write_sectors(dev, sector, count, buffer + done)
                      : dev->read_sectors(dev, sector, count, buffer + done);
      if (err) {
        err_code = -5; // -EIO
        break;
      }
      done += count * ss;
      continue;
    }

    if (!bounce && !(bounce = kmalloc(ss))) {
      err_code = -12; // -ENOMEM
      break;
    }
    uint32_t chunk = ss - in < left ? ss - in : left;
    if (dev->read_sectors(dev, sector, 1, bounce)) {
      err_code = -5; // -EIO
      break;
    }
    if (write) {
      if (block_copy_in(bounce + in, buffer + done, chunk)) {
        err_code = -14; // -EFAULT
        break;
      }
      if (dev->write_sectors(dev, sector, 1, bounce)) {
        err_code = -5; // -EIO
        break;
      }
    } else if (block_copy_out(buffer + done, bounce + in, chunk)) {
      err_code = -14; // -EFAULT
      break;
    }
    done += chunk;
  }
  kfree(bounce);
  return done > 0 ? done : (uint32_t)err_code;
}

uint32_t block_vfs_read(struct vfs_node *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer) {
  return block_vfs_rw(node, offset, size, buffer, false);
}

uint32_t block_vfs_write(struct vfs_node *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {
  return block_vfs_rw(node, offset, size, buffer, true);
}

/* The vnode read/write hooks carry 32-bit offsets, which would wrap raw I/O
 * past 4 GiB back onto the start of the device (mke2fs's backup superblocks
 * on a 6 GiB partition, for one). Syscalls route raw block nodes here with
 * the full file offset instead. */
bool block_node_rw64(struct vfs_node *node, uint64_t offset, uint32_t size,
                     uint8_t *buffer, bool write, uint32_t *out) {
  if (!node || node->read != block_vfs_read)
    return false;
  *out = block_vfs_rw(node, offset, size, buffer, write);
  return true;
}

/* A partition is unusable once it or its disk is being removed. */
static bool partition_gone(const struct block_device *dev) {
  struct block_device *parent = partition_parent(dev);
  return block_device_gone(dev) || (parent && block_device_gone(parent));
}

/* A partition holds a reference on its disk; both go when the partition's
 * last holder lets go. */
static void partition_release(struct block_device *dev) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (wrap)
    block_put(wrap->parent);
  kfree(wrap);
  kfree(dev);
}

static int partition_read(struct block_device *dev, uint64_t lba,
                          uint32_t count, void *buf) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (partition_gone(dev) || !wrap || !wrap->parent || !buf || count == 0 ||
      lba >= dev->total_sectors ||
      (uint64_t)count > dev->total_sectors - lba)
    return -1;
  int ret = wrap->parent->read_sectors(wrap->parent, lba + wrap->start_lba,
                                       count, buf);
  if (ret == 0)
    block_stat_read(dev, count);
  return ret;
}

static int partition_write(struct block_device *dev, uint64_t lba,
                           uint32_t count, const void *buf) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (partition_gone(dev) || !wrap || !wrap->parent || !wrap->parent->write_sectors || !buf ||
      count == 0 || lba >= dev->total_sectors ||
      (uint64_t)count > dev->total_sectors - lba)
    return -1;
  int ret = wrap->parent->write_sectors(wrap->parent, lba + wrap->start_lba,
                                        count, buf);
  if (ret == 0)
    block_stat_write(dev, count);
  return ret;
}

static int partition_write_fua(struct block_device *dev, uint64_t lba,
                               uint32_t count, const void *buf) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (partition_gone(dev) || !wrap || !wrap->parent || !wrap->parent->write_sectors || !buf ||
      count == 0 || lba >= dev->total_sectors ||
      (uint64_t)count > dev->total_sectors - lba)
    return -1;
  uint64_t parent_lba = lba + wrap->start_lba;
  struct block_device *parent = wrap->parent;
  int ret;
  if (parent->write_sectors_fua)
    ret = parent->write_sectors_fua(parent, parent_lba, count, buf);
  else {
    if (parent->write_sectors(parent, parent_lba, count, buf) != 0)
      return -1;
    ret = block_flush(parent);
  }
  if (ret == 0)
    block_stat_write(dev, count);
  return ret;
}

static int partition_flush(struct block_device *dev) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (partition_gone(dev) || !wrap || !wrap->parent)
    return -1;
  return block_flush(wrap->parent);
}

/* Pipelined partition forwarding.  Each valid member's LBA moves by the
 * partition start and then the run goes through the parent's batch op (or its
 * single-request fallback).  Invalid members fail on their own and split the
 * forwarded runs, so the parent never sees a request outside the partition. */
static bool partition_batch_member_valid(const struct block_device *dev,
                                         const struct block_io_req *req) {
  return req->buf && req->count != 0 && req->lba < dev->total_sectors &&
         (uint64_t)req->count <= dev->total_sectors - req->lba;
}

static int partition_read_batch(struct block_device *dev,
                                struct block_io_req *reqs, unsigned n) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (!reqs || n == 0)
    return -1;
  if (partition_gone(dev) || !wrap || !wrap->parent ||
      !wrap->parent->read_sectors) {
    block_batch_fail(reqs, n);
    return -1;
  }
  int worst = 0;
  unsigned i = 0;
  while (i < n) {
    if (!partition_batch_member_valid(dev, &reqs[i])) {
      reqs[i].result = -1;
      if (worst > -1)
        worst = -1;
      i++;
      continue;
    }
    unsigned j = i;
    while (j < n && partition_batch_member_valid(dev, &reqs[j])) {
      reqs[j].lba += wrap->start_lba;
      j++;
    }
    int rc = block_read_batch(wrap->parent, &reqs[i], j - i);
    uint64_t batch_sectors = 0;
    uint32_t batch_reqs = 0;
    for (unsigned k = i; k < j; k++) {
      if (reqs[k].result == 0) {
        batch_sectors += reqs[k].count;
        batch_reqs++;
      }
    }
    if (batch_reqs)
      block_stat_read_n(dev, batch_reqs, batch_sectors);
    if (rc < worst)
      worst = rc;
    i = j;
  }
  return worst;
}

static int partition_write_batch(struct block_device *dev,
                                 struct block_io_req *reqs, unsigned n) {
  struct partition_wrapper *wrap = (struct partition_wrapper *)dev->driver_data;
  if (!reqs || n == 0)
    return -1;
  if (partition_gone(dev) || !wrap || !wrap->parent ||
      !wrap->parent->write_sectors) {
    block_batch_fail(reqs, n);
    return -1;
  }
  int worst = 0;
  unsigned i = 0;
  while (i < n) {
    if (!partition_batch_member_valid(dev, &reqs[i])) {
      reqs[i].result = -1;
      if (worst > -1)
        worst = -1;
      i++;
      continue;
    }
    unsigned j = i;
    while (j < n && partition_batch_member_valid(dev, &reqs[j])) {
      reqs[j].lba += wrap->start_lba;
      j++;
    }
    int rc = block_write_batch(wrap->parent, &reqs[i], j - i);
    uint64_t batch_sectors = 0;
    uint32_t batch_reqs = 0;
    for (unsigned k = i; k < j; k++) {
      if (reqs[k].result == 0) {
        batch_sectors += reqs[k].count;
        batch_reqs++;
      }
    }
    if (batch_reqs)
      block_stat_write_n(dev, batch_reqs, batch_sectors);
    if (rc < worst)
      worst = rc;
    i = j;
  }
  return worst;
}

/* NVMe namespace names ("nvme0n1") take a "p" before the partition index so
 * nvme0n1p2 cannot be confused with namespace 12; other disks keep the
 * historical "sda1" spelling. */
static bool block_name_is_nvme_ns(const char *name) {
  if (strncmp(name, "nvme", 4) != 0)
    return false;
  const char *p = name + 4;
  if (*p < '0' || *p > '9')
    return false;
  while (*p >= '0' && *p <= '9')
    p++;
  if (*p != 'n')
    return false;
  p++;
  if (*p < '0' || *p > '9')
    return false;
  while (*p >= '0' && *p <= '9')
    p++;
  return *p == '\0';
}

int block_add_partition_ex(struct block_device *parent, int part_index,
                           uint64_t start_lba, uint64_t total_sectors,
                           const struct partition_meta *meta) {
  if (!parent || part_index <= 0 || total_sectors == 0)
    return -1;

  if (start_lba >= parent->total_sectors ||
      total_sectors > parent->total_sectors - start_lba)
    return -1;

  struct partition_wrapper *wrap = kmalloc(sizeof(struct partition_wrapper));
  if (!wrap)
    return -1;

  wrap->parent = block_ref(parent);
  wrap->start_lba = start_lba;
  wrap->index = part_index;

  struct block_device *pdev = kmalloc(sizeof(struct block_device));
  if (!pdev) {
    block_put(parent);
    kfree(wrap);
    return -1;
  }

  memset(pdev, 0, sizeof(struct block_device));

  // Name: "sda" + "1" -> "sda1", "nvme0n1" + "p1" -> "nvme0n1p1"
  if (block_name_is_nvme_ns(parent->name)) {
    snprintf(pdev->name, sizeof(pdev->name), "%sp%d", parent->name, part_index);
  } else {
    snprintf(pdev->name, sizeof(pdev->name), "%s%d", parent->name, part_index);
  }

  pdev->sector_size = parent->sector_size;
  pdev->total_sectors = total_sectors;
  pdev->nonrotational = parent->nonrotational;
  pdev->read_sectors = partition_read;
  if (parent->write_sectors)
    pdev->write_sectors = partition_write;
  if (parent->write_sectors_fua)
    pdev->write_sectors_fua = partition_write_fua;
  if (parent->flush)
    pdev->flush = partition_flush;
  if (parent->read_sectors)
    pdev->read_batch = partition_read_batch;
  if (parent->write_sectors)
    pdev->write_batch = partition_write_batch;
  pdev->driver_data = wrap;
  pdev->release = partition_release;

  if (meta) {
    if (meta->partuuid)
      strncpy(pdev->partuuid, meta->partuuid, sizeof(pdev->partuuid) - 1);
    if (meta->partlabel)
      strncpy(pdev->partlabel, meta->partlabel, sizeof(pdev->partlabel) - 1);
    if (meta->type_guid)
      memcpy(pdev->type_guid, meta->type_guid, 16);
    pdev->partition_type = meta->partition_type;
  }

  if (block_register(pdev) != 0) {
    partition_release(pdev);
    return -1;
  }
  return 0;
}

int block_add_partition(struct block_device *parent, int part_index,
                        uint64_t start_lba, uint64_t total_sectors) {
  return block_add_partition_ex(parent, part_index, start_lba, total_sectors, NULL);
}

struct block_device *block_find_by_partuuid(const char *uuid) {
  if (!uuid || !*uuid)
    return NULL;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices; i++) {
    struct block_device *dev = block_registered[i];
    if (dev && dev->partuuid[0] && strcasecmp(dev->partuuid, uuid) == 0) {
      block_ref(dev);
      spinlock_release(&block_table_lock);
      return dev;
    }
  }
  spinlock_release(&block_table_lock);
  return NULL;
}

struct block_device *block_find_by_partlabel(const char *label) {
  if (!label || !*label)
    return NULL;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices; i++) {
    struct block_device *dev = block_registered[i];
    if (dev && dev->partlabel[0] && strcmp(dev->partlabel, label) == 0) {
      block_ref(dev);
      spinlock_release(&block_table_lock);
      return dev;
    }
  }
  spinlock_release(&block_table_lock);
  return NULL;
}

struct block_device *block_find_by_type(uint8_t partition_type) {
  if (partition_type == PART_TYPE_UNKNOWN)
    return NULL;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices; i++) {
    struct block_device *dev = block_registered[i];
    if (dev && dev->partition_type == partition_type) {
      block_ref(dev);
      spinlock_release(&block_table_lock);
      return dev;
    }
  }
  spinlock_release(&block_table_lock);
  return NULL;
}

bool block_is_partition(const struct block_device *dev) {
  if (!dev)
    return false;
  return dev->read_sectors == partition_read;
}

bool block_on_removable_disk(const struct block_device *dev) {
  if (block_is_partition(dev))
    dev = ((const struct partition_wrapper *)dev->driver_data)->parent;
  return dev && dev->removable;
}

/* Partition `pno` of `disk`, referenced, or NULL. */
struct block_device *block_find_partition(struct block_device *disk, int pno) {
  struct block_device *found = NULL;
  spinlock_acquire(&block_table_lock);
  for (int i = 0; i < num_devices && !found; i++) {
    struct block_device *d = block_registered[i];
    if (d && block_is_partition(d) && partition_parent(d) == disk &&
        ((struct partition_wrapper *)d->driver_data)->index == pno)
      found = block_ref(d);
  }
  spinlock_release(&block_table_lock);
  return found;
}

/* True when the global mount table uses `dev` as a mount source. */
bool block_is_mounted(const struct block_device *dev) {
  vfs_mount_info_t *mounts = kmalloc(sizeof(vfs_mount_info_t) * 64);
  if (!mounts)
    return true; /* cannot tell: refuse rather than yank a live mount */
  int n = vfs_get_mounts(mounts, 64);
  bool used = false;
  for (int i = 0; i < n && !used; i++) {
    const char *src = mounts[i].dev_name;
    if (strncmp(src, "/dev/", 5) == 0)
      src += 5;
    used = strcmp(src, dev->name) == 0;
  }
  kfree(mounts);
  return used;
}
