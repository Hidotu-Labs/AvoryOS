#include "exfat_internal.h"
#define EXFAT_TYPE_UPCASE 0x82

static int exfat_load_bitmap_chain(exfat_mount_t *mnt) {
  uint32_t bytes = (uint32_t)(((uint64_t)mnt->cluster_count + 7) / 8);
  if (mnt->bitmap_length < bytes || mnt->bitmap_length > UINT32_MAX)
    return -EIO;
  uint32_t count = (bytes - 1) / mnt->bytes_per_cluster + 1;
  mnt->bitmap_chain = kmalloc_fallback((size_t)count * sizeof(*mnt->bitmap_chain));
  if (!mnt->bitmap_chain)
    return -ENOMEM;
  exfat_transaction_t tx = {.mnt = mnt};
  uint32_t cluster = mnt->bitmap_cluster;
  for (uint32_t i = 0; i < count; i++) {
    mnt->bitmap_chain[i] = cluster;
    cluster = exfat_tx_fat(&tx, cluster, false, 0);
  }
  int rc = tx.error ? tx.error : (cluster == EXFAT_EOC ? 0 : -EIO);
  exfat_tx_discard(&tx);
  return rc;
}

static int exfat_load_upcase(exfat_mount_t *mnt, uint32_t cluster,
                             uint64_t length, uint32_t expected) {
  if (!length || length > 65536 * 2 || length % 2)
    return -EIO;
  uint32_t size = mnt->bytes_per_sector;
  uint8_t *sector = kmalloc(size);
  uint16_t *table = kmalloc_fallback(65536 * sizeof(*table));
  if (!sector || !table) {
    kfree(sector);
    kfree(table);
    return -ENOMEM;
  }
  uint32_t checksum = 0, code = 0;
  bool run = false;
  int rc = -EIO;
  uint32_t pos = 0;
  while (pos < length && exfat_is_valid_cluster(mnt, cluster)) {
    uint64_t lba = exfat_cluster_lba(mnt, cluster);
    for (uint32_t s = 0; s < mnt->sectors_per_cluster && pos < length; s++) {
      if (exfat_read_vol_sectors(mnt, lba + s, 1, sector) != 0)
        goto out;
      uint32_t count = length - pos < size ? (uint32_t)(length - pos) : size;
      for (uint32_t i = 0; i < count; i++)
        checksum = (checksum >> 1) + ((checksum & 1u) << 31) + sector[i];
      for (uint32_t i = 0; i < count; i += 2) {
        uint16_t value = exfat_le16(sector + i);
        if (code >= 65536)
          goto out;
        if (run) {
          if (!value || value > 65536 - code)
            goto out;
          for (uint32_t end = code + value; code < end; code++)
            table[code] = (uint16_t)code;
          run = false;
        } else if (value == 0xffff && code != 0xffff) {
          run = true;
        } else {
          table[code++] = value;
        }
      }
      pos += count;
    }
    if (pos < length)
      cluster = exfat_next_cluster(mnt, cluster, false);
  }
  if (pos == length && code == 65536 && !run && checksum == expected) {
    mnt->upcase = table;
    table = NULL;
    rc = 0;
  }
out:
  kfree(sector);
  kfree(table);
  return rc;
}

static int exfat_verify_boot(exfat_mount_t *mnt) {
  uint8_t *sector = kmalloc(mnt->bytes_per_sector);
  if (!sector)
    return -ENOMEM;
  uint32_t checksum = 0;
  int rc = -EIO;
  for (uint32_t lba = 0; lba < 11; lba++) {
    if (exfat_read_vol_sectors(mnt, lba, 1, sector) != 0)
      goto out;
    for (uint32_t i = 0; i < mnt->bytes_per_sector; i++) {
      if (!lba && (i == 106 || i == 107 || i == 112))
        continue;
      checksum = (checksum >> 1) + ((checksum & 1u) << 31) + sector[i];
    }
  }
  if (exfat_read_vol_sectors(mnt, 11, 1, sector) != 0)
    goto out;
  for (uint32_t i = 0; i < mnt->bytes_per_sector; i += 4) {
    if (exfat_le32(sector + i) != checksum)
      goto out;
  }
  rc = 0;
out:
  kfree(sector);
  return rc;
}

