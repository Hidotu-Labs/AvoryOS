#include <ascension/fs/fat_internal.h>

// FAT Access

int fat_rw_bpb_sectors(fat_mount_t *mnt, uint64_t bpb_lba, uint32_t count,
                       void *buffer, bool write) {
  if (!mnt || !mnt->dev || !buffer || count == 0)
    return -1;
  if (write && !mnt->dev->write_sectors)
    return -1;
  if (!write && !mnt->dev->read_sectors)
    return -1;

  uint32_t dev_ss = mnt->dev->sector_size ? mnt->dev->sector_size : 512;
  uint32_t bpb_ss = mnt->bytes_per_sector;
  if (dev_ss == bpb_ss) {
    return write ? mnt->dev->write_sectors(mnt->dev, bpb_lba, count, buffer)
                 : mnt->dev->read_sectors(mnt->dev, bpb_lba, count, buffer);
  }

  uint64_t byte_off = bpb_lba * (uint64_t)bpb_ss;
  uint64_t total_bytes = (uint64_t)count * (uint64_t)bpb_ss;
  uint8_t *bounce = kmalloc(dev_ss);
  if (!bounce)
    return -1;

  uint8_t *dst = (uint8_t *)buffer;
  uint64_t done = 0;
  while (done < total_bytes) {
    uint64_t cur = byte_off + done;
    uint64_t dev_lba = cur / dev_ss;
    uint32_t in_sec = (uint32_t)(cur % dev_ss);
    uint32_t chunk = dev_ss - in_sec;
    if ((uint64_t)chunk > total_bytes - done)
      chunk = (uint32_t)(total_bytes - done);

    if (mnt->dev->read_sectors(mnt->dev, dev_lba, 1, bounce) != 0) {
      kfree(bounce);
      return -1;
    }
    if (write) {
      memcpy(bounce + in_sec, dst + done, chunk);
      if (mnt->dev->write_sectors(mnt->dev, dev_lba, 1, bounce) != 0) {
        kfree(bounce);
        return -1;
      }
    } else {
      memcpy(dst + done, bounce + in_sec, chunk);
    }
    done += chunk;
  }
  kfree(bounce);
  return 0;
}

uint32_t fat_entry_mask(const fat_mount_t *mnt) {
  return mnt->variant->entry_mask;
}

uint32_t fat_eof_marker(const fat_mount_t *mnt) {
  return mnt->variant->eof_marker;
}

bool fat_is_eof_cluster(const fat_mount_t *mnt, uint32_t cluster) {
  return cluster >= mnt->variant->eof_min;
}

bool fat_is_valid_cluster(const fat_mount_t *mnt, uint32_t cluster) {
  if (!mnt || cluster < 2 || cluster >= mnt->total_clusters + 2)
    return false;
  return cluster < mnt->variant->bad_marker;
}

static uint32_t fat_entry_fat_offset(const fat_mount_t *mnt,
                                     uint32_t cluster) {
  return mnt->variant->fat_offset(cluster);
}

// Read a raw FAT entry for any FAT width. Returns 0 on success.
int fat_read_entry(fat_mount_t *mnt, uint32_t cluster, uint32_t *value_out) {
  if (!mnt || !value_out || !fat_is_valid_cluster(mnt, cluster))
    return -1;

  uint32_t fat_offset = fat_entry_fat_offset(mnt, cluster);
  uint32_t rel_sector = fat_offset / mnt->bytes_per_sector;
  uint32_t offset_in_sector = fat_offset % mnt->bytes_per_sector;
  uint32_t entry_bytes = mnt->variant->entry_width;
  uint32_t sec_count =
      (offset_in_sector + entry_bytes > mnt->bytes_per_sector) ? 2u : 1u;
  if (rel_sector + sec_count > mnt->fat_size_sectors)
    return -1;

  uint32_t fat_sector = mnt->fat_start_sector + rel_sector;
  uint8_t *buffer = NULL;
  bool cached = false;
  if (sec_count == 1) {
    if (!mnt->fat_cache_buf)
      mnt->fat_cache_buf = kmalloc(mnt->bytes_per_sector);
    if (mnt->fat_cache_buf) {
      cached = true;
      buffer = mnt->fat_cache_buf;
      if (!mnt->fat_cache_valid || mnt->fat_cache_sector != fat_sector) {
        if (fat_rw_bpb_sectors(mnt, fat_sector, 1, buffer, false) != 0) {
          mnt->fat_cache_valid = false;
          return -1;
        }
        mnt->fat_cache_sector = fat_sector;
        mnt->fat_cache_valid = true;
      }
    }
  }
  if (!cached) {
    buffer = kmalloc(sec_count * mnt->bytes_per_sector);
    if (!buffer)
      return -1;
    if (fat_rw_bpb_sectors(mnt, fat_sector, sec_count, buffer, false) != 0) {
      kfree(buffer);
      return -1;
    }
  }

  uint32_t value = mnt->variant->decode_entry(cluster, buffer,
                                              offset_in_sector);

  if (!cached)
    kfree(buffer);
  *value_out = value;
  return 0;
}

