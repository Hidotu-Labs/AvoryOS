#include "exfat_internal.h"

#define EXFAT_SUPER_MAGIC 0x2011BAB0LL

static exfat_node_t *exfat_live_ref(exfat_mount_t *mnt, uint64_t slot) {
  exfat_node_t *result = NULL;
  spinlock_acquire(&mnt->nodes_lock);
  for (exfat_node_t *entry = mnt->nodes; entry; entry = entry->next) {
    if (!entry->unlinked && entry->location.slots[0] == slot &&
        vfs_node_tryref(&entry->node)) {
      result = entry;
      break;
    }
  }
  spinlock_release(&mnt->nodes_lock);
  return result;
}

static int exfat_empty_directory(exfat_mount_t *mnt,
                                 const exfat_entry_info_t *info) {
  if (!info->data_length || info->data_length % mnt->bytes_per_cluster ||
      info->data_length > UINT32_MAX)
    return -EIO;
  exfat_dir_cursor_t cursor;
  if (exfat_cursor_init(&cursor, mnt, info->first_cluster, info->contig) != 0)
    return -EIO;
  cursor.clusters_left = (uint32_t)(info->data_length / mnt->bytes_per_cluster - 1);
  cursor.bounded = true;
  const uint8_t *slot;
  int rc = 0;
  while ((slot = exfat_cursor_raw_next(&cursor))) {
    if (slot[0] & 0x80) {
      rc = -ENOTEMPTY;
      break;
    }
  }
  if (cursor.error)
    rc = cursor.error;
  exfat_cursor_free(&cursor);
  return rc;
}

static int exfat_clear_set(exfat_transaction_t *tx,
                           const exfat_entry_info_t *info) {
  if (!info->checksum_ok)
    return -EOPNOTSUPP;
  for (uint8_t i = 0; i < info->location.count; i++) {
    uint8_t *slot = exfat_tx_slot(tx, info->location.slots[i], true);
    if (!slot)
      return tx->error;
    slot[0] &= 0x7f;
  }
  return 0;
}

static int exfat_remove_set(exfat_transaction_t *tx,
                            const exfat_entry_info_t *info, exfat_node_t *live) {
  int rc = exfat_clear_set(tx, info);
  if (rc)
    return rc;
  if (live) {
    tx->orphan_delta++;
    return 0;
  }
  exfat_stream_t stream = {info->first_cluster, info->data_length,
                           info->valid_data_length, info->contig};
  return exfat_resize_stream(tx, &stream, 0);
}

static void exfat_mark_unlinked(exfat_mount_t *mnt, exfat_node_t *entry) {
  spinlock_acquire(&mnt->nodes_lock);
  entry->unlinked = true;
  spinlock_release(&mnt->nodes_lock);
}

static int exfat_remove_node(vfs_node_t *dir, const char *name, bool directory) {
  exfat_mount_t *mnt = dir->device;
  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  exfat_entry_info_t info;
  exfat_node_t *live = NULL;
  rc = mnt->write_failed ? -EROFS : exfat_lookup_info(dir, name, &info);
  if (rc)
    goto out;
  if (directory != !!(info.attributes & EXFAT_ATTR_DIR)) {
    rc = directory ? -ENOTDIR : -EISDIR;
    goto out;
  }
  if (directory && (rc = exfat_empty_directory(mnt, &info)))
    goto out;
  live = exfat_live_ref(mnt, info.location.slots[0]);
  rc = exfat_remove_set(&tx, &info, live);
  if (!rc)
    rc = exfat_tx_commit(&tx);
  if (!rc && live)
    exfat_mark_unlinked(mnt, live);
out:
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  if (live) {
    if (!rc && directory)
      vfs_node_retire(&live->node);
    vfs_close(&live->node);
  }
  return rc;
}

static int exfat_unlink_impl(vfs_node_t *node, char *name) {
  return exfat_remove_node(node, name, false);
}

static int exfat_rmdir_impl(vfs_node_t *node, char *name) {
  return exfat_remove_node(node, name, true);
}

typedef struct {
  uint32_t cluster;
  uint64_t data_length;
  bool contig;
} exfat_dir_visit_t;

