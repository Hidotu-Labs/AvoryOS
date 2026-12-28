#include "iso9660_parts.h"

/* ------------------------------------------------------------------------- */
/* Directory iteration                                                       */
/* ------------------------------------------------------------------------- */

typedef struct iso_dir_stream {
  iso_mount_t *mnt;
  iso_extent_t root_extent;
  const iso_extent_t *extents;
  uint32_t extent_count;
  uint32_t size;
  uint32_t pos;
  uint32_t loaded_block;
  bool loaded_valid;
  uint8_t *buf;
} iso_dir_stream_t;

static void iso_node_destroy(vfs_node_t *node);

static iso_node_t *iso_node_payload(vfs_node_t *node) {
  if (!node || node->destroy != iso_node_destroy)
    return NULL;
  return (iso_node_t *)node;
}

static int iso_dir_stream_init(iso_dir_stream_t *it, iso_mount_t *mnt,
                               vfs_node_t *node) {
  memset(it, 0, sizeof(*it));
  it->mnt = mnt;
  if (!node)
    return -22;
  it->size = node->length;
  iso_node_t *payload = iso_node_payload(node);
  if (!payload || node == mnt->root_point) {
    it->root_extent.lba = mnt->root_lba;
    it->root_extent.length = mnt->root_size;
    it->extents = &it->root_extent;
    it->extent_count = 1;
  } else {
    if (!payload->extents || payload->extent_count == 0)
      return -5;
    it->extents = payload->extents;
    it->extent_count = payload->extent_count;
  }
  it->buf = kmalloc(ISO9660_BLOCK_SIZE);
  if (!it->buf)
    return -12;
  it->loaded_block = UINT32_MAX;
  return 0;
}

static void iso_dir_stream_free(iso_dir_stream_t *it) {
  if (!it)
    return;
  kfree(it->buf);
  it->buf = NULL;
}

static int iso_dir_stream_read_block(iso_dir_stream_t *it, uint32_t block_idx) {
  if (it->loaded_valid && it->loaded_block == block_idx)
    return 0;
  uint32_t block_start = block_idx * ISO9660_BLOCK_SIZE;
  if (block_start >= it->size)
    return -5;
  uint32_t read_len = it->size - block_start;
  if (read_len > ISO9660_BLOCK_SIZE)
    read_len = ISO9660_BLOCK_SIZE;
  memset(it->buf, 0, ISO9660_BLOCK_SIZE);
  int rc = 0;
  uint32_t done = 0;
  uint32_t skip = block_start;
  for (uint32_t i = 0; i < it->extent_count && done < read_len; i++) {
    uint32_t len = it->extents[i].length;
    if (skip >= len) {
      skip -= len;
      continue;
    }
    uint32_t avail = len - skip;
    uint32_t take = read_len - done;
    if (take > avail)
      take = avail;
    rc = iso_dev_read_bytes(
        it->mnt,
        (uint64_t)it->extents[i].lba * ISO9660_BLOCK_SIZE + skip, take,
        it->buf + done, false);
    if (rc < 0)
      return rc;
    done += take;
    skip = 0;
  }
  if (done != read_len)
    return -5;
  it->loaded_block = block_idx;
  it->loaded_valid = true;
  return 0;
}

