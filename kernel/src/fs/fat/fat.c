#include <ascension/fs/fat_internal.h>
#include "console/klog.h"

static spinlock_t fat_mounts_lock = SPINLOCK_INIT;
static fat_mount_t *fat_mounts;

void fat_mount_free(fat_mount_t *mnt) {
  spinlock_acquire(&fat_mounts_lock);
  for (fat_mount_t **link = &fat_mounts; *link; link = &(*link)->next) {
    if (*link == mnt) {
      *link = mnt->next;
      break;
    }
  }
  spinlock_release(&fat_mounts_lock);
  kfree(mnt->fat_cache_buf);
  kfree(mnt->root_node);
  block_put(mnt->dev);
  kfree(mnt);
}

// Mount lifetime.  `refs` is one for the mount itself plus one per node from
// fat_make_vfs_node().  A node's reference drops when the VFS releases it
// (->destroy, see fat_node_destroy) or fat code frees it directly
// (fat_node_drop); the mount's drops in fat_unmount().  Whichever is last
// frees the state, so a forced unmount with open files frees it on the last
// close instead of leaking it.
static void fat_mount_put(fat_mount_t *mnt) {
  if (__atomic_sub_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL) == 0)
    fat_mount_free(mnt);
}

/* Find the live node for a directory slot: 0 with a reference in *out, or
 * with *out NULL when there is none.
 *
 * FAT_RETRY means the node is in its last vfs_close(), which may still write
 * back dirty mapped pages.  Going on would make a second node for the file, or
 * free clusters that write-back is about to fill.  The closing thread needs
 * the mount lock to finish, so the caller must drop it before retrying. */
int fat_live_ref(fat_mount_t *mnt, fat_dir_slot_t slot, fat_node_t **out) {
  int rc = 0;
  *out = NULL;
  fat_nodes_lock(mnt);
  for (fat_node_t *fn = mnt->nodes; fn; fn = fn->next) {
    if (fn->unlinked || fn->dir_slot.cluster != slot.cluster ||
        fn->dir_slot.index != slot.index)
      continue;
    if (vfs_node_tryref(&fn->vfs)) {
      *out = fn;
      rc = 0;
      break;
    }
    /* A persistent node (a mountpoint) stays listed with no references. */
    if (!(fn->vfs.flags & FS_PERSISTENT) || (fn->vfs.flags & FS_DELETED))
      rc = FAT_RETRY;
  }
  fat_nodes_unlock(mnt);
  return rc;
}

/* Free the chains of deleted files closed since.  Mount lock held. */
void fat_free_orphans(fat_mount_t *mnt) {
  for (;;) {
    fat_nodes_lock(mnt);
    fat_orphan_t *orphan = mnt->orphans;
    if (orphan)
      mnt->orphans = orphan->next;
    fat_nodes_unlock(mnt);
    if (!orphan)
      return;
    fat_free_cluster_chain(mnt, orphan->cluster);
    kfree(orphan);
  }
}

static void fat_node_destroy(vfs_node_t *node) {
  fat_mount_t *mnt = (fat_mount_t *)node->device;
  /* vfs_close() keeps a persistent node alive (something is mounted on
   * it), so that node still references the mount and keeps counting. */
  if (!mnt || ((node->flags & FS_PERSISTENT) && !(node->flags & FS_DELETED)))
    return;
  fat_node_t *fn = (fat_node_t *)node;
  fat_orphan_t *orphan = fn->orphan;
  fat_nodes_lock(mnt);
  for (fat_node_t **link = &mnt->nodes; *link; link = &(*link)->next) {
    if (*link == fn) {
      *link = fn->next;
      break;
    }
  }
  if (orphan) {
    orphan->cluster = node->impl;
    orphan->next = mnt->orphans;
    mnt->orphans = orphan;
    fn->orphan = NULL;
  }
  fat_nodes_unlock(mnt);
  /* If this thread already owns the mount (reclaim inside a FAT operation),
   * its own fat_unlock() frees the queued chain. */
  bool locked = fat_lock(mnt);
  if (mnt->cursor_node == node)
    mnt->cursor_node = NULL;
  if (locked)
    fat_unlock(mnt);
  node->device = NULL;
  fat_mount_put(mnt);
}

bool fat_node_unlinked(const vfs_node_t *node) {
  return node->destroy == fat_node_destroy &&
         ((const fat_node_t *)node)->unlinked;
}

// Internal Helpers