static int exfat_subtree_contains(exfat_mount_t *mnt,
                                  const exfat_entry_info_t *source,
                                  uint32_t target_cluster) {
  if (!source->data_length || source->data_length % mnt->bytes_per_cluster ||
      source->data_length > UINT32_MAX ||
      !exfat_is_valid_cluster(mnt, source->first_cluster))
    return -EIO;
  if (source->first_cluster == target_cluster)
    return -EINVAL;

  size_t cap = 32;
  size_t head = 0, tail = 0;
  exfat_dir_visit_t *queue = kmalloc(cap * sizeof(*queue));
  if (!queue)
    return -ENOMEM;
  queue[tail++] = (exfat_dir_visit_t){
      source->first_cluster, source->data_length, source->contig};

  int rc = 0;
  while (head < tail && !rc) {
    if (tail > mnt->cluster_count) {
      rc = -EIO;
      break;
    }
    exfat_dir_visit_t dir = queue[head++];
    exfat_dir_cursor_t cur;
    if (exfat_cursor_init(&cur, mnt, dir.cluster, dir.contig) != 0) {
      rc = -EIO;
      break;
    }
    cur.clusters_left = (uint32_t)(dir.data_length / mnt->bytes_per_cluster - 1);
    cur.bounded = true;
    exfat_entry_info_t child;
    while (exfat_cursor_next_item(&cur, &child)) {
      if (!(child.attributes & EXFAT_ATTR_DIR))
        continue;
      if (child.first_cluster == target_cluster) {
        rc = -EINVAL;
        break;
      }
      if (!child.data_length || child.data_length % mnt->bytes_per_cluster ||
          child.data_length > UINT32_MAX ||
          !exfat_is_valid_cluster(mnt, child.first_cluster)) {
        rc = -EIO;
        break;
      }
      if (tail == cap) {
        if (cap >= mnt->cluster_count) {
          rc = -EIO;
          break;
        }
        size_t new_cap = cap * 2;
        if (new_cap > mnt->cluster_count + 1)
          new_cap = mnt->cluster_count + 1;
        exfat_dir_visit_t *grown = kmalloc(new_cap * sizeof(*grown));
        if (!grown) {
          rc = -ENOMEM;
          break;
        }
        memcpy(grown, queue, tail * sizeof(*queue));
        kfree(queue);
        queue = grown;
        cap = new_cap;
      }
      queue[tail++] = (exfat_dir_visit_t){
          child.first_cluster, child.data_length, child.contig};
    }
    if (!rc && cur.error)
      rc = cur.error;
    exfat_cursor_free(&cur);
  }
  kfree(queue);
  return rc;
}

static int exfat_check_move(exfat_mount_t *mnt, const exfat_entry_info_t *source,
                            uint32_t parent) {
  int rc = 0;
  bool need_disk_scan = false;
  spinlock_acquire(&mnt->nodes_lock);
  uint32_t depth = 0;
  uint32_t cur = parent;
  while (cur != mnt->root_cluster) {
    if (cur == source->first_cluster) {
      rc = -EINVAL;
      break;
    }
    exfat_node_t *node = mnt->nodes;
    while (node && (node->node.impl != cur || node->unlinked ||
                    (node->node.flags & FS_TYPE_MASK) != FS_DIRECTORY))
      node = node->next;
    if (!node) {
      need_disk_scan = true;
      break;
    }
    if (++depth > mnt->cluster_count) {
      rc = -EIO;
      break;
    }
    cur = node->parent_cluster;
  }
  spinlock_release(&mnt->nodes_lock);
  if (!rc && need_disk_scan)
    return exfat_subtree_contains(mnt, source, parent);
  return rc;
}