static int iso_dir_next_raw(iso_dir_stream_t *it, const uint8_t **rec_out,
                            uint32_t *len_out, uint32_t *pos_out,
                            uint32_t *fallback_ino_out) {
  for (;;) {
    if (it->pos >= it->size)
      return 1;
    uint32_t block_idx = it->pos / ISO9660_BLOCK_SIZE;
    uint32_t in_block = it->pos % ISO9660_BLOCK_SIZE;
    int rc = iso_dir_stream_read_block(it, block_idx);
    if (rc < 0)
      return rc;
    uint8_t len = it->buf[in_block];
    if (len == 0) {
      uint32_t next = (block_idx + 1u) * ISO9660_BLOCK_SIZE;
      if (next <= it->pos)
        return -5;
      it->pos = next;
      continue;
    }
    if (len < 34 || in_block + len > ISO9660_BLOCK_SIZE ||
        it->pos + len > it->size)
      return -5;
    uint32_t rec_pos = it->pos;
    it->pos += len;
    uint32_t dir_lba = it->extents[0].lba;
    uint32_t h = dir_lba * 2654435761u ^
                 (rec_pos * 2246822519u) ^ (dir_lba >> 3);
    if (h == 0)
      h = 1;
    *rec_out = it->buf + in_block;
    *len_out = len;
    *pos_out = rec_pos;
    *fallback_ino_out = h;
    return 0;
  }
}

static int iso_consume_multi_tail(iso_dir_stream_t *it) {
  for (;;) {
    const uint8_t *rec;
    uint32_t len, pos, fino;
    int rc = iso_dir_next_raw(it, &rec, &len, &pos, &fino);
    if (rc != 0)
      return rc < 0 ? rc : 0;
    if (!(rec[25] & ISO_REC_FLAG_MULTI_EXTENT))
      return 0;
  }
}

static int iso_dir_next_logical(iso_dir_stream_t *it, iso_entry_t *out,
                                uint32_t *next_pos, bool want_symlink) {
  for (;;) {
    const uint8_t *rec;
    uint32_t len, pos, fino;
    int rc = iso_dir_next_raw(it, &rec, &len, &pos, &fino);
    if (rc != 0)
      return rc > 0 ? 0 : rc;
    bool multi = (rec[25] & ISO_REC_FLAG_MULTI_EXTENT) != 0;
    rc = iso_parse_dir_record(it->mnt, rec, len, fino, want_symlink, out);
    if (rc < 0) {
      iso_entry_cleanup(out);
      if (multi) {
        int sr = iso_consume_multi_tail(it);
        if (sr < 0)
          return sr;
      }
      if (rc == -12)
        return rc;
      continue;
    }
    if (multi) {
      int sr = iso_consume_multi_tail(it);
      if (sr < 0) {
        iso_entry_cleanup(out);
        return sr;
      }
    }
    if (out->hidden) {
      iso_entry_cleanup(out);
      continue;
    }
    *next_pos = it->pos;
    return 1;
  }
}

/* ------------------------------------------------------------------------- */
/* Node operations                                                           */
/* ------------------------------------------------------------------------- */

static void iso_mount_free(iso_mount_t *mnt) {
  if (!mnt)
    return;
  block_put(mnt->dev);
  kfree(mnt);
}

static void iso_mount_put(iso_mount_t *mnt) {
  if (!mnt)
    return;
  if (__atomic_sub_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL) == 0)
    iso_mount_free(mnt);
}

static void iso_node_destroy(vfs_node_t *node) {
  if (!node)
    return;
  iso_mount_t *mnt = (iso_mount_t *)node->device;
  iso_node_t *in = iso_node_payload(node);
  if (!mnt)
    return;
  if ((node->flags & FS_PERSISTENT) && !(node->flags & FS_DELETED))
    return;
  if (in) {
    kfree(in->extents);
    kfree(in->symlink);
    in->extents = NULL;
    in->extent_count = 0;
    in->symlink = NULL;
  }
  node->device = NULL;
  iso_mount_put(mnt);
}