static unsigned fat_month_days(unsigned year, unsigned month) {
  static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  bool leap = !(year % 4) && ((year % 100) || !(year % 400));
  return days[month - 1] + (month == 2 && leap);
}

// Convert FAT date/time to a Unix timestamp. Invalid fields (e.g. a zeroed
// entry) yield 0; timestamps beyond the 32-bit range saturate at
// UINT32_MAX because the VFS node time fields are 32-bit.
static uint32_t fat_date_to_unix(uint16_t date, uint16_t time) {
  uint32_t year = 1980 + ((date >> 9) & 0x7F);
  uint32_t month = (date >> 5) & 0x0F;
  uint32_t day = date & 0x1F;
  uint32_t hour = (time >> 11) & 0x1F;
  uint32_t minute = (time >> 5) & 0x3F;
  uint32_t second = (time & 0x1F) * 2;

  if (month < 1 || month > 12 || day < 1 || day > fat_month_days(year, month) ||
      hour > 23 || minute > 59 || second > 58)
    return 0;

  uint32_t days = day - 1;
  for (uint32_t y = 1970; y < year; y++)
    days += 365 + (fat_month_days(y, 2) == 29);
  for (uint32_t m = 1; m < month; m++)
    days += fat_month_days(year, m);

  uint64_t unix_time =
      (uint64_t)days * 86400 + hour * 3600 + minute * 60 + second;
  return unix_time > UINT32_MAX ? UINT32_MAX : (uint32_t)unix_time;
}

// Convert a Unix timestamp to packed FAT date/time fields, clamped to the
// representable DOS range (1980-01-01 through 2107-12-31, 2-second steps).
void fat_unix_to_date_time(uint64_t unix_time, uint16_t *date, uint16_t *time) {
  if (unix_time < 315532800ULL)
    unix_time = 315532800ULL; /* 1980-01-01 00:00:00 */
  if (unix_time >= 4354819200ULL)
    unix_time = 4354819199ULL; /* 2107-12-31 23:59:59 */

  uint32_t days = (uint32_t)(unix_time / 86400);
  uint32_t secs = (uint32_t)(unix_time % 86400);

  unsigned year = 1970;
  for (;;) {
    unsigned days_in_year = 365 + (fat_month_days(year, 2) == 29);
    if (days < days_in_year)
      break;
    days -= days_in_year;
    year++;
  }
  unsigned month = 1;
  while (days >= fat_month_days(year, month)) {
    days -= fat_month_days(year, month);
    month++;
  }

  *date = (uint16_t)(((year - 1980) << 9) | (month << 5) | (days + 1));
  *time = (uint16_t)(((secs / 3600) << 11) | (((secs / 60) % 60) << 5) |
                     ((secs % 60) / 2));
}

