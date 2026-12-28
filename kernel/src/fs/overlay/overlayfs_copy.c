#include "overlayfs_internal.h"
#define OVL_EOPNOTSUPP 95
#define OVL_COPY_CHUNK 8192

static int ovl_copy_up_node(vfs_node_t *node);

/* ------------------------------------------------------------------ */
/* copy-up                                                             */
/* ------------------------------------------------------------------ */

static void ovl_copy_meta(vfs_node_t *src, vfs_node_t *dst) {
  if (!src || !dst)
    return;
  vfs_chmod(dst, (uint16_t)(src->mask & 07777));
  vfs_chown(dst, src->uid, src->gid);
}

static int ovl_copy_file_data(vfs_node_t *src, vfs_node_t *dst) {
  uint64_t size = vfs_size(src);
  uint8_t *buf = kmalloc(OVL_COPY_CHUNK);
  if (!buf)
    return -OVL_ENOMEM;
  uint64_t off = 0;
  int rc = 0;
  while (off < size) {
    uint32_t chunk = size - off > OVL_COPY_CHUNK ? OVL_COPY_CHUNK
                                                 : (uint32_t)(size - off);
    uint32_t got = vfs_read(src, off, chunk, buf);
    if ((int32_t)got < 0) {
      rc = (int)got;
      break;
    }
    if (got == 0)
      break;
    uint32_t put = vfs_write(dst, off, got, buf);
    if (put != got) {
      rc = (int32_t)put < 0 ? (int)put : -OVL_EIO;
      break;
    }
    off += got;
  }
  if (!rc && off < size)
    vfs_truncate(dst, size); /* sparse tail reads as zeros */
  kfree(buf);
  return rc;
}

/* Ensure the upper directory at merged-relative `relpath` exists,
 * creating (and metadata-copying) any missing components from the topmost
 * lower layer that has them. Returns the upper directory with one
 * reference owned by the caller. */
int ovl_ensure_upper_dir(overlay_sb_t *sb, const char *relpath,
                                vfs_node_t **out) {
  vfs_node_t *cur = sb->upper_root;
  vfs_open(cur);
  vfs_node_t *lowers_cur[OVERLAY_MAX_LOWER] = {0};
  for (int i = 0; i < sb->n_lower; i++) {
    lowers_cur[i] = sb->lowers[i];
    if (lowers_cur[i])
      vfs_open(lowers_cur[i]);
  }

  if (relpath && relpath[0]) {
    char *copy = ovl_strdup(relpath);
    if (!copy)
      goto nomem;
    char *p = copy;
    while (*p) {
      while (*p == '/')
        p++;
      if (!*p)
        break;
      char *slash = strchr(p, '/');
      if (slash)
        *slash = '\0';
      const char *comp = p;

      vfs_node_t *lowers_next[OVERLAY_MAX_LOWER] = {0};
      vfs_node_t *meta_src = NULL;
      for (int i = 0; i < sb->n_lower; i++) {
        if (!lowers_cur[i])
          continue;
        lowers_next[i] = ovl_backend_finddir(lowers_cur[i], comp);
        if (lowers_next[i] && !meta_src)
          meta_src = lowers_next[i];
      }

      vfs_node_t *up = ovl_backend_finddir(cur, comp);
      bool had_whiteout = false;
      if (!up) {
        had_whiteout = ovl_remove_whiteout(cur, comp);
        uint16_t perm = meta_src ? (uint16_t)(meta_src->mask & 07777) : 0755;
        int rc = vfs_mkdir(cur, (char *)comp, perm);
        if (rc != 0) {
          if (up)
            vfs_close(up);
          for (int i = 0; i < sb->n_lower; i++)
            if (lowers_next[i])
              vfs_close(lowers_next[i]);
          vfs_close(cur);
          for (int i = 0; i < sb->n_lower; i++)
            if (lowers_cur[i])
              vfs_close(lowers_cur[i]);
          kfree(copy);
          return rc < -1 ? rc : -OVL_EIO;
        }
        up = ovl_backend_finddir(cur, comp);
        if (!up) {
          for (int i = 0; i < sb->n_lower; i++)
            if (lowers_next[i])
              vfs_close(lowers_next[i]);
          vfs_close(cur);
          for (int i = 0; i < sb->n_lower; i++)
            if (lowers_cur[i])
              vfs_close(lowers_cur[i]);
          kfree(copy);
          return -OVL_EIO;
        }
        if (meta_src)
          ovl_copy_meta(meta_src, up);
        if (had_whiteout)
          ovl_create_opaque_marker(up);
      }

      vfs_close(cur);
      for (int i = 0; i < sb->n_lower; i++)
        if (lowers_cur[i])
          vfs_close(lowers_cur[i]);
      cur = up;
      for (int i = 0; i < sb->n_lower; i++)
        lowers_cur[i] = lowers_next[i];

      p = slash ? slash + 1 : p + strlen(p);
    }
    kfree(copy);
  }

  for (int i = 0; i < sb->n_lower; i++)
    if (lowers_cur[i])
      vfs_close(lowers_cur[i]);
  *out = cur;
  return 0;

nomem:
  vfs_close(cur);
  for (int i = 0; i < sb->n_lower; i++)
    if (lowers_cur[i])
      vfs_close(lowers_cur[i]);
  return -OVL_ENOMEM;
}