int exfat_mount(struct block_device *dev, vfs_node_t *mountpoint,
                bool read_only, bool overwrite_only) {
  if (!dev || !dev->read_sectors || !mountpoint)
    return -1;

  uint32_t dev_ss = dev->sector_size ? dev->sector_size : 512;
  uint32_t boot_alloc = dev_ss < 512 ? 512 : dev_ss;
  uint8_t *boot = kmalloc(boot_alloc);
  if (!boot)
    return -1;

  if (dev->read_sectors(dev, 0, 1, boot) != 0) {
    kfree(boot);
    return -1;
  }

  if (boot[510] != 0x55 || boot[511] != 0xAA ||
      memcmp(boot + 3, "EXFAT   ", 8) != 0) {
    kfree(boot);
    return -1;
  }

  for (size_t i = 11; i < 64; i++) {
    if (boot[i] != 0) {
      kfree(boot);
      return -1;
    }
  }

  uint8_t bps_shift = boot[108];
  uint8_t spc_shift = boot[109];
  uint8_t num_fats = boot[110];
  uint16_t volume_flags = exfat_le16(boot + 106);
  bool writable = !read_only && !dev->read_only && dev->write_sectors;
  if (bps_shift < 9 || bps_shift > 12 || spc_shift > 25u - bps_shift ||
      (num_fats != 1 && num_fats != 2)) {
    kfree(boot);
    return -1;
  }

  uint32_t bytes_per_sector = 1u << bps_shift;
  uint32_t sectors_per_cluster = 1u << spc_shift;
  uint64_t volume_length = exfat_le64(boot + 72);
  uint32_t fat_offset = exfat_le32(boot + 80);
  uint32_t fat_length = exfat_le32(boot + 84);
  uint32_t cluster_heap_offset = exfat_le32(boot + 88);
  uint32_t cluster_count = exfat_le32(boot + 92);
  uint32_t root_cluster = exfat_le32(boot + 96);

  if (cluster_count == 0 || cluster_count > 0xfffffff5u || root_cluster < 2 ||
      root_cluster >= cluster_count + 2 ||
      (uint64_t)cluster_heap_offset +
              (uint64_t)cluster_count * sectors_per_cluster >
          volume_length) {
    kfree(boot);
    return -1;
  }
  if (writable && (bytes_per_sector % dev_ss || num_fats != 1 || volume_flags ||
      volume_length > dev->total_sectors / (bytes_per_sector / dev_ss) || fat_offset < 24 ||
      (uint64_t)fat_offset + fat_length > cluster_heap_offset ||
      (uint64_t)fat_length * bytes_per_sector < ((uint64_t)cluster_count + 2) * 4)) {
    kfree(boot);
    return -1;
  }
  kfree(boot);

  exfat_mount_t *mnt = kmalloc(sizeof(exfat_mount_t));
  if (!mnt)
    return -1;
  memset(mnt, 0, sizeof(exfat_mount_t));

  mnt->bytes_per_sector = bytes_per_sector;
  mnt->sectors_per_cluster = sectors_per_cluster;
  mnt->bytes_per_cluster = bytes_per_sector * sectors_per_cluster;
  mnt->fat_offset = fat_offset + ((num_fats == 2 && (volume_flags & 1)) ? fat_length : 0);
  mnt->fat_length = fat_length;
  mnt->cluster_heap_offset = cluster_heap_offset;
  mnt->cluster_count = cluster_count;
  mnt->root_cluster = root_cluster;
  mnt->volume_length = volume_length;
  mnt->writable = writable;
  mnt->overwrite_only = overwrite_only;
  mnt->alloc_hint = 2;
  spinlock_init(&mnt->write_lock);
  spinlock_init(&mnt->nodes_lock);
  wait_queue_init(&mnt->write_waiters);

  vfs_node_t *root_vfs = kmalloc(sizeof(vfs_node_t));
  if (!root_vfs) {
    kfree(mnt);
    return -1;
  }
  vfs_node_init(root_vfs);
  memcpy(root_vfs->name, "mnt", 4);
  root_vfs->flags = FS_DIRECTORY | (writable ? 0 : FS_READONLY);
  root_vfs->impl = mnt->root_cluster;
  root_vfs->inode = mnt->root_cluster;
  root_vfs->device = mnt;
  exfat_set_dir_ops(root_vfs, mnt);
  root_vfs->ops = root_vfs->ops;

  mnt->root_node = root_vfs;
  mnt->dev = block_ref(dev);
  mnt->refs = 1;

  spinlock_acquire(&exfat_mount_lock);
  for (exfat_mount_t *other = exfat_mounts; other; other = other->next) {
    if (other->dev == dev && (writable || other->writable)) {
      spinlock_release(&exfat_mount_lock);
      kfree(root_vfs);
      block_put(mnt->dev);
      kfree(mnt);
      return -1;
    }
  }
  mnt->next = exfat_mounts;
  exfat_mounts = mnt;
  spinlock_release(&exfat_mount_lock);

  if (writable && exfat_verify_boot(mnt)) {
    exfat_mount_put(mnt);
    return -1;
  }

  uint32_t upcase_cluster = 0, upcase_checksum = 0;
  uint64_t upcase_length = 0;
  exfat_dir_cursor_t bcur;
  if (exfat_cursor_init(&bcur, mnt, mnt->root_cluster, false) == 0) {
    const uint8_t *be;
    while ((be = exfat_cursor_raw_next(&bcur)) != NULL) {
      if (be[0] == EXFAT_TYPE_BITMAP && (be[1] & 1) == (volume_flags & 1)) {
        mnt->bitmap_cluster = exfat_le32(be + 20);
        mnt->bitmap_length = exfat_le64(be + 24);
      } else if (be[0] == EXFAT_TYPE_UPCASE) {
        upcase_cluster = exfat_le32(be + 20);
        upcase_length = exfat_le64(be + 24);
        upcase_checksum = exfat_le32(be + 4);
      }
      if (mnt->bitmap_cluster && upcase_cluster)
        break;
    }
    exfat_cursor_free(&bcur);
  }
  int upcase_rc = exfat_load_upcase(mnt, upcase_cluster, upcase_length, upcase_checksum);
  if (writable && ((!overwrite_only && upcase_rc) || exfat_load_bitmap_chain(mnt))) {
    exfat_mount_put(mnt);
    return -1;
  }

  mountpoint->flags = root_vfs->flags;
  mountpoint->inode = mnt->root_cluster;
  mountpoint->impl = mnt->root_cluster;
  mountpoint->device = mnt;
  mountpoint->mask = root_vfs->mask;
  mountpoint->io64 = NULL;
  mountpoint->read = NULL;
  mountpoint->write = NULL;
  mountpoint->mmap = NULL;
  mountpoint->ops = root_vfs->ops;
  mountpoint->readdir = exfat_readdir_impl;
  mountpoint->finddir = exfat_finddir_impl;

  kprintf("%s", (!writable ? "[OK] exFAT filesystem mounted (read-only).\n"
      : (overwrite_only ? "[OK] exFAT filesystem mounted (overwrite).\n"
                        : "[OK] exFAT filesystem mounted (read-write).\n")));
  return 0;
}

int exfat_live_nodes(vfs_node_t *root) {
  exfat_mount_t *mnt = root ? (exfat_mount_t *)root->device : NULL;
  if (!mnt)
    return 0;
  return (int)__atomic_load_n(&mnt->refs, __ATOMIC_ACQUIRE) - 1;
}

void exfat_unmount(vfs_node_t *root) {
  exfat_mount_t *mnt = root ? (exfat_mount_t *)root->device : NULL;
  if (mnt)
    exfat_mount_put(mnt);
}