// Create a VFS node from a directory entry
vfs_node_t *fat_make_vfs_node(fat_mount_t *mnt,
                              const fat_dir_entry_t *entry,
                              uint32_t cluster, const char *lfn_name,
                              uint32_t parent_cluster, fat_dir_slot_t dir_slot,
                              bool has_dir_entry) {
  fat_node_t *fn = kmalloc(sizeof(fat_node_t));
  if (!fn)
    return NULL;
  memset(fn, 0, sizeof(fat_node_t));
  vfs_node_t *node = &fn->vfs;
  vfs_node_init(node);

  fn->parent_cluster = parent_cluster;
  fn->dir_slot = dir_slot;
  fn->has_dir_entry = has_dir_entry;

  // Set name - use LFN if available, otherwise SFN
  if (lfn_name && lfn_name[0]) {
    int _lfn_len = strlen(lfn_name);
    if (_lfn_len > VFS_NAME_MAX)
      _lfn_len = VFS_NAME_MAX;
    memcpy(node->name, lfn_name, _lfn_len);
    node->name[_lfn_len] = '\0';
  } else {
    fat_sfn_to_str(entry->name, node->name);
  }

  node->impl = cluster;
  node->length = entry->file_size;
  node->device = mnt;
  /* Directories keep their first cluster for life.  A file's changes when it
   * is truncated and rewritten, and the old number then belongs to another
   * file; an empty one has none.  Number files apart from any cluster (28
   * bits) so mv and rename never mistake two of them for one inode. */
  static uint32_t next_file_ino;
  node->inode = (entry->attr & FAT_ATTR_DIRECTORY)
                    ? cluster
                    : 0x10000000u + __atomic_fetch_add(&next_file_ino, 1,
                                                       __ATOMIC_RELAXED) %
                                        0xE0000000u;

  // Parse times
  node->atime = fat_date_to_unix(entry->last_access_date, 0);
  node->mtime = fat_date_to_unix(entry->modify_date, entry->modify_time);
  node->ctime = fat_date_to_unix(entry->create_date, entry->create_time);

  bool readonly = mnt->read_only;

  // Set flags and operations based on attributes
  if (entry->attr & FAT_ATTR_DIRECTORY) {
    node->flags = FS_DIRECTORY | (readonly ? FS_READONLY : 0);
    node->readdir = fat_readdir_impl;
    node->finddir = fat_finddir_impl;
    if (!readonly) {
      node->create = fat_create_impl;
      node->mkdir = fat_mkdir_impl;
      node->unlink = fat_unlink_impl;
      node->rmdir = fat_rmdir_impl;
      node->rename = fat_rename_impl;
    }
  } else {
    node->flags = FS_FILE | FS_PAGE_CACHE | (readonly ? FS_READONLY : 0);
    node->read = fat_read_impl;
    if (!readonly) {
      node->write = fat_write_impl;
      node->unlink = fat_unlink_impl;
      node->truncate = fat_truncate_impl;
    }
  }

  // Set permissions (FAT doesn't have Unix permissions, use defaults)
  node->mask = 0755;
  if (!readonly && !(entry->attr & FAT_ATTR_READ_ONLY)) {
    node->mask |= 0222; // Add write permission
  }
  node->statfs = fat_statfs_impl;

  /* FS_AUTODESTROY makes vfs_close() run ->destroy on the last close, so
   * the count is returned even when the node is not retired. */
  node->flags |= FS_AUTODESTROY;
  node->destroy = fat_node_destroy;
  __atomic_add_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL);
  fat_nodes_lock(mnt);
  fn->next = mnt->nodes;
  mnt->nodes = fn;
  fat_nodes_unlock(mnt);

  return node;
}


// Variant registry

const fat_variant_ops_t *fat_variant_for_type(uint8_t type) {
  switch (type) {
  case 12:
    return &fat12_variant;
  case 16:
    return &fat16_variant;
  case 32:
    return &fat32_variant;
  default:
    return NULL;
  }
}

bool fat_variant_detect(const fat_bpb_t *bpb, uint32_t total_clusters,
                        const fat_variant_ops_t **out) {
  const fat_variant_ops_t *variants[] = {&fat12_variant, &fat16_variant,
                                         &fat32_variant};
  for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
    if (variants[i]->match_geometry(bpb, total_clusters)) {
      *out = variants[i];
      return true;
    }
  }
  return false;
}

// Mount Operations

int fat_mount(struct block_device *dev, vfs_node_t *mountpoint) {
  return fat_mount_ex(dev, mountpoint, false);
}