int exfat_rename_cross(vfs_node_t *old_dir, char *old_name,
                       vfs_node_t *new_dir, char *new_name) {
  exfat_mount_t *mnt = old_dir->device;
  if (new_dir->device != mnt)
    return -EXDEV;
  if (strlen(new_name) >= sizeof(new_dir->name))
    return -ENAMETOOLONG;
  uint16_t utf16[255];
  int length = exfat_utf8_to_utf16(new_name, utf16, true);
  if (length < 0)
    return length;
  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  exfat_entry_info_t source, target;
  exfat_node_t *src_live = NULL, *dst_live = NULL;
  exfat_entry_location_t location;
  exfat_stream_t grown = {0};
  uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE];
  rc = mnt->write_failed ? -EROFS : exfat_lookup_info(old_dir, old_name, &source);
  if (rc)
    goto out;
  if ((source.attributes & EXFAT_ATTR_DIR) &&
      (rc = exfat_check_move(mnt, &source, new_dir->impl)))
    goto out;
  rc = exfat_lookup_info(new_dir, new_name, &target);
  if (!rc && target.location.slots[0] != source.location.slots[0]) {
    if ((source.attributes ^ target.attributes) & EXFAT_ATTR_DIR) {
      rc = (source.attributes & EXFAT_ATTR_DIR) ? -ENOTDIR : -EISDIR;
      goto out;
    }
    if ((target.attributes & EXFAT_ATTR_DIR) && (rc = exfat_empty_directory(mnt, &target)))
      goto out;
    dst_live = exfat_live_ref(mnt, target.location.slots[0]);
    rc = exfat_remove_set(&tx, &target, dst_live);
    if (rc)
      goto out;
  } else if (rc && rc != -ENOENT) {
    goto out;
  }
  rc = exfat_load_set(&tx, &source.location, set);
  if (!rc)
    rc = exfat_clear_set(&tx, &source);
  if (rc)
    goto out;
  unsigned old_names = (set[1][3] + 14) / 15;
  unsigned extra = source.location.count - 2 - old_names;
  unsigned names = (length + 14) / 15;
  if (2 + names + extra > EXFAT_MAX_ENTRIES) {
    rc = -ENAMETOOLONG;
    goto out;
  }
  if (extra)
    memmove(set[2 + names], set[2 + old_names], extra * EXFAT_ENTRY_SIZE);
  exfat_set_name(mnt, set, utf16, (unsigned)length);
  set[0][1] += extra;
  rc = exfat_find_slots(&tx, new_dir, 2 + names + extra, &location, &grown);
  if (!rc && grown.length)
    rc = exfat_update_stream(&tx, (exfat_node_t *)new_dir, &grown,
                              (uint32_t)rtc_get_timestamp());
  if (!rc)
    rc = exfat_store_set(&tx, &location, set);
  if (!rc)
    rc = exfat_tx_commit(&tx);
  if (!rc) {
    if (grown.length)
      exfat_apply_stream((exfat_node_t *)new_dir, &grown);
    if (dst_live)
      exfat_mark_unlinked(mnt, dst_live);
    src_live = exfat_live_ref(mnt, source.location.slots[0]);
    if (src_live) {
      spinlock_acquire(&mnt->nodes_lock);
      src_live->location = location;
      src_live->parent_cluster = new_dir->impl;
      memcpy(src_live->node.name, new_name, strlen(new_name) + 1);
      spinlock_release(&mnt->nodes_lock);
    }
  }
out:
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  if (src_live)
    vfs_close(&src_live->node);
  if (dst_live) {
    if (!rc)
      vfs_node_retire(&dst_live->node);
    vfs_close(&dst_live->node);
  }
  return rc;
}

int exfat_rename_impl(vfs_node_t *dir, char *old_name, char *new_name) {
  return exfat_rename_cross(dir, old_name, dir, new_name);
}

static uint64_t exfat_mmap_overwrite(vfs_node_t *node, uint64_t address,
                                    uint64_t length, uint64_t prot,
                                    uint64_t flags, uint64_t offset) {
  (void)node;
  (void)address;
  (void)length;
  (void)prot;
  (void)flags;
  (void)offset;
  return (uint64_t)-EOPNOTSUPP;
}

static uint32_t exfat_read_locked(vfs_node_t *node, uint64_t offset,
                                   uint32_t size, uint8_t *buffer) {
  exfat_mount_t *mnt = node->device;
  if (!mnt->writable)
    return exfat_read_impl(node, offset, size, buffer);
  int rc = exfat_begin_write(mnt);
  if (rc)
    return (uint32_t)rc;
  uint32_t result = exfat_read_impl(node, offset, size, buffer);
  exfat_end_write(mnt);
  return result;
}

static uint32_t exfat_read_legacy(vfs_node_t *node, uint32_t offset,
                                  uint32_t size, uint8_t *buffer) {
  return exfat_read_locked(node, offset, size, buffer);
}