/* Split an inode path into parent path and basename (both allocated;
 * parent is "" at the root level). */
static void ovl_split_path(const char *path, char **parent_out,
                           const char **base_out) {
  const char *slash = strrchr(path, '/');
  if (!slash) {
    *parent_out = ovl_strdup("");
    *base_out = path;
    return;
  }
  size_t plen = (size_t)(slash - path);
  char *parent = kmalloc(plen + 1);
  if (parent) {
    memcpy(parent, path, plen);
    parent[plen] = '\0';
  }
  *parent_out = parent;
  *base_out = slash + 1;
}

int ovl_copy_leaf(vfs_node_t *src, vfs_node_t *dst_parent,
                         const char *name) {
  uint32_t type = ovl_type_of(src);
  int rc;
  vfs_node_t *dst = ovl_backend_finddir(dst_parent, name);
  if (dst) {
    /* Upper already has this name: merge for dirs, keep upper for leaves. */
    if (type == FS_DIRECTORY && ovl_type_of(dst) == FS_DIRECTORY)
      rc = ovl_copy_tree(src, dst_parent, name);
    else
      rc = 0;
    vfs_close(dst);
    return rc;
  }
  ovl_remove_whiteout(dst_parent, name);
  switch (type) {
  case FS_FILE:
    rc = vfs_create(dst_parent, (char *)name,
                    (uint16_t)(src->mask & 07777));
    if (rc)
      return rc < -1 ? rc : -OVL_EIO;
    dst = ovl_backend_finddir(dst_parent, name);
    if (!dst)
      return -OVL_EIO;
    rc = ovl_copy_file_data(src, dst);
    if (!rc)
      ovl_copy_meta(src, dst);
    vfs_close(dst);
    return rc;
  case FS_SYMLINK: {
    char target[1024];
    int len = vfs_readlink(src, target, sizeof(target) - 1);
    if (len < 0)
      return len;
    target[len] = '\0';
    rc = vfs_symlink(dst_parent, (char *)name, target);
    return rc;
  }
  case FS_DIRECTORY:
    return ovl_copy_tree(src, dst_parent, name);
  default: /* devices, pipes, sockets: best effort recreation */
    rc = vfs_mknod(dst_parent, (char *)name,
                   (uint16_t)(src->mask & 07777), type, NULL);
    if (!rc) {
      dst = ovl_backend_finddir(dst_parent, name);
      if (dst) {
        ovl_copy_meta(src, dst);
        if (type == FS_CHARDEV || type == FS_BLOCKDEV)
          dst->inode = src->inode; /* this kernel keeps rdev in inode */
        vfs_close(dst);
      }
    }
    return rc;
  }
}

