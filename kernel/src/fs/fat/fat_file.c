#include <ascension/fs/fat_internal.h>

// Truncate a file to a smaller size
static int fat_truncate_locked(vfs_node_t *node, uint32_t new_size) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30; // -EROFS

  // Can only truncate, not extend
  if (new_size > node->length)
    return -1;

  if (new_size == 0) {
    uint32_t cluster = node->impl;
    node->impl = 0;
    node->length = 0;
    if (((fat_node_t *)node)->has_dir_entry &&
        fat_update_dir_entry(node) != 0)
      return -5;
    if (fat_is_valid_cluster(mnt, cluster)) {
      fat_free_cluster_chain(mnt, cluster);
    }
    return 0;
  }

  uint32_t cluster_size = mnt->bytes_per_cluster;
  uint32_t keep_clusters = (new_size + cluster_size - 1u) / cluster_size;
  uint32_t cluster = node->impl;

  for (uint32_t i = 1;
       i < keep_clusters && fat_is_valid_cluster(mnt, cluster); i++) {
    cluster = fat_get_next_cluster(mnt, cluster);
  }

  if (fat_is_valid_cluster(mnt, cluster)) {
    uint32_t next = 0;
    int more = fat_follow(mnt, cluster, &next);
    if (more < 0 ||
        fat_set_fat_entry(mnt, cluster, fat_eof_marker(mnt)) != 0)
      return -5;
    if (more == 0) {
      fat_free_cluster_chain(mnt, next);
    }
    uint32_t rem = new_size % cluster_size;
    if (rem != 0) {
      uint8_t *buf = kmalloc(cluster_size);
      if (buf) {
        if (fat_read_cluster(mnt, cluster, buf) == 0) {
          memset(buf + rem, 0, cluster_size - rem);
          fat_write_cluster(mnt, cluster, buf);
        }
        kfree(buf);
      }
    }
  } else {
    return -5; // chain shorter than the recorded size
  }

  node->length = new_size;
  if (((fat_node_t *)node)->has_dir_entry &&
      fat_update_dir_entry(node) != 0)
    return -5;
  return 0;
}

#define MSDOS_SUPER_MAGIC 0x4d44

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

  uint32_t cluster_size = mnt->bytes_per_cluster;
  uint32_t orig_cluster = node->impl;
  uint32_t cluster = orig_cluster;

  // Handle new file (no cluster allocated yet)
  if (cluster == 0) {
    cluster = fat_alloc_cluster(mnt, 0);
    if (cluster == 0)
      return (uint32_t)-28;
    node->impl = cluster;
  }

  // Allocate cluster buffer
  uint8_t *cluster_buf = kmalloc(cluster_size);
  if (!cluster_buf) {
    if (orig_cluster == 0) {
      fat_free_cluster_chain(mnt, node->impl);
      node->impl = 0;
    }
    return (uint32_t)-12;
  }

  uint32_t bytes_written = 0;
  int err = -28;
  uint32_t current_offset = 0;

  if (mnt->cursor_node == node && mnt->cursor_offset <= offset &&
      fat_is_valid_cluster(mnt, mnt->cursor_cluster)) {
    cluster = mnt->cursor_cluster;
    current_offset = mnt->cursor_offset;
  }

  // Walk to the correct cluster, allocating as needed
  while (current_offset + cluster_size <= offset) {
    uint32_t next = 0;
    int end = fat_follow(mnt, cluster, &next);

    if (end) {
      next = end > 0 ? fat_alloc_cluster(mnt, cluster) : 0;
      if (next == 0) {
        kfree(cluster_buf);
        if (orig_cluster == 0) {
          fat_free_cluster_chain(mnt, node->impl);
          node->impl = 0;
        }
        return end > 0 ? (uint32_t)-28 : (uint32_t)-5;
      }
    }

    cluster = next;
    current_offset += cluster_size;
  }

  // Now write the data
  while (bytes_written < size) {
    uint32_t cluster_offset = (offset + bytes_written) - current_offset;
    uint32_t to_copy = cluster_size - cluster_offset;
    if (to_copy > size - bytes_written) {
      to_copy = size - bytes_written;
    }

    if (cluster_offset != 0 || to_copy < cluster_size) {
      if (fat_read_cluster(mnt, cluster, cluster_buf) != 0) {
        err = -5; // writing zeros back would destroy the rest of the cluster
        break;
      }
    }

    memcpy(cluster_buf + cluster_offset, buffer + bytes_written, to_copy);

    if (fat_write_cluster(mnt, cluster, cluster_buf) != 0) {
      err = -5;
      break;
    }

    bytes_written += to_copy;

    if (bytes_written < size) {
      uint32_t next = 0;
      int end = fat_follow(mnt, cluster, &next);
      if (end) {
        next = end > 0 ? fat_alloc_cluster(mnt, cluster) : 0;
        if (next == 0)
          break;
      }
      cluster = next;
      current_offset += cluster_size;
    }
  }

  if (bytes_written > 0 && fat_is_valid_cluster(mnt, cluster)) {
    mnt->cursor_node = node;
    mnt->cursor_offset = current_offset;
    mnt->cursor_cluster = cluster;
  }

  kfree(cluster_buf);

  if (bytes_written == 0) {
    if (orig_cluster == 0 && fat_is_valid_cluster(mnt, node->impl)) {
      fat_free_cluster_chain(mnt, node->impl);
      node->impl = 0;
    }
    return (uint32_t)err;
  }

  // Update file size if we extended it
  if (offset + bytes_written > node->length) {
    node->length = offset + bytes_written;
  }

  if (((fat_node_t *)node)->has_dir_entry) {
    fat_update_dir_entry(node);
  }

  return bytes_written;
}


// Read from a file
static uint32_t fat_read_locked(vfs_node_t *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {
  fat_mount_t *mnt = (fat_mount_t *)node->device;
  if (!mnt)
    return 0;

  uint32_t file_size = node->length;
  if (offset >= file_size)
    return 0;
  if (offset + size > file_size) {
    size = file_size - offset;
  }

  uint32_t cluster = node->impl; // First cluster stored in impl
  uint32_t cluster_size = mnt->bytes_per_cluster;

  // Allocate a cluster buffer
  uint8_t *cluster_buf = kmalloc(cluster_size);
  if (!cluster_buf)
    return 0;

  uint32_t bytes_read = 0;
  uint32_t current_offset = 0;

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

    uint32_t cluster_offset = (offset + bytes_read) - current_offset;
    uint32_t to_copy = cluster_size - cluster_offset;
    if (to_copy > size - bytes_read) {
      to_copy = size - bytes_read;
    }

    memcpy(buffer + bytes_read, cluster_buf + cluster_offset, to_copy);
    bytes_read += to_copy;
    current_offset += cluster_size;

    cluster = fat_get_next_cluster(mnt, cluster);
  }

  if (fat_is_valid_cluster(mnt, cluster)) {
    mnt->cursor_node = node;
    mnt->cursor_offset = current_offset;
    mnt->cursor_cluster = cluster;
  }

  kfree(cluster_buf);
  return bytes_read;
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