static uint32_t exfat_write_legacy(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  return exfat_write_file(node, offset, size, buffer, NULL, true);
}

static uint64_t exfat_size(vfs_node_t *node) {
  return __atomic_load_n(&((exfat_node_t *)node)->data_length, __ATOMIC_ACQUIRE);
}

static const struct vfs_io64 exfat_read_ops = {
    .size = exfat_size, .read = exfat_read_locked,
};
static const struct vfs_io64 exfat_overwrite_ops = {
    .size = exfat_size, .read = exfat_read_locked, .write = exfat_write_impl,
};
static const struct vfs_io64 exfat_write_ops = {
    .size = exfat_size, .read = exfat_read_locked, .write = exfat_write_impl,
    .append = exfat_append_impl, .truncate = exfat_truncate_impl,
};

static void exfat_copy_utf8_name(char *dst, size_t cap, const char *src) {
  size_t len = strlen(src);
  if (len >= cap) {
    len = cap - 1;
    while (len > 0 && (((const uint8_t *)src)[len] & 0xC0u) == 0x80u)
      len--;
  }
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static uint64_t exfat_file_capacity(const exfat_mount_t *mnt,
                                    uint32_t first_cluster, bool contig) {
  uint32_t available = contig && first_cluster >= 2 &&
                               first_cluster <= mnt->cluster_count + 1
                           ? mnt->cluster_count + 2 - first_cluster
                           : mnt->cluster_count;
  return (uint64_t)available * mnt->bytes_per_cluster;
}

static int exfat_fallocate_impl(vfs_node_t *node, int mode, uint32_t offset,
                                uint32_t len) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device ||
      !len || len > UINT32_MAX - offset)
    return -EINVAL;
  if (mode != 0)
    return -EOPNOTSUPP;
  exfat_mount_t *mnt = node->device;
  if (!mnt->writable)
    return -EROFS;
  if (mnt->overwrite_only)
    return -EOPNOTSUPP;

  exfat_node_t *entry = (exfat_node_t *)node;
  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  exfat_stream_t stream = exfat_node_stream(entry);
  uint64_t old_length = stream.length;
  uint64_t end = (uint64_t)offset + len;
  rc = mnt->write_failed ? -EROFS : exfat_validate_stream(&tx, entry);
  if (!rc && end > stream.length) {
    uint32_t now = (uint32_t)rtc_get_timestamp();
    rc = exfat_resize_stream(&tx, &stream, end);
    if (!rc)
      rc = exfat_update_stream(&tx, entry, &stream, now);
    if (!rc)
      rc = exfat_tx_commit(&tx);
    if (!rc) {
      exfat_apply_stream(entry, &stream);
      node->mtime = node->ctime = now;
      if (old_length <= UINT32_MAX && stream.length > UINT32_MAX)
        vfs_cache_invalidate(node, 0xFFFFF000u);
    }
  }
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  return rc;
}