int ovl_copy_tree(vfs_node_t *src, vfs_node_t *dst_parent,
                         const char *name) {
  uint32_t type = ovl_type_of(src);
  if (type != FS_DIRECTORY)
    return ovl_copy_leaf(src, dst_parent, name);

  vfs_node_t *dst = ovl_backend_finddir(dst_parent, name);
  bool created = false;
  if (!dst) {
    ovl_remove_whiteout(dst_parent, name);
    int rc = vfs_mkdir(dst_parent, (char *)name,
                       (uint16_t)(src->mask & 07777));
    if (rc)
      return rc < -1 ? rc : -OVL_EIO;
    dst = ovl_backend_finddir(dst_parent, name);
    if (!dst)
      return -OVL_EIO;
    created = true;
    ovl_copy_meta(src, dst);
  } else if (ovl_type_of(dst) != FS_DIRECTORY) {
    vfs_close(dst);
    return -OVL_EEXIST;
  }

  ovl_entry_list_t entries;
  int rc = ovl_collect_dir(src, &entries);
  if (!rc) {
    for (uint32_t i = 0; i < entries.count && !rc; i++) {
      const char *child_name = entries.items[i].name;
      if (ovl_is_reserved(child_name))
        continue;
      if (!created) {
        /* Pre-existing upper dir: a whiteout there hides this child. */
        if (strlen(child_name) <= OVL_WH_MAX_NAME) {
          char wh[VFS_NAME_MAX + 1];
          snprintf(wh, sizeof(wh), "%s%s", OVL_WHITEOUT_PREFIX, child_name);
          vfs_node_t *marker = ovl_backend_finddir(dst, wh);
          if (marker) {
            vfs_close(marker);
            continue;
          }
        }
      }
      vfs_node_t *child = ovl_backend_finddir(src, child_name);
      if (!child)
        continue;
      rc = ovl_copy_tree(child, dst, child_name);
      vfs_close(child);
    }
  }
  kfree(entries.items);
  vfs_close(dst);
  return rc;
}

/* Materialise this inode in the upper layer. Directories are copied up
 * shallowly (children stay merged from below); regular files get their
 * data copied. No-op when an upper node already exists. */
static int ovl_copy_up_node(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ino->upper)
    return 0;
  vfs_node_t *top = ovl_top_lower(ino);
  if (!top)
    return -OVL_ENOENT;
  uint32_t type = ovl_type_of(top);
  overlay_sb_t *sb = ino->sb;

  if (type == FS_DIRECTORY) {
    vfs_node_t *up = NULL;
    int rc = ovl_ensure_upper_dir(sb, ino->path, &up);
    if (rc)
      return rc;
    ino->upper = up;
    ovl_copy_meta(top, up);
    ovl_sync_meta(node);
    return 0;
  }

  char *parent_path = NULL;
  const char *base = NULL;
  ovl_split_path(ino->path, &parent_path, &base);
  if (!parent_path)
    return -OVL_ENOMEM;
  vfs_node_t *uparent = NULL;
  int rc = ovl_ensure_upper_dir(sb, parent_path, &uparent);
  kfree(parent_path);
  if (rc)
    return rc;

  rc = ovl_copy_leaf(top, uparent, base);
  if (!rc) {
    ino->upper = ovl_backend_finddir(uparent, base);
    if (!ino->upper)
      rc = -OVL_EIO;
  }
  vfs_close(uparent);
  if (!rc)
    ovl_sync_meta(node);
  return rc;
}

/* Recursively copy up a merged directory: the directory itself (shallow)
 * plus every visible descendant, so a rename can move the upper tree
 * without losing lower-only children. */
int ovl_copy_up_tree(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  int rc = ovl_copy_up_node(node);
  if (rc || ovl_type_of(ovl_eff(ino)) != FS_DIRECTORY)
    return rc;
  if (ovl_build_snapshot(ino) != 0)
    return -OVL_ENOMEM;
  /* Snapshot names are stable strings; walk a private copy of the list
   * because children lookups rebuild nothing on this node. */
  uint32_t count = ino->snap_count;
  for (uint32_t i = 0; i < count; i++) {
    char name[VFS_NAME_MAX + 1];
    spinlock_acquire(&ino->snap_lock);
    if (i >= ino->snap_count) {
      spinlock_release(&ino->snap_lock);
      break;
    }
    strncpy(name, ino->snap[i].name, sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    spinlock_release(&ino->snap_lock);
    vfs_node_t *child = ovl_op_finddir(node, name);
    if (!child)
      continue;
    rc = ovl_copy_up_tree(child);
    vfs_close(child);
    if (rc)
      return rc;
  }
  return 0;
}

/* Delete an upper-layer tree (rename fallback). `parent` is a backing
 * upper directory; errors are accumulated, first one wins. */
int ovl_delete_tree(vfs_node_t *parent, const char *name) {
  vfs_node_t *node = ovl_backend_finddir(parent, name);
  if (!node)
    return 0;
  int rc = 0;
  if (ovl_type_of(node) == FS_DIRECTORY) {
    ovl_entry_list_t entries;
    rc = ovl_collect_dir(node, &entries);
    if (!rc) {
      for (uint32_t i = 0; i < entries.count && !rc; i++)
        rc = ovl_delete_tree(node, entries.items[i].name);
    }
    kfree(entries.items);
    if (!rc) {
      rc = vfs_rmdir(parent, (char *)name);
      if (rc == -1)
        rc = -OVL_EIO;
    }
  } else {
    rc = vfs_unlink(parent, (char *)name);
    if (rc == -1)
      rc = -OVL_EIO;
  }
  vfs_close(node);
  return rc;
}

/* ------------------------------------------------------------------ */
/* file operations                                                     */
/* ------------------------------------------------------------------ */

uint32_t ovl_op_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 0;
  vfs_node_t *eff = ovl_eff(ino);
  if (!eff)
    return 0;
  uint32_t got = vfs_read(eff, offset, size, buffer);
  ovl_sync_meta(node);
  return got;
}