static uint32_t iso_read_impl(vfs_node_t *node, uint32_t offset,
                              uint32_t size, uint8_t *buffer) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  iso_node_t *in = iso_node_payload(node);
  if (!mnt || !in || !in->extents || in->extent_count == 0)
    return (uint32_t)-5;
  if (offset >= node->length || size == 0)
    return 0;
  if (size > node->length - offset)
    size = node->length - offset;
  if (!buffer)
    return (uint32_t)-14;

  bool user_dst = is_user_ptr((uint64_t)buffer);
  uint32_t done = 0;
  uint32_t skip = offset;
  for (uint32_t i = 0; i < in->extent_count && done < size; i++) {
    uint32_t len = in->extents[i].length;
    if (skip >= len) {
      skip -= len;
      continue;
    }
    uint32_t avail = len - skip;
    uint32_t take = size - done;
    if (take > avail)
      take = avail;
    int rc = iso_dev_read_bytes(
        mnt,
        (uint64_t)in->extents[i].lba * ISO9660_BLOCK_SIZE + skip, take,
        buffer + done, user_dst);
    if (rc < 0)
      return done ? done : (uint32_t)rc;
    done += take;
    skip = 0;
  }
  return done;
}

static int iso_readlink_impl(vfs_node_t *node, char *buf, uint32_t size) {
  if (!node || !buf || size == 0)
    return -1;
  iso_node_t *in = iso_node_payload(node);
  if (!in || !in->symlink)
    return -1;
  uint32_t len = in->symlink_len;
  if (len > size)
    len = size;
  memcpy(buf, in->symlink, len);
  return (int)len;
}

static vfs_node_t *iso_make_node(iso_mount_t *mnt, const iso_entry_t *e,
                                 iso_extent_t *extents, uint32_t extent_count) {
  iso_node_t *in = kcalloc(1, sizeof(*in));
  if (!in)
    return NULL;
  vfs_node_t *node = &in->vfs;
  vfs_node_init(node);
  in->mnt = mnt;
  in->extents = extents;
  in->extent_count = extent_count;

  size_t nlen = strlen(e->name);
  if (nlen > ISO9660_NAME_MAX)
    nlen = ISO9660_NAME_MAX;
  memcpy(node->name, e->name, nlen);
  node->name[nlen] = '\0';
  node->device = mnt;
  node->inode = e->ino ? e->ino : 1;
  node->uid = e->uid;
  node->gid = e->gid;
  node->atime = e->atime;
  node->mtime = e->mtime;
  node->ctime = e->ctime;
  node->mask = e->mode ? e->mode : (e->is_dir ? 0555 : 0444);
  static const struct vfs_node_ops iso_ro_ops = {
      .statfs = iso9660_statfs_impl,
  };
  static const struct vfs_node_ops iso_link_ops = {
      .statfs = iso9660_statfs_impl,
      .readlink = iso_readlink_impl,
  };
  node->ops = &iso_ro_ops;
  node->destroy = iso_node_destroy;
  node->flags = FS_READONLY | FS_AUTODESTROY;

  if (e->is_symlink) {
    node->flags |= FS_SYMLINK;
    in->symlink = e->symlink;
    in->symlink_len = e->symlink_len;
    node->length = e->symlink_len;
    node->ops = &iso_link_ops;
  } else if (e->is_dir) {
    node->flags |= FS_DIRECTORY;
    node->length = e->size;
    node->impl = (extents && extent_count) ? extents[0].lba : e->lba;
    node->readdir = iso_readdir_impl;
    node->readdir_batch = iso_readdir_batch_impl;
    node->finddir = iso_finddir_impl;
  } else {
    node->flags |= FS_FILE | FS_PAGE_CACHE;
    node->length = e->size;
    node->impl = (extents && extent_count) ? extents[0].lba : e->lba;
    node->read = iso_read_impl;
  }
  __atomic_add_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL);
  return node;
}

static int iso_extents_append(iso_extent_t **list, uint32_t *count,
                              uint32_t *cap, uint32_t lba, uint32_t length) {
  if (*count >= ISO9660_MAX_EXTENTS)
    return -27; /* EFBIG */
  if (*count == *cap) {
    uint32_t new_cap = *cap ? *cap * 2u : 4u;
    if (new_cap > ISO9660_MAX_EXTENTS)
      new_cap = ISO9660_MAX_EXTENTS;
    iso_extent_t *grown = kmalloc(new_cap * sizeof(iso_extent_t));
    if (!grown)
      return -12;
    if (*list) {
      memcpy(grown, *list, *count * sizeof(iso_extent_t));
      kfree(*list);
    }
    *list = grown;
    *cap = new_cap;
  }
  (*list)[*count].lba = lba;
  (*list)[*count].length = length;
  (*count)++;
  return 0;
}