int exfat_chmod_impl(vfs_node_t *node, uint16_t permission) {
  if (!node || !node->device)
    return -EINVAL;
  exfat_mount_t *mnt = (exfat_mount_t *)node->device;
  if (!mnt->writable || mnt->write_failed)
    return -EROFS;
  if (mnt->overwrite_only)
    return -EOPNOTSUPP;
  if (exfat_is_root(mnt, node)) {
    node->mask = (permission & 0222) ? 0755 : 0555;
    return 0;
  }

  exfat_node_t *entry = (exfat_node_t *)node;
  bool want_write = (permission & 0222) != 0;
  if (!want_write && (node->flags & FS_TYPE_MASK) == FS_FILE)
    vfs_cache_sync(node);

  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE];
  uint16_t attrs = 0;
  rc = mnt->write_failed ? -EROFS : 0;
  if (!rc && !entry->unlinked) {
    rc = exfat_load_set(&tx, &entry->location, set);
    if (!rc && (entry->location.count < 3 || set[0][0] != EXFAT_TYPE_FILE))
      rc = -EIO;
    if (!rc) {
      attrs = exfat_le16(set[0] + 4);
      if (want_write)
        attrs &= (uint16_t)~EXFAT_ATTR_READONLY;
      else
        attrs |= EXFAT_ATTR_READONLY;
      exfat_store16(set[0] + 4, attrs);
      rc = exfat_store_set(&tx, &entry->location, set);
    }
    if (!rc)
      rc = exfat_tx_commit(&tx);
  }
  if (!rc) {
    node->mask = want_write ? 0755 : 0555;
    if ((node->flags & FS_TYPE_MASK) == FS_FILE) {
      uint64_t capacity = exfat_file_capacity(
          mnt, node->impl, (node->flags & FS_EXFAT_CONTIG) != 0);
      if (want_write && entry->data_length <= capacity) {
        node->flags &= ~(FS_READONLY | FS_READONLY_FILE);
        node->write = exfat_write_legacy;
        node->io64 = &exfat_write_ops;
      static const struct vfs_node_ops exfat_file_full_ops_u = {
          .fallocate = exfat_fallocate_impl,
          .chmod = exfat_chmod_impl,
          .statfs = exfat_statfs_impl,
      };
      node->ops = &exfat_file_full_ops_u;
      } else {
        node->flags |= FS_READONLY | FS_READONLY_FILE;
        node->write = NULL;
        node->io64 = &exfat_read_ops;
      static const struct vfs_node_ops exfat_file_chm_ops_u = {
          .chmod = exfat_chmod_impl,
          .statfs = exfat_statfs_impl,
      };
      node->ops = &exfat_file_chm_ops_u;
      }
    }
  }
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  return rc;
}

int exfat_utime_impl(vfs_node_t *node, uint32_t atime, uint32_t mtime) {
  if (!node || !node->device)
    return -EINVAL;
  exfat_mount_t *mnt = (exfat_mount_t *)node->device;
  if (!mnt->writable || mnt->write_failed)
    return -EROFS;
  if (mnt->overwrite_only)
    return -EOPNOTSUPP;
  if (exfat_is_root(mnt, node)) {
    node->atime = atime;
    node->mtime = mtime;
    return 0;
  }

  exfat_node_t *entry = (exfat_node_t *)node;
  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE];
  rc = mnt->write_failed ? -EROFS : 0;
  if (!rc && !entry->unlinked) {
    rc = exfat_load_set(&tx, &entry->location, set);
    if (!rc && (entry->location.count < 3 || set[0][0] != EXFAT_TYPE_FILE))
      rc = -EIO;
    if (!rc) {
      exfat_store32(set[0] + 12, exfat_disk_time(mtime));
      set[0][21] = exfat_disk_cs(mtime);
      set[0][23] = 0x80; /* UTC */
      exfat_store32(set[0] + 16, exfat_disk_time(atime));
      set[0][24] = 0x80; /* UTC */
      rc = exfat_store_set(&tx, &entry->location, set);
    }
    if (!rc)
      rc = exfat_tx_commit(&tx);
  }
  if (!rc) {
    node->atime = atime;
    node->mtime = mtime;
  }
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  return rc;
}

void exfat_set_dir_ops(vfs_node_t *node, exfat_mount_t *mnt) {
  node->readdir = exfat_readdir_impl;
  node->finddir = exfat_finddir_impl;
  node->mask = 0555;
  static const struct vfs_node_ops exfat_ro_ops = {
      .statfs = exfat_statfs_impl,
  };
  static const struct vfs_node_ops exfat_dir_rw_ops = {
      .create = exfat_create_impl,
      .mkdir = exfat_mkdir_impl,
      .unlink = exfat_unlink_impl,
      .rmdir = exfat_rmdir_impl,
      .rename = exfat_rename_impl,
      .chmod = exfat_chmod_impl,
      .statfs = exfat_statfs_impl,
  };
  if (mnt->writable && !mnt->overwrite_only) {
    node->flags |= FS_DENTRY_NOCACHE;
    node->mask = 0755;
    node->ops = &exfat_dir_rw_ops;
  } else {
    node->ops = &exfat_ro_ops;
  }
}

static uint32_t exfat_inode(const exfat_entry_info_t *info) {
  uint64_t slot = info->location.slots[0] / EXFAT_ENTRY_SIZE;
  return (uint32_t)(slot ^ (slot >> 32)) | 0x80000000u;
}