uint32_t ovl_op_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return (uint32_t)-OVL_EIO;
  if (!ino->upper) {
    vfs_node_t *top = ovl_top_lower(ino);
    if (!top)
      return (uint32_t)-9; /* EBADF */
    if (ovl_type_of(top) != FS_FILE) {
      /* Non-regular lower nodes (devices, pipes) are used in place. */
      return vfs_write(top, offset, size, buffer);
    }
    int rc = ovl_copy_up_node(node);
    if (rc)
      return (uint32_t)rc;
  }
  uint32_t put = vfs_write(ino->upper, offset, size, buffer);
  ovl_sync_meta(node);
  return put;
}

uint64_t ovl_io64_size(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 0;
  vfs_node_t *eff = ovl_eff(ino);
  return eff ? vfs_size(eff) : 0;
}

uint32_t ovl_io64_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                              uint8_t *buffer) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return (uint32_t)-OVL_EIO;
  vfs_node_t *eff = ovl_eff(ino);
  if (!eff)
    return 0;
  uint32_t got = vfs_read(eff, offset, size, buffer);
  ovl_sync_meta(node);
  return got;
}

uint32_t ovl_io64_write(vfs_node_t *node, uint64_t offset,
                               uint32_t size, uint8_t *buffer) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return (uint32_t)-OVL_EIO;
  if (!ino->upper) {
    vfs_node_t *top = ovl_top_lower(ino);
    if (!top)
      return (uint32_t)-9;
    if (ovl_type_of(top) != FS_FILE)
      return vfs_write(top, offset, size, buffer);
    int rc = ovl_copy_up_node(node);
    if (rc)
      return (uint32_t)rc;
  }
  uint32_t put = vfs_write(ino->upper, offset, size, buffer);
  ovl_sync_meta(node);
  return put;
}

uint32_t ovl_io64_append(vfs_node_t *node, uint32_t size,
                                uint8_t *buffer, uint64_t *end_offset) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !end_offset)
    return (uint32_t)-OVL_EIO;
  if (!ino->upper) {
    int rc = ovl_copy_up_node(node);
    if (rc)
      return (uint32_t)rc;
  }
  uint64_t offset = vfs_size(ino->upper);
  uint32_t put = vfs_write(ino->upper, offset, size, buffer);
  if ((int32_t)put < 0)
    return put;
  *end_offset = offset + put;
  ovl_sync_meta(node);
  return put;
}

int ovl_io64_truncate(vfs_node_t *node, uint64_t size) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (size > UINT32_MAX)
    return -27; /* EFBIG: the 32-bit VFS paths cap regular files here */
  if (!ino->upper) {
    int rc = ovl_copy_up_node(node);
    if (rc)
      return rc;
  }
  int rc = vfs_truncate(ino->upper, size);
  ovl_sync_meta(node);
  return rc;
}

int ovl_op_truncate(vfs_node_t *node, uint32_t size) {
  return ovl_io64_truncate(node, size);
}

int ovl_op_fallocate(vfs_node_t *node, int mode, uint32_t offset,
                            uint32_t len) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (!ino->upper) {
    int rc = ovl_copy_up_node(node);
    if (rc)
      return rc;
  }
  int rc = vfs_fallocate(ino->upper, mode, offset, len);
  ovl_sync_meta(node);
  return rc;
}