int fat_mount_ex(struct block_device *dev, vfs_node_t *mountpoint,
                 bool read_only) {
  if (!dev || !mountpoint)
    return -1;

  kprintf("%s", ("[FAT] Probing block device '"));
  kprintf("%s", (dev->name));
  kprintf("%s", ("' for FAT12/16/32 filesystem...\n"));

  uint32_t dev_ss = dev->sector_size ? dev->sector_size : 512;
  uint32_t boot_alloc = dev_ss < 512 ? 512 : dev_ss;
  uint8_t *boot_buf = kmalloc(boot_alloc);
  if (!boot_buf)
    return -1;

  int err = dev->read_sectors(dev, 0, 1, boot_buf);
  if (err) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Failed to read boot sector.\n"));
    return -1;
  }

  // Check boot signature
  uint16_t sig = (uint16_t)boot_buf[510] | ((uint16_t)boot_buf[511] << 8);
  if (sig != 0xAA55) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Invalid boot signature.\n"));
    return -1;
  }

  fat_boot_sector_t *boot = (fat_boot_sector_t *)boot_buf;

  // Check bytes per sector
  if (boot->bpb.bytes_per_sector != 512 && boot->bpb.bytes_per_sector != 1024 &&
      boot->bpb.bytes_per_sector != 2048 &&
      boot->bpb.bytes_per_sector != 4096) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Invalid bytes per sector.\n"));
    return -1;
  }

  // Check sectors per cluster
  uint8_t spc = boot->bpb.sectors_per_cluster;
  if (spc != 1 && spc != 2 && spc != 4 && spc != 8 && spc != 16 && spc != 32 &&
      spc != 64 && spc != 128) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Invalid sectors per cluster.\n"));
    return -1;
  }

  if (boot->bpb.reserved_sectors == 0 || boot->bpb.num_fats == 0) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Invalid reserved sectors or FAT count.\n"));
    return -1;
  }

  uint32_t fat_size = boot->bpb.fat_size_16 ? boot->bpb.fat_size_16
                                            : boot->ebpb.fat_size_32;
  uint32_t total_sectors = boot->bpb.total_sectors_16
                               ? boot->bpb.total_sectors_16
                               : boot->bpb.total_sectors_32;
  uint32_t root_dir_sectors =
      ((uint32_t)boot->bpb.root_entry_count * 32u +
       boot->bpb.bytes_per_sector - 1u) /
      boot->bpb.bytes_per_sector;
  /* Compute the layout in u64: reserved + num_fats*fat_size wraps u32
   * for crafted BPBs, which previously passed the bounds test below
   * with a bogus (wrapped) data_start_sector. */
  uint64_t root_dir_start64 =
      (uint64_t)boot->bpb.reserved_sectors +
      (uint64_t)boot->bpb.num_fats * fat_size;
  uint64_t data_start64 = root_dir_start64 + root_dir_sectors;

  if (fat_size == 0 || data_start64 >= total_sectors ||
      (dev->total_sectors != 0 &&
       (uint64_t)total_sectors * boot->bpb.bytes_per_sector >
           dev->total_sectors * dev_ss)) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Invalid FAT geometry.\n"));
    return -1;
  }
  uint32_t root_dir_start = (uint32_t)root_dir_start64;
  uint32_t data_start_sector = (uint32_t)data_start64;

  uint32_t data_sectors = total_sectors - data_start_sector;
  uint32_t total_clusters = data_sectors / spc;
  if (total_clusters == 0) {
    kfree(boot_buf);
    return -1;
  }

  const fat_variant_ops_t *variant = NULL;
  if (!fat_variant_detect(&boot->bpb, total_clusters, &variant)) {
    kfree(boot_buf);
    kprintf("%s", ("[FAT] Unsupported FAT geometry.\n"));
    return -1;
  }
  uint8_t fat_type = variant->type;
  if (fat_type == 32) {
    if (boot->bpb.fat_size_16 != 0 || boot->bpb.root_entry_count != 0 ||
        boot->ebpb.root_cluster < 2 ||
        boot->ebpb.root_cluster >= total_clusters + 2u) {
      kfree(boot_buf);
      kprintf("%s", ("[FAT] Invalid FAT32 geometry.\n"));
      return -1;
    }
  } else {
    if (boot->bpb.fat_size_16 == 0 || root_dir_sectors == 0) {
      kfree(boot_buf);
      kprintf("%s", ("[FAT] Invalid FAT12/16 geometry.\n"));
      return -1;
    }
  }

  /* The FATs must hold an entry for every claimed cluster: entry
   * offsets are u32 (cluster*4 for FAT32 wraps at cluster >= 2^30),
   * and an undersized FAT would alias entries into the root/data
   * region. Last valid cluster is total_clusters+1. */
  {
    uint64_t last_cluster = (uint64_t)total_clusters + 1;
    uint64_t last_entry_end;
    if (fat_type == 12)
      last_entry_end = last_cluster + last_cluster / 2 + 2;
    else if (fat_type == 16)
      last_entry_end = last_cluster * 2 + 2;
    else
      last_entry_end = last_cluster * 4 + 4;
    if ((uint64_t)fat_size * boot->bpb.bytes_per_sector < last_entry_end) {
      kfree(boot_buf);
      kprintf("%s", ("[FAT] FAT too small for claimed cluster count.\n"));
      return -1;
    }
  }

  /* FAT32 can switch mirroring off and name one FAT as the valid copy; the
   * others are then stale and must be neither read nor written. */
  uint32_t active_fat = 0;
  uint32_t fat_copies = boot->bpb.num_fats;
  if (fat_type == 32 && (boot->ebpb.ext_flags & 0x80)) {
    active_fat = boot->ebpb.ext_flags & 0x0F;
    fat_copies = 1;
    if (active_fat >= boot->bpb.num_fats) {
      kfree(boot_buf);
      kprintf("%s", ("[FAT] Invalid active FAT number.\n"));
      return -1;
    }
  }

  // Allocate mount context
  fat_mount_t *mnt = kmalloc(sizeof(fat_mount_t));
  if (!mnt) {
    kfree(boot_buf);
    return -1;
  }
  memset(mnt, 0, sizeof(fat_mount_t));
  mnt->variant = variant;

  memcpy(&mnt->boot, boot, sizeof(fat_boot_sector_t));
  mnt->bytes_per_sector = boot->bpb.bytes_per_sector;
  mnt->sectors_per_cluster = spc;
  mnt->bytes_per_cluster = mnt->bytes_per_sector * mnt->sectors_per_cluster;
  mnt->fat_start_sector = boot->bpb.reserved_sectors + active_fat * fat_size;
  mnt->fat_copies = fat_copies;
  mnt->fat_size_sectors = fat_size;
  mnt->root_dir_start = root_dir_start;
  mnt->root_dir_sectors = root_dir_sectors;
  mnt->root_entry_count = boot->bpb.root_entry_count;
  mnt->data_start_sector = data_start_sector;
  mnt->total_clusters = total_clusters;
  mnt->fat_type = fat_type;
  mnt->read_only = read_only;
  mnt->root_cluster = (fat_type == 32) ? boot->ebpb.root_cluster : 0;
  mnt->next_free_hint = 2;
  mnt->fsinfo_invalidated = false;
  spinlock_init(&mnt->lock);
  spinlock_init(&mnt->nodes_lock);
  wait_queue_init(&mnt->waiters);
  kfree(boot_buf);

  kprintf("%s", ("[FAT] Superblock validated (FAT"));
  kprintf("%llu", (unsigned long long)(mnt->fat_type));
  kprintf("%s", ("):\n"));
  kprintf("%s", ("       Sector size:   "));
  kprintf("%llu", (unsigned long long)(mnt->bytes_per_sector));
  kprintf("%s", (" bytes\n"));
  kprintf("%s", ("       Cluster size:  "));
  kprintf("%llu", (unsigned long long)(mnt->bytes_per_cluster));
  kprintf("%s", (" bytes\n"));
  kprintf("%s", ("       Total clusters: "));
  kprintf("%llu", (unsigned long long)(mnt->total_clusters));
  kprintf("%s", ("\n"));
  kprintf("%s", ("       Root cluster:   "));
  kprintf("%llu", (unsigned long long)(mnt->root_cluster));
  kprintf("%s", ("\n"));
  if (mnt->fat_type != 32) {
    kprintf("%s", ("       Root entries:   "));
    kprintf("%llu", (unsigned long long)(mnt->root_entry_count));
    kprintf("%s", ("\n"));
  }
  kprintf("%s", ("       FAT start:      sector "));
  kprintf("%llu", (unsigned long long)(mnt->fat_start_sector));
  kprintf("%s", ("\n"));
  kprintf("%s", ("       Data start:     sector "));
  kprintf("%llu", (unsigned long long)(mnt->data_start_sector));
  kprintf("%s", ("\n"));

  bool readonly = mnt->read_only;

  // Create VFS node for root directory
  vfs_node_t *root_vfs = kmalloc(sizeof(vfs_node_t));
  if (!root_vfs) {
    kfree(mnt);
    return -1;
  }
  vfs_node_init(root_vfs);

  memcpy(root_vfs->name, "mnt", 4);
  root_vfs->flags = FS_DIRECTORY | (readonly ? FS_READONLY : 0);
  root_vfs->impl = mnt->root_cluster;
  root_vfs->device = mnt;
  root_vfs->readdir = fat_readdir_impl;
  root_vfs->finddir = fat_finddir_impl;
  if (!readonly) {
    root_vfs->create = fat_create_impl;
    root_vfs->mkdir = fat_mkdir_impl;
    root_vfs->unlink = fat_unlink_impl;
    root_vfs->rmdir = fat_rmdir_impl;
    root_vfs->rename = fat_rename_impl;
  }
  root_vfs->mask = 0755;
  root_vfs->inode = mnt->root_cluster ? mnt->root_cluster : 1;
  root_vfs->statfs = fat_statfs_impl;

  mnt->root_node = root_vfs;
  mnt->refs = 1;

  /* Two mount states on one device share no lock or FAT cache, so either
   * writer would corrupt the other's view. */
  bool in_use = false;
  spinlock_acquire(&fat_mounts_lock);
  for (fat_mount_t *m = fat_mounts; m; m = m->next)
    if (m->dev == dev && !(m->read_only && read_only))
      in_use = true;
  if (!in_use) {
    mnt->dev = block_ref(dev);
    mnt->next = fat_mounts;
    fat_mounts = mnt;
  }
  spinlock_release(&fat_mounts_lock);
  if (in_use) {
    kprintf("[FAT] %s is already mounted; refusing a second writable mount.\n",
            dev->name);
    kfree(root_vfs);
    kfree(mnt);
    return -16; // -EBUSY
  }

  // Wire up the mountpoint. It is usually a directory of another filesystem
  // (the ESP on an ext4 root), so every operation it inherited must go: an
  // ext4 mkdir left in place would run against this FAT mount as if it were
  // an ext2_mount_t and read garbage journal state.
  mountpoint->flags = FS_DIRECTORY | (readonly ? FS_READONLY : 0);
  mountpoint->inode = root_vfs->inode;
  mountpoint->impl = mnt->root_cluster;
  mountpoint->device = mnt;
  mountpoint->read = NULL;
  mountpoint->write = NULL;
  mountpoint->append = NULL;
  mountpoint->mknod = NULL;
  mountpoint->readlink = NULL;
  mountpoint->symlink = NULL;
  mountpoint->rename = readonly ? NULL : fat_rename_impl;
  mountpoint->chmod = NULL;
  mountpoint->chown = NULL;
  mountpoint->truncate = NULL;
  mountpoint->mmap = NULL;
  mountpoint->fallocate = NULL;
  mountpoint->get_nlink = NULL;
  mountpoint->readdir = fat_readdir_impl;
  mountpoint->finddir = fat_finddir_impl;
  mountpoint->create = readonly ? NULL : fat_create_impl;
  mountpoint->mkdir = readonly ? NULL : fat_mkdir_impl;
  mountpoint->unlink = readonly ? NULL : fat_unlink_impl;
  mountpoint->rmdir = readonly ? NULL : fat_rmdir_impl;
  mountpoint->statfs = fat_statfs_impl;

  kprintf("%s", ("[OK] FAT filesystem mounted.\n"));
  return 0;
}