static vfs_node_t *exfat_make_vfs_node(vfs_node_t *parent,
                                       const exfat_entry_info_t *info) {
  exfat_mount_t *mnt = parent->device;
  bool full = mnt->writable && !mnt->overwrite_only;
  exfat_node_t *entry = full ? exfat_live_ref(mnt, info->location.slots[0]) : NULL;
  if (entry)
    return &entry->node;
  entry = kcalloc(1, sizeof(*entry));
  if (!entry)
    return NULL;
  vfs_node_t *node = &entry->node;
  vfs_node_init(node);
  entry->location = info->location;
  entry->parent_cluster = parent->impl;

  exfat_copy_utf8_name(node->name, sizeof(node->name), info->name);

  node->impl = info->first_cluster;
  node->inode = exfat_inode(info);
  node->length = (info->data_length > UINT32_MAX) ? UINT32_MAX
                                                  : (uint32_t)info->data_length;
  entry->data_length = info->data_length;
  entry->valid_data_length = info->valid_data_length;
  node->device = mnt;
  node->atime = info->atime;
  node->mtime = info->mtime;
  node->ctime = info->ctime;

  uint32_t contig_flag = info->contig ? FS_EXFAT_CONTIG : 0;
  node->mask = 0555;
  if (info->attributes & EXFAT_ATTR_DIR) {
    node->flags = FS_DIRECTORY | FS_AUTODESTROY | contig_flag;
    if (!mnt->writable || !info->checksum_ok || info->data_length > UINT32_MAX)
      node->flags |= FS_READONLY;
    exfat_set_dir_ops(node, mnt);
    static const struct vfs_node_ops exfat_dir_nochm_ops = {
        .create = exfat_create_impl,
        .mkdir = exfat_mkdir_impl,
        .unlink = exfat_unlink_impl,
        .rmdir = exfat_rmdir_impl,
        .rename = exfat_rename_impl,
        .statfs = exfat_statfs_impl,
    };
    if (full && !info->checksum_ok)
      node->ops = &exfat_dir_nochm_ops;
    else if (full && (info->attributes & EXFAT_ATTR_READONLY))
      node->mask = 0555;
  } else {
    static const struct vfs_node_ops exfat_file_ro_ops = {
        .statfs = exfat_statfs_impl,
    };
    static const struct vfs_node_ops exfat_file_chm_ops = {
        .chmod = exfat_chmod_impl,
        .statfs = exfat_statfs_impl,
    };
    static const struct vfs_node_ops exfat_file_full_ops = {
        .fallocate = exfat_fallocate_impl,
        .chmod = exfat_chmod_impl,
        .statfs = exfat_statfs_impl,
    };
    node->flags = FS_FILE | FS_AUTODESTROY | contig_flag;
    node->read = exfat_read_legacy;
    node->io64 = &exfat_read_ops;
    uint64_t capacity = exfat_file_capacity(mnt, info->first_cluster, info->contig);
    bool can_falloc = false;
    if (mnt->writable && info->checksum_ok &&
        !(info->attributes & EXFAT_ATTR_READONLY) &&
        (full || info->valid_data_length) && info->data_length <= capacity) {
      node->mask = 0755;
      node->write = exfat_write_legacy;
      node->io64 = full ? &exfat_write_ops : &exfat_overwrite_ops;
      if (full) {
        node->flags |= FS_PAGE_CACHE;
        can_falloc = true;
      } else {
        node->mmap = exfat_mmap_overwrite;
      }
    } else {
      node->flags |= FS_PAGE_CACHE | FS_READONLY | (full ? FS_READONLY_FILE : 0);
    }
    if (can_falloc && full && info->checksum_ok && info->data_length <= capacity)
      node->ops = &exfat_file_full_ops;
    else if (full && info->checksum_ok && info->data_length <= capacity)
      node->ops = &exfat_file_chm_ops;
    else
      node->ops = &exfat_file_ro_ops;
  }
  node->destroy = exfat_node_destroy;
  __atomic_add_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL);
  if (full) {
    node->flags |= FS_DENTRY_NOCACHE;
    spinlock_acquire(&mnt->nodes_lock);
    entry->next = mnt->nodes;
    mnt->nodes = entry;
    spinlock_release(&mnt->nodes_lock);
  }
  return node;
}

