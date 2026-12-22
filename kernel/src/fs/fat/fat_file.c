#include <ascension/fs/fat_internal.h>

static uint32_t fat_write_locked(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer);

// Change the size of a file
static int fat_truncate_locked(vfs_node_t *node, uint32_t new_size) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30; // -EROFS

  if (new_size > node->length) {
    /* FAT has no holes: writing the last byte allocates and zeroes the rest. */
    uint8_t zero = 0;
    uint32_t rc = fat_write_locked(node, new_size - 1u, 1, &zero);
    return rc == 1 ? 0 : (int)rc;
  }

  /* Shrinking writes the directory entry before it touches the chain.  If the
   * machine stops in between, clusters are left unused; the other way around
   * the entry would claim clusters another file can get. */
  uint32_t old_size = node->length;
  uint32_t first = node->impl;
  uint32_t last = first;
  if (new_size == 0) {
    node->impl = 0;
  } else {
    uint32_t keep = (new_size - 1u) / mnt->bytes_per_cluster + 1u;
    for (uint32_t i = 1; i < keep; i++)
      if (fat_follow(mnt, last, &last) != 0)
        return -5; // chain shorter than the recorded size
    if (!fat_is_valid_cluster(mnt, last))
      return -5;
  }
  node->length = new_size;
  if (((fat_node_t *)node)->has_dir_entry && fat_update_dir_entry(node) != 0) {
    node->impl = first;
    node->length = old_size;
    return -5;
  }
  if (new_size != 0)
    return fat_cut_chain(mnt, last);
  if (fat_is_valid_cluster(mnt, first))
    fat_free_cluster_chain(mnt, first);
  return 0;
}

/* Zero bytes [from, to) of a cluster. */
static int fat_zero_cluster_range(fat_mount_t *mnt, uint32_t cluster,
                                  uint8_t *scratch, uint32_t from,
                                  uint32_t to) {
  if (fat_read_cluster(mnt, cluster, scratch) != 0)
    return -5;
  memset(scratch + from, 0, to - from);
  return fat_write_cluster(mnt, cluster, scratch) == 0 ? 0 : -5;
}

// Write to a file
static uint32_t fat_write_locked(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !buffer)
    return (uint32_t)-14;
  if (mnt->read_only)
    return (uint32_t)-30; // -EROFS
  if (size == 0)
    return 0;
  /* file_size is 32 bits wide, so the last byte lives at 4 GiB - 2. */
  if (offset == UINT32_MAX)
    return (uint32_t)-27; // -EFBIG
  if (size > UINT32_MAX - offset)
    size = UINT32_MAX - offset;

  uint32_t cluster_size = mnt->bytes_per_cluster;
  uint32_t orig_cluster = node->impl;
  uint32_t old_length = node->length;
  uint32_t cluster = orig_cluster;

  uint8_t *cluster_buf = kmalloc(cluster_size);
  if (!cluster_buf)
    return (uint32_t)-12;

  // Handle new file (no cluster allocated yet)
  if (cluster == 0) {
    cluster = fat_alloc_cluster(mnt, 0);
    if (cluster == 0) {
      kfree(cluster_buf);
      return (uint32_t)-28;
    }
    node->impl = cluster;
  }

  uint32_t bytes_written = 0;
  int err = 0;
  uint64_t current_offset = 0; // 64-bit: the end of the last cluster is 4 GiB
  /* Where to end the chain again if this write fails: after the last cluster
   * holding data (cut), or after the last one it started with (first_cut).
   * 0 when nothing was added. */
  uint32_t cut = 0, first_cut = 0;

  /* A write past the end starts from the old end, to zero the gap. */
  if (mnt->cursor_node == node && mnt->cursor_offset <= offset &&
      (offset <= old_length || mnt->cursor_offset <= old_length) &&
      fat_is_valid_cluster(mnt, mnt->cursor_cluster)) {
    cluster = mnt->cursor_cluster;
    current_offset = mnt->cursor_offset;
  }

  bool fresh = orig_cluster == 0; // `cluster` was just allocated zeroed
  while (bytes_written < size) {
    uint64_t pos = (uint64_t)offset + bytes_written;
    uint64_t cluster_end = current_offset + cluster_size;

    if (pos >= cluster_end) {
      /* Not there yet.  Clusters already in the chain can hold stale bytes
       * past the old end of file; they become readable now. */
      if (!fresh && old_length < cluster_end && offset > old_length &&
          bytes_written == 0) {
        uint32_t from = old_length > current_offset
                            ? (uint32_t)(old_length - current_offset)
                            : 0;
        err = fat_zero_cluster_range(mnt, cluster, cluster_buf, from,
                                     cluster_size);
        if (err)
          break;
      }
      uint32_t next = 0;
      int end = fat_follow(mnt, cluster, &next);
      if (end < 0) {
        err = -5;
        break;
      }
      fresh = end > 0;
      if (fresh) {
        next = fat_alloc_cluster(mnt, cluster);
        if (next == 0) {
          err = -28;
          break;
        }
        if (!cut)
          cut = cluster;
        if (!first_cut)
          first_cut = cluster;
      }
      cluster = next;
      current_offset = cluster_end;
      continue;
    }

    uint32_t cluster_offset = (uint32_t)(pos - current_offset);
    uint32_t to_copy = cluster_size - cluster_offset;
    if (to_copy > size - bytes_written)
      to_copy = size - bytes_written;

    if (to_copy < cluster_size) {
      if (fat_read_cluster(mnt, cluster, cluster_buf) != 0) {
        err = -5; // writing zeros back would destroy the rest of the cluster
        break;
      }
      if (pos > old_length && bytes_written == 0) {
        uint32_t from = old_length > current_offset
                            ? (uint32_t)(old_length - current_offset)
                            : 0;
        memset(cluster_buf + from, 0, cluster_offset - from);
      }
    }
    memcpy(cluster_buf + cluster_offset, buffer + bytes_written, to_copy);
    if (fat_write_cluster(mnt, cluster, cluster_buf) != 0) {
      err = -5;
      break;
    }
    bytes_written += to_copy;
    cut = 0;
  }
  kfree(cluster_buf);

  if (bytes_written > 0) {
    if (offset + bytes_written > node->length)
      node->length = offset + bytes_written;
    if (((fat_node_t *)node)->has_dir_entry &&
        fat_update_dir_entry(node) != 0) {
      /* The size and first cluster on disk are still the old ones. */
      node->length = old_length;
      bytes_written = 0;
      cut = first_cut;
      err = -5;
    }
  }

  if (bytes_written == 0 && orig_cluster == 0) {
    fat_free_cluster_chain(mnt, node->impl);
    node->impl = 0;
  } else if (cut) {
    fat_cut_chain(mnt, cut);
  } else if (bytes_written > 0) {
    mnt->cursor_node = node;
    mnt->cursor_offset = (uint32_t)current_offset;
    mnt->cursor_cluster = cluster;
  }
  return bytes_written ? bytes_written : (uint32_t)err;
}