void fat_sync_all(void) {
  /* Pin each mount while its flush sleeps outside the list lock.  Releasing
   * the previous one may free it, so take the next reference first. */
  fat_mount_t *prev = NULL;
  spinlock_acquire(&fat_mounts_lock);
  fat_mount_t *mnt = fat_mounts;
  for (;;) {
    while (mnt) {
      uint32_t refs = __atomic_load_n(&mnt->refs, __ATOMIC_RELAXED);
      while (refs && !__atomic_compare_exchange_n(&mnt->refs, &refs, refs + 1,
                                                  false, __ATOMIC_ACQUIRE,
                                                  __ATOMIC_RELAXED))
        ;
      if (refs)
        break;
      mnt = mnt->next;
    }
    spinlock_release(&fat_mounts_lock);
    if (prev)
      fat_mount_put(prev);
    if (!mnt)
      return;
    if (!mnt->read_only)
      block_flush(mnt->dev);
    prev = mnt;
    spinlock_acquire(&fat_mounts_lock);
    mnt = mnt->next;
  }
}

int fat_sync_node(vfs_node_t *node) {
  if (!node || node->statfs != fat_statfs_impl || !node->device)
    return 0;
  fat_mount_t *mnt = node->device;
  return !mnt->read_only && block_flush(mnt->dev) != 0 ? -5 : 0; // -EIO
}

int fat_live_nodes(vfs_node_t *root) {
  fat_mount_t *mnt = root ? (fat_mount_t *)root->device : NULL;
  if (!mnt)
    return 0;
  return (int)__atomic_load_n(&mnt->refs, __ATOMIC_ACQUIRE) - 1;
}

void fat_unmount(vfs_node_t *root) {
  fat_mount_t *mnt = root ? (fat_mount_t *)root->device : NULL;
  if (mnt)
    fat_mount_put(mnt);
}

int fat_mount_root(struct block_device *dev) {
  if (!dev)
    return -1;

  // Create a minimal root VFS node
  vfs_node_t *root = kmalloc(sizeof(vfs_node_t));
  if (!root)
    return -1;
  vfs_node_init(root);

  memcpy(root->name, "/", 2);
  root->flags = FS_DIRECTORY;

  // Mount FAT onto this node
  if (fat_mount(dev, root) != 0) {
    kfree(root);
    return -1;
  }

  // Set as the global root
  fs_root = root;

  return 0;
}