vfs_node_t *iso_finddir_impl(vfs_node_t *node, char *name) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || !name || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return NULL;

  iso_dir_stream_t it;
  int rc = iso_dir_stream_init(&it, mnt, node);
  if (rc < 0)
    return NULL;

  bool plain =
      !mnt->rock_ridge && !mnt->joliet_level && !mnt->opt_map_off;
  iso_extent_t *extents = NULL;
  uint32_t extent_count = 0, extent_cap = 0;
  iso_entry_t found_entry;
  memset(&found_entry, 0, sizeof(found_entry));
  bool found = false;

  for (;;) {
    const uint8_t *rec;
    uint32_t len, pos, fino;
    rc = iso_dir_next_raw(&it, &rec, &len, &pos, &fino);
    if (rc != 0)
      break;
    bool multi = (rec[25] & ISO_REC_FLAG_MULTI_EXTENT) != 0;
    iso_entry_t e;
    rc = iso_parse_dir_record(mnt, rec, len, fino, true, &e);
    if (rc < 0) {
      iso_entry_cleanup(&e);
      if (multi) {
        int sr = iso_consume_multi_tail(&it);
        if (sr < 0) {
          rc = sr;
          break;
        }
      }
      if (rc == -12)
        break;
      continue;
    }
    bool match = false;
    if (!e.hidden) {
      if (plain)
        match = strcasecmp(e.name, name) == 0;
      else
        match = strcmp(e.name, name) == 0;
    }
    if (!match) {
      iso_entry_cleanup(&e);
      if (multi) {
        int sr = iso_consume_multi_tail(&it);
        if (sr < 0) {
          rc = sr;
          break;
        }
      }
      continue;
    }

    found = true;
    found_entry = e;
    memset(&e, 0, sizeof(e));

    rc = iso_extents_append(&extents, &extent_count, &extent_cap,
                            found_entry.lba, found_entry.size);
    if (rc < 0)
      break;
    uint64_t total = found_entry.size;

    if (multi) {
      bool more = true;
      while (more) {
        const uint8_t *crec;
        uint32_t clen, cpos, cfino;
        rc = iso_dir_next_raw(&it, &crec, &clen, &cpos, &cfino);
        if (rc != 0) {
          if (rc > 0)
            rc = -5;
          break;
        }
        more = (crec[25] & ISO_REC_FLAG_MULTI_EXTENT) != 0;
        iso_entry_t ce;
        rc = iso_parse_dir_record(mnt, crec, clen, cfino, false, &ce);
        if (rc < 0) {
          iso_entry_cleanup(&ce);
          break;
        }
        total += ce.size;
        if (total > UINT32_MAX) {
          iso_entry_cleanup(&ce);
          rc = -27;
          break;
        }
        rc = iso_extents_append(&extents, &extent_count, &extent_cap, ce.lba,
                                ce.size);
        iso_entry_cleanup(&ce);
        if (rc < 0)
          break;
      }
      found_entry.size = (uint32_t)total;
      if (rc < 0)
        break;
    }
    break;
  }

  iso_dir_stream_free(&it);
  if (!found || rc < 0) {
    if (found)
      iso_entry_cleanup(&found_entry);
    kfree(extents);
    return NULL;
  }
  if (found_entry.is_symlink && !found_entry.symlink) {
    iso_entry_cleanup(&found_entry);
    kfree(extents);
    return NULL;
  }

  vfs_node_t *result =
      iso_make_node(mnt, &found_entry, extents, extent_count);
  if (!result) {
    iso_entry_cleanup(&found_entry);
    kfree(extents);
    return NULL;
  }
  found_entry.symlink = NULL;
  found_entry.symlink_len = 0;
  found_entry.symlink_cap = 0;
  iso_entry_cleanup(&found_entry);
  return result;
}