// Read a FAT entry to get the next cluster in a chain
uint32_t fat_get_next_cluster(fat_mount_t *mnt, uint32_t cluster) {
  uint32_t value;
  if (fat_read_entry(mnt, cluster, &value) != 0)
    return 0;
  return value;
}

int fat_follow(fat_mount_t *mnt, uint32_t cluster, uint32_t *next) {
  uint32_t value;
  if (fat_read_entry(mnt, cluster, &value) != 0)
    return -5; // -EIO
  if (fat_is_eof_cluster(mnt, value))
    return 1;
  if (!fat_is_valid_cluster(mnt, value))
    return -5;
  *next = value;
  return 0;
}

// Read a cluster into a buffer
int fat_read_cluster(fat_mount_t *mnt, uint32_t cluster, void *buffer) {
  if (!fat_is_valid_cluster(mnt, cluster)) {
    return -1;
  }

  // Calculate the sector for this cluster
  uint64_t first_sector =
      (uint64_t)mnt->data_start_sector +
      (uint64_t)(cluster - 2u) * (uint64_t)mnt->sectors_per_cluster;

  return fat_rw_bpb_sectors(mnt, first_sector, mnt->sectors_per_cluster,
                            buffer, false);
}

// Write a FAT entry (set next cluster in chain) in every FAT copy.
int fat_set_fat_entry(fat_mount_t *mnt, uint32_t cluster, uint32_t value) {
  if (!mnt || mnt->read_only || !fat_is_valid_cluster(mnt, cluster))
    return -1;

  uint32_t mask = fat_entry_mask(mnt);
  value &= mask;

  uint32_t fat_offset = fat_entry_fat_offset(mnt, cluster);
  uint32_t rel_sector = fat_offset / mnt->bytes_per_sector;
  uint32_t offset_in_sector = fat_offset % mnt->bytes_per_sector;
  uint32_t entry_bytes = mnt->variant->entry_width;
  uint32_t sec_count =
      (offset_in_sector + entry_bytes > mnt->bytes_per_sector) ? 2u : 1u;
  if (rel_sector + sec_count > mnt->fat_size_sectors)
    return -1;

  if (mnt->variant->invalidate_fsinfo)
    mnt->variant->invalidate_fsinfo(mnt);
  mnt->fat_cache_valid = false;

  uint32_t buf_bytes = sec_count * mnt->bytes_per_sector;
  uint8_t *buffer = kmalloc(buf_bytes);
  if (!buffer)
    return -1;

  int rc = 0;
  for (uint32_t fat_num = 0; fat_num < mnt->fat_copies; fat_num++) {
    uint32_t sector = mnt->fat_start_sector +
                      fat_num * mnt->fat_size_sectors + rel_sector;
    if (fat_rw_bpb_sectors(mnt, sector, sec_count, buffer, false) != 0) {
      rc = -1;
      break;
    }

    mnt->variant->encode_entry(cluster, buffer, offset_in_sector, value);

    if (fat_rw_bpb_sectors(mnt, sector, sec_count, buffer, true) != 0) {
      rc = -1;
      break;
    }
  }

  kfree(buffer);
  if (rc == 0)
    mnt->fat_cache_valid = false;
  return rc;
}

// Find a free cluster in the FAT
static uint32_t fat_find_free_cluster(fat_mount_t *mnt) {
  if (!mnt || mnt->total_clusters == 0)
    return 0;

  uint32_t limit = mnt->total_clusters + 2u;
  uint32_t start = mnt->next_free_hint;
  if (start < 2u || start >= limit)
    start = 2u;

  uint32_t mask = fat_entry_mask(mnt);
  for (uint32_t i = 0; i < mnt->total_clusters; i++) {
    uint32_t cluster = start + i;
    if (cluster >= limit)
      cluster -= mnt->total_clusters;
    if (!fat_is_valid_cluster(mnt, cluster))
      continue;

    uint32_t entry;
    if (fat_read_entry(mnt, cluster, &entry) != 0)
      continue;
    if ((entry & mask) == 0) {
      uint32_t next_hint = cluster + 1u;
      if (next_hint >= limit)
        next_hint = 2u;
      mnt->next_free_hint = next_hint;
      return cluster;
    }
  }

  return 0; // No free clusters
}

// Write a cluster to disk
int fat_write_cluster(fat_mount_t *mnt, uint32_t cluster, void *buffer) {
  if (!mnt || mnt->read_only || !buffer ||
      !fat_is_valid_cluster(mnt, cluster))
    return -1;

  uint64_t first_sector =
      (uint64_t)mnt->data_start_sector +
      (uint64_t)(cluster - 2u) * (uint64_t)mnt->sectors_per_cluster;

  return fat_rw_bpb_sectors(mnt, first_sector, mnt->sectors_per_cluster,
                            buffer, true);
}