// Read from a file
static uint32_t fat_read_locked(vfs_node_t *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {
  fat_mount_t *mnt = (fat_mount_t *)node->device;
  if (!mnt)
    return 0;

  uint32_t file_size = node->length;
  if (offset >= file_size || size == 0)
    return 0;
  if (size > file_size - offset) // offset + size can wrap
    size = file_size - offset;

  uint32_t cluster = node->impl; // First cluster stored in impl
  uint32_t cluster_size = mnt->bytes_per_cluster;

  // Allocate a cluster buffer
  uint8_t *cluster_buf = kmalloc(cluster_size);
  if (!cluster_buf)
    return 0;

  uint32_t bytes_read = 0;
  uint64_t current_offset = 0; // 64-bit: the end of the last cluster is 4 GiB

  if (mnt->cursor_node == node && mnt->cursor_offset <= offset &&
      fat_is_valid_cluster(mnt, mnt->cursor_cluster)) {
    cluster = mnt->cursor_cluster;
    current_offset = mnt->cursor_offset;
  }

  // Walk to the correct cluster
  while (fat_is_valid_cluster(mnt, cluster) &&
         current_offset + cluster_size <= offset) {
    cluster = fat_get_next_cluster(mnt, cluster);
    current_offset += cluster_size;
  }

  // Now read the data
  while (fat_is_valid_cluster(mnt, cluster) && bytes_read < size) {
    if (fat_read_cluster(mnt, cluster, cluster_buf) != 0) {
      break;
    }

    uint32_t cluster_offset =
        (uint32_t)((uint64_t)offset + bytes_read - current_offset);
    uint32_t to_copy = cluster_size - cluster_offset;
    if (to_copy > size - bytes_read) {
      to_copy = size - bytes_read;
    }

    memcpy(buffer + bytes_read, cluster_buf + cluster_offset, to_copy);
    bytes_read += to_copy;
    current_offset += cluster_size;

    cluster = fat_get_next_cluster(mnt, cluster);
  }

  if (fat_is_valid_cluster(mnt, cluster) && current_offset <= UINT32_MAX) {
    mnt->cursor_node = node;
    mnt->cursor_offset = (uint32_t)current_offset;
    mnt->cursor_cluster = cluster;
  }

  kfree(cluster_buf);
  /* offset is inside the file, so nothing read is an error, not its end. */
  return bytes_read ? bytes_read : (uint32_t)-5; // -EIO
}

int fat_truncate_impl(vfs_node_t *node, uint32_t new_size) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  int rc = fat_truncate_locked(node, new_size);
  fat_unlock(mnt);
  return rc;
}

uint32_t fat_write_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return (uint32_t)-5;
  uint32_t rc = fat_write_locked(node, offset, size, buffer);
  fat_unlock(mnt);
  return rc;
}

uint32_t fat_read_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                       uint8_t *buffer) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return 0;
  uint32_t rc = fat_read_locked(node, offset, size, buffer);
  fat_unlock(mnt);
  return rc;
}