struct dirent *iso_readdir_impl(vfs_node_t *node, uint64_t cookie) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
      cookie > UINT32_MAX)
    return NULL;
  iso_dir_stream_t it;
  if (iso_dir_stream_init(&it, mnt, node) < 0)
    return NULL;
  if (cookie > it.size) {
    iso_dir_stream_free(&it);
    return NULL;
  }
  it.pos = (uint32_t)cookie;

  iso_entry_t e;
  uint32_t next_pos = 0;
  int rc = iso_dir_next_logical(&it, &e, &next_pos, false);
  iso_dir_stream_free(&it);
  if (rc <= 0)
    return NULL;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));
  size_t nlen = strlen(e.name);
  if (nlen > sizeof(d->name) - 1)
    nlen = sizeof(d->name) - 1;
  memcpy(d->name, e.name, nlen);
  d->name[nlen] = '\0';
  d->ino = e.ino;
  d->d_type = e.is_symlink ? DT_LNK : (e.is_dir ? DT_DIR : DT_REG);
  d->d_off = next_pos;
  iso_entry_cleanup(&e);
  return d;
}

int iso_readdir_batch_impl(vfs_node_t *node, uint64_t cookie,
                                  readdir_emit_t emit, void *ctx) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
      cookie > UINT32_MAX)
    return 0;
  iso_dir_stream_t it;
  int rc = iso_dir_stream_init(&it, mnt, node);
  if (rc < 0)
    return rc;
  if (cookie > it.size) {
    iso_dir_stream_free(&it);
    return 0;
  }
  it.pos = (uint32_t)cookie;

  struct dirent d;
  for (;;) {
    memset(&d, 0, sizeof(d));
    iso_entry_t e;
    uint32_t next_pos = 0;
    rc = iso_dir_next_logical(&it, &e, &next_pos, false);
    if (rc < 0)
      break;
    if (rc == 0) {
      rc = 0;
      break;
    }
    size_t nlen = strlen(e.name);
    if (nlen > sizeof(d.name) - 1)
      nlen = sizeof(d.name) - 1;
    memcpy(d.name, e.name, nlen);
    d.name[nlen] = '\0';
    d.ino = e.ino;
    d.d_type = e.is_symlink ? DT_LNK : (e.is_dir ? DT_DIR : DT_REG);
    d.d_off = next_pos;
    iso_entry_cleanup(&e);
    if (emit(ctx, &d))
      break;
  }
  iso_dir_stream_free(&it);
  return rc < 0 ? rc : 0;
}

int iso9660_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || !buf)
    return -1;
  memset(buf, 0, sizeof(*buf));
  buf->f_type = 0x9660; /* ISOFS_SUPER_MAGIC */
  buf->f_bsize = ISO9660_BLOCK_SIZE;
  buf->f_frsize = ISO9660_BLOCK_SIZE;
  buf->f_blocks = mnt->volume_blocks;
  buf->f_bfree = 0;
  buf->f_bavail = 0;
  buf->f_files = 0;
  buf->f_ffree = 0;
  buf->f_namelen = 255;
  buf->f_flags = 1; /* read-only */
  return 0;
}

int iso9660_live_nodes(vfs_node_t *root) {
  iso_mount_t *mnt = root ? (iso_mount_t *)root->device : NULL;
  if (!mnt)
    return 0;
  return (int)__atomic_load_n(&mnt->refs, __ATOMIC_ACQUIRE) - 1;
}

void iso9660_unmount(vfs_node_t *root) {
  iso_mount_t *mnt = root ? (iso_mount_t *)root->device : NULL;
  if (mnt)
    iso_mount_put(mnt);
}