uint64_t ovl_op_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                            uint64_t prot, uint64_t flags, uint64_t offset) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !length)
    return (uint64_t)-OVL_EINVAL;
  /* Shared writable mappings must land in the upper layer. Copy up now;
   * faults then go through the generic page-cache path over our
   * read/write ops (the node is mmap_shared_only, so private mappings
   * never reach this handler). */
  if ((prot & 2) && (flags & 1) && !ino->upper) {
    int rc = ovl_copy_up_node(node);
    if (rc)
      return (uint64_t)rc;
  }
  (void)offset;
  return addr ? addr : (uint64_t)-OVL_ENOMEM;
}

int ovl_op_poll(vfs_node_t *node, int events) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 0;
  vfs_node_t *eff = ovl_eff(ino);
  return eff ? vfs_poll(eff, events) : 0;
}

int ovl_op_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -25; /* ENOTTY */
  vfs_node_t *eff = ovl_eff(ino);
  return eff && eff->ioctl ? eff->ioctl(eff, request, arg) : -25;
}

int ovl_op_statfs(vfs_node_t *node, struct statfs_buf *buf) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !buf)
    return -OVL_EINVAL;
  /* Space accounting comes from the writable layer when there is one. */
  vfs_node_t *report = ino->sb->upper_root;
  int rc = report && VFS_OP(report, statfs) ? vfs_statfs(report, buf) : -OVL_EOPNOTSUPP;
  if (rc) {
    vfs_node_t *low_root =
        ino->sb->n_lower ? ino->sb->lowers[0] : NULL;
    if (low_root && VFS_OP(low_root, statfs))
      rc = vfs_statfs(low_root, buf);
  }
  if (rc)
    return rc;
  buf->f_type = OVERLAYFS_MAGIC;
  return 0;
}

int ovl_op_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  vfs_node_t *eff = ovl_eff(ino);
  return eff ? vfs_readlink(eff, buf, size) : -OVL_EINVAL;
}

int ovl_op_chmod(vfs_node_t *node, uint16_t permission) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  int rc = ovl_copy_up_node(node);
  if (rc)
    return rc;
  rc = vfs_chmod(ino->upper, permission);
  ovl_sync_meta(node);
  return rc;
}

int ovl_op_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  int rc = ovl_copy_up_node(node);
  if (rc)
    return rc;
  rc = vfs_chown(ino->upper, uid, gid);
  ovl_sync_meta(node);
  return rc;
}

uint32_t ovl_op_nlink(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 1;
  vfs_node_t *eff = ovl_eff(ino);
  if (eff && VFS_OP(eff, get_nlink))
    return eff->ops->get_nlink(eff);
  return (node->flags & FS_TYPE_MASK) == FS_DIRECTORY ? 2 : 1;
}

/* ------------------------------------------------------------------ */
/* directory mutation operations                                       */
/* ------------------------------------------------------------------ */

int ovl_op_create(vfs_node_t *node, char *name, uint16_t permission) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_EINVAL;
  vfs_node_t *existing = ovl_op_finddir(node, name);
  if (existing) {
    vfs_close(existing);
    return -OVL_EEXIST;
  }
  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  ovl_remove_whiteout(uparent, name);
  rc = vfs_create(uparent, name, permission);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

int ovl_op_mkdir(vfs_node_t *node, char *name, uint16_t permission) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_EINVAL;
  vfs_node_t *existing = ovl_op_finddir(node, name);
  if (existing) {
    vfs_close(existing);
    return -OVL_EEXIST;
  }
  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  bool had_whiteout = ovl_remove_whiteout(uparent, name);
  rc = vfs_mkdir(uparent, name, permission);
  if (!rc && had_whiteout) {
    /* The recreated directory must not resurrect lower children. */
    vfs_node_t *created = ovl_backend_finddir(uparent, name);
    if (created) {
      ovl_create_opaque_marker(created);
      vfs_close(created);
    }
  }
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

int ovl_op_symlink(vfs_node_t *node, char *name, char *target) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_EINVAL;
  vfs_node_t *existing = ovl_op_finddir(node, name);
  if (existing) {
    vfs_close(existing);
    return -OVL_EEXIST;
  }
  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  ovl_remove_whiteout(uparent, name);
  rc = vfs_symlink(uparent, name, target);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

int ovl_op_mknod(vfs_node_t *node, char *name, uint16_t permission,
                        uint32_t flags, void *device) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_EINVAL;
  vfs_node_t *existing = ovl_op_finddir(node, name);
  if (existing) {
    vfs_close(existing);
    return -OVL_EEXIST;
  }
  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  ovl_remove_whiteout(uparent, name);
  rc = vfs_mknod(uparent, name, permission, flags, device);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}