// Allocate a new zeroed cluster and link it to the chain
uint32_t fat_alloc_cluster(fat_mount_t *mnt, uint32_t prev_cluster) {
  uint32_t new_cluster = fat_find_free_cluster(mnt);
  if (new_cluster == 0)
    return 0;

  // Mark new cluster as EOF
  if (fat_set_fat_entry(mnt, new_cluster, fat_eof_marker(mnt)) != 0) {
    return 0;
  }

  uint8_t *zero_buf = kmalloc(mnt->bytes_per_cluster);
  if (!zero_buf) {
    fat_set_fat_entry(mnt, new_cluster, 0);
    return 0;
  }
  memset(zero_buf, 0, mnt->bytes_per_cluster);
  if (fat_write_cluster(mnt, new_cluster, zero_buf) != 0) {
    kfree(zero_buf);
    fat_set_fat_entry(mnt, new_cluster, 0);
    return 0;
  }
  kfree(zero_buf);

  // Link to previous cluster if specified
  if (prev_cluster != 0) {
    if (fat_set_fat_entry(mnt, prev_cluster, new_cluster) != 0) {
      /* The first FAT copy may already hold the link.  Take it back before
       * freeing the cluster, or the next file to get it is cross-linked with
       * this one; if the link cannot be removed, leak the cluster. */
      uint32_t link = new_cluster;
      fat_set_fat_entry(mnt, prev_cluster, fat_eof_marker(mnt));
      if (fat_read_entry(mnt, prev_cluster, &link) == 0 &&
          link != new_cluster)
        fat_set_fat_entry(mnt, new_cluster, 0);
      return 0;
    }
  }

  return new_cluster;
}

// Free all clusters in a chain starting from the given cluster
int fat_free_cluster_chain(fat_mount_t *mnt, uint32_t start_cluster) {
  if (mnt)
    mnt->cursor_node = NULL;
  if (!mnt || !fat_is_valid_cluster(mnt, start_cluster))
    return -1;

  uint32_t cluster = start_cluster;
  uint32_t steps = 0;
  while (fat_is_valid_cluster(mnt, cluster)) {
    if (++steps > mnt->total_clusters + 2u)
      return -1;
    uint32_t next;
    if (fat_read_entry(mnt, cluster, &next) != 0)
      return -1;

    // Mark cluster as free
    if (fat_set_fat_entry(mnt, cluster, 0) != 0) {
      return -1; // Failed to free
    }

    if (fat_is_eof_cluster(mnt, next))
      break;
    cluster = next;
  }

  return 0;
}

/* End a chain at `cluster` and free what followed.  The tail is only freed
 * once nothing links to it. */
int fat_cut_chain(fat_mount_t *mnt, uint32_t cluster) {
  uint32_t next = 0;
  int end = fat_follow(mnt, cluster, &next);
  if (end)
    return end > 0 ? 0 : -5; // -EIO
  if (fat_set_fat_entry(mnt, cluster, fat_eof_marker(mnt)) != 0)
    return -5;
  return fat_free_cluster_chain(mnt, next) == 0 ? 0 : -5;
}

#define MSDOS_SUPER_MAGIC 0x4d44

int fat_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !buf || !fat_lock(mnt))
    return -1;
  uint64_t total = mnt->total_clusters;
  /* Count free clusters through the cached FAT reader.  It reuses one sector
   * buffer across consecutive entries, which covers FAT12 nibble entries and
   * sector-crossing entries uniformly. */
  uint64_t free_clusters = 0;
  uint32_t mask = fat_entry_mask(mnt);
  for (uint32_t cluster = 2; cluster < mnt->total_clusters + 2u; cluster++) {
    if (!fat_is_valid_cluster(mnt, cluster))
      continue;
    uint32_t entry;
    if (fat_read_entry(mnt, cluster, &entry) != 0)
      continue;
    if ((entry & mask) == 0)
      free_clusters++;
  }
  fat_unlock(mnt);
  uint64_t bsize = mnt->bytes_per_cluster ? mnt->bytes_per_cluster : 4096;
  buf->f_type = MSDOS_SUPER_MAGIC;
  buf->f_bsize = (int64_t)bsize;
  buf->f_blocks = (int64_t)total;
  buf->f_bfree = (int64_t)free_clusters;
  buf->f_bavail = (int64_t)free_clusters;
  buf->f_files = (int64_t)total;
  buf->f_ffree = (int64_t)free_clusters;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize = (int64_t)bsize;
  buf->f_flags = mnt->read_only ? 1 : 0;
  return 0;
}