struct dirent *exfat_readdir_impl(vfs_node_t *node, uint64_t index) {
  exfat_mount_t *mnt = (exfat_mount_t *)node->device;
  if (!mnt)
    return NULL;

  bool locked = mnt->writable && !mnt->overwrite_only;
  if (locked && exfat_begin_write(mnt))
    return NULL;
  exfat_dir_cursor_t cur;
  if (exfat_dir_init(&cur, node) != 0) {
    if (locked)
      exfat_end_write(mnt);
    return NULL;
  }

  struct dirent *ret = NULL;
  struct dirent *dre = vfs_readdir_buffer();
  memset(dre, 0, sizeof(*dre));

  exfat_entry_info_t info;
  uint64_t idx = 0;
  while (exfat_cursor_next_item(&cur, &info)) {
    if (idx == index) {
      exfat_copy_utf8_name(dre->name, sizeof(dre->name), info.name);
      dre->ino = exfat_inode(&info);
      dre->d_type = (info.attributes & EXFAT_ATTR_DIR) ? DT_DIR : DT_REG;
      ret = dre;
      break;
    }
    idx++;
  }

  exfat_cursor_free(&cur);
  if (locked)
    exfat_end_write(mnt);
  return ret;
}

vfs_node_t *exfat_finddir_impl(vfs_node_t *node, char *name) {
  exfat_mount_t *mnt = (exfat_mount_t *)node->device;
  if (!mnt || !name)
    return NULL;

  bool locked = mnt->writable && !mnt->overwrite_only;
  if (locked && exfat_begin_write(mnt))
    return NULL;

  vfs_node_t *result = NULL;
  exfat_entry_info_t info;
  if (exfat_lookup_info(node, name, &info) == 0)
    result = exfat_make_vfs_node(node, &info);
  if (locked)
    exfat_end_write(mnt);
  return result;
}

int exfat_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
  exfat_mount_t *mnt = node ? (exfat_mount_t *)node->device : NULL;
  if (!mnt || !buf)
    return -1;

  bool locked = mnt->writable && !mnt->overwrite_only;
  if (locked && exfat_begin_write(mnt))
    return -EINTR;
  uint64_t total = mnt->cluster_count;
  uint64_t free_clusters = 0;

  if (exfat_is_valid_cluster(mnt, mnt->bitmap_cluster) &&
      mnt->bitmap_length > 0) {
    uint8_t *cbuf = kmalloc(mnt->bytes_per_cluster);
    if (cbuf) {
      uint32_t c = mnt->bitmap_cluster;
      uint64_t remaining_clusters = total;
      uint64_t bytes_left = mnt->bitmap_length;
      while (exfat_is_valid_cluster(mnt, c) && remaining_clusters > 0 &&
             bytes_left > 0) {
        if (exfat_read_cluster(mnt, c, cbuf) != 0)
          break;
        uint64_t chunk = bytes_left < mnt->bytes_per_cluster
                             ? bytes_left
                             : mnt->bytes_per_cluster;
        for (uint64_t i = 0; i < chunk && remaining_clusters > 0; i++) {
          uint8_t b = cbuf[i];
          uint64_t bits = remaining_clusters < 8 ? remaining_clusters : 8;
          for (uint64_t bit = 0; bit < bits; bit++) {
            if (!(b & (1u << bit)))
              free_clusters++;
          }
          remaining_clusters -= bits;
        }
        bytes_left -= chunk;
        c = exfat_next_cluster(mnt, c, false);
      }
      kfree(cbuf);
    }
  }

  buf->f_type = EXFAT_SUPER_MAGIC;
  buf->f_bsize = (int64_t)mnt->bytes_per_cluster;
  buf->f_blocks = (int64_t)total;
  buf->f_bfree = (int64_t)free_clusters;
  buf->f_bavail = (int64_t)free_clusters;
  buf->f_files = (int64_t)total;
  buf->f_ffree = (int64_t)free_clusters;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = sizeof(node->name) - 1;
  buf->f_frsize = (int64_t)mnt->bytes_per_cluster;
  buf->f_flags = mnt->writable && !mnt->write_failed ? 0 : 1; /* ST_RDONLY */
  if (locked)
    exfat_end_write(mnt);
  return 0;
}
