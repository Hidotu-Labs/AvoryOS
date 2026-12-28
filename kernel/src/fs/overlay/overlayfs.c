/* overlayfs.c - union mounts: a writable upper layer presentedhd over one
 * or more read-only lower layers.
 *
 * The merged view of a directory is the upper directory's entries (minus
 * whiteouts) plus, for every name not shadowed there, the entries of the
 * lower directories (topmost layer first). Writing to a lower-only file,
 * or changing its metadata, first copies it up into the upper layer
 * (copy-up); the lower layer is never modified. Deleting a lower entry
 * leaves a whiteout in the upper directory, and an "opaque" upper
 * directory hides everything below it. This is the model that lets a
 * read-only ISO/unpacked root serve as `/` with all changes landing in a
 * tmpfs or ext4 upper layer (live-media style boots, installer sandboxes,
 * container roots).
 *
 * On-disk representation in the upper layer follows the AUFS conventions
 * rather than Linux's char-device-0:0 whiteouts, because ext2/ext4 cannot
 * mknod character devices here: a whiteout is an empty regular file named
 * ".wh.<name>", and an opaque directory carries an empty ".wh..wh..opq"
 * file. Names starting with ".wh." are reserved and never visible through
 * the overlay (whiteout names are limited to 123 bytes by the prefix).
 *
 * Every overlay inode is materialised per lookup (like ext2/ext4 nodes):
 * it holds references to the corresponding upper node (if any) and to the
 * node in each lower layer that has one, plus the merged-relative path
 * used to copy up parent directories on demand. File/directory payloads
 * are always fetched from the effective backing node at call time, so an
 * open descriptor keeps working after the name is unlinked here.
 *
 * Mounts are made with mount(2):
 *   mount("overlay", target, "overlay", 0,
 *         "lowerdir=/a:/b,upperdir=/u,workdir=/w")
 * See overlay_mount_at() for the option grammar. The new mount API
 * (fsopen/fsmount) is not wired up for overlayfs yet.
 */

#include "overlayfs_internal.h"
#define OVL_EACCES 13
#define OVL_ENODEV 19
#define OVL_EROFS 30
#define OVL_ENOSPC 28

/* ------------------------------------------------------------------ */
/* node construction                                                   */
/* ------------------------------------------------------------------ */

static void ovl_destroy_node(vfs_node_t *node);
static struct dirent *ovl_op_readdir(vfs_node_t *node, uint64_t cookie);

static const struct vfs_io64 overlay_io64;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

char *ovl_strdup(const char *s) {
  size_t len = strlen(s) + 1;
  char *copy = kmalloc(len);
  if (copy)
    memcpy(copy, s, len);
  return copy;
}

char *ovl_join_path(const char *parent, const char *name) {
  size_t plen = strlen(parent), nlen = strlen(name);
  bool need_slash = plen > 0;
  char *out = kmalloc(plen + nlen + (need_slash ? 2 : 1));
  if (!out)
    return NULL;
  memcpy(out, parent, plen);
  size_t at = plen;
  if (need_slash)
    out[at++] = '/';
  memcpy(out + at, name, nlen + 1);
  return out;
}

static void ovl_sb_ref(overlay_sb_t *sb) {
  __atomic_add_fetch(&sb->refs, 1, __ATOMIC_RELAXED);
}

void ovl_sb_put(overlay_sb_t *sb) {
  if (!sb)
    return;
  if (__atomic_sub_fetch(&sb->refs, 1, __ATOMIC_ACQ_REL) != 0)
    return;
  sb->magic = 0;
  if (sb->upper_root)
    vfs_close(sb->upper_root);
  for (int i = 0; i < sb->n_lower; i++)
    if (sb->lowers[i])
      vfs_close(sb->lowers[i]);
  kfree(sb);
}

/* Direct backend lookup on an already-normalised (backing) directory.
 * Bypasses the dentry cache and mount following on purpose: the upper and
 * lower trees are addressed by identity, so a mount stacked inside the
 * upper/lower tree is not crossed (matching namespace bind semantics for
 * the layers themselves). The result is normalised to its backing node
 * and carries one reference owned by the caller. */
vfs_node_t *ovl_backend_finddir(vfs_node_t *dir, const char *name) {
  if (!dir || !dir->finddir)
    return NULL;
  char copy[VFS_NAME_MAX + 1];
  strncpy(copy, name, sizeof(copy) - 1);
  copy[sizeof(copy) - 1] = '\0';
  vfs_node_t *found = dir->finddir(dir, copy);
  if (!found)
    return NULL;
  vfs_node_t *backing = vfs_backing_node(found);
  if (backing != found) {
    vfs_open(backing);
    vfs_close(found);
    return backing;
  }
  return found;
}

/* Does this (backing) directory carry the opaque marker? */
static bool ovl_dir_is_opaque(vfs_node_t *dir) {
  if (!dir || ovl_type_of(dir) != FS_DIRECTORY)
    return false;
  vfs_node_t *marker = ovl_backend_finddir(dir, OVL_OPAQUE_NAME);
  if (marker) {
    vfs_close(marker);
    return true;
  }
  return false;
}

static bool ovl_list_push(ovl_entry_list_t *list, const char *name,
                          uint32_t ino, uint8_t dtype) {
  if (list->count == list->cap) {
    uint32_t ncap = list->cap ? list->cap * 2 : 16;
    overlay_entry_t *next =
        krealloc(list->items, ncap * sizeof(overlay_entry_t));
    if (!next)
      return false;
    list->items = next;
    list->cap = ncap;
  }
  overlay_entry_t *e = &list->items[list->count++];
  memset(e, 0, sizeof(*e));
  strncpy(e->name, name, sizeof(e->name) - 1);
  e->ino = ino;
  e->dtype = dtype;
  return true;
}

static bool ovl_list_contains(const ovl_entry_list_t *list, const char *name) {
  for (uint32_t i = 0; i < list->count; i++)
    if (!strcmp(list->items[i].name, name))
      return true;
  return false;
}

/* Enumerate one backing directory by its own readdir cookies. Entries
 * "." and ".." are dropped. Returns 0 or a negative errno. */
int ovl_collect_dir(vfs_node_t *dir, ovl_entry_list_t *out) {
  memset(out, 0, sizeof(*out));
  if (!dir || ovl_type_of(dir) != FS_DIRECTORY || !dir->readdir)
    return 0;
  uint64_t cookie = 0;
  for (uint32_t guard = 0; guard < 4194304; guard++) {
    struct dirent *d = vfs_readdir(dir, cookie);
    if (!d)
      return 0;
    uint64_t next = d->d_off;
    if (strcmp(d->name, ".") && strcmp(d->name, "..")) {
      if (!ovl_list_push(out, d->name, d->ino, d->d_type))
        return -OVL_ENOMEM;
    }
    if (next == cookie)
      return 0; /* backend not advancing: stop rather than spin */
    cookie = next;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* whiteouts and opaque markers in the upper layer                     */
/* ------------------------------------------------------------------ */

bool ovl_remove_whiteout(vfs_node_t *upper_dir, const char *name) {
  if (strlen(name) > OVL_WH_MAX_NAME)
    return false;
  char wh[VFS_NAME_MAX + 1];
  snprintf(wh, sizeof(wh), "%s%s", OVL_WHITEOUT_PREFIX, name);
  vfs_node_t *node = ovl_backend_finddir(upper_dir, wh);
  if (!node)
    return false;
  int rc = vfs_unlink(upper_dir, wh);
  vfs_close(node);
  return rc == 0;
}

void ovl_sync_meta(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return;
  vfs_node_t *eff = ovl_eff(ino);
  if (!eff)
    return;
  node->mask = eff->mask;
  node->uid = eff->uid;
  node->gid = eff->gid;
  node->atime = eff->atime;
  node->mtime = eff->mtime;
  node->ctime = eff->ctime;
  if ((node->flags & FS_TYPE_MASK) == FS_FILE)
    node->length = (uint32_t)vfs_size(eff);
}

/* Build one overlay node. Takes ownership of the upper/lower references
 * passed in (one reference each, NULL allowed). `path` is duplicated.
 * Returns a node with refcount 1, or NULL (references are still consumed
 * on failure paths by the caller's cleanup contract: on NULL the refs
 * were closed here). */
vfs_node_t *ovl_make_node(overlay_sb_t *sb, const char *name,
                                 const char *path, vfs_node_t *upper,
                                 vfs_node_t **lowers, uint64_t mount_id,
                                 bool is_root) {
  overlay_inode_t *ino = kcalloc(1, sizeof(*ino));
  if (!ino) {
    if (upper)
      vfs_close(upper);
    for (int i = 0; sb->magic == OVL_SB_MAGIC && i < sb->n_lower; i++)
      if (lowers && lowers[i])
        vfs_close(lowers[i]);
    return NULL;
  }
  ino->magic = OVL_MAGIC;
  ino->sb = sb;
  ovl_sb_ref(sb);
  ino->upper = upper;
  for (int i = 0; i < sb->n_lower; i++)
    ino->lowers[i] = lowers ? lowers[i] : NULL;
  spinlock_init(&ino->snap_lock);
  ino->path = ovl_strdup(path);
  if (!ino->path) {
    if (upper)
      vfs_close(upper);
    for (int i = 0; i < sb->n_lower; i++)
      if (ino->lowers[i])
        vfs_close(ino->lowers[i]);
    ovl_sb_put(sb);
    kfree(ino);
    return NULL;
  }

  vfs_node_t *eff = ovl_eff(ino);
  uint32_t type = eff ? ovl_type_of(eff) : FS_DIRECTORY;

  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node) {
    kfree(ino->path);
    if (upper)
      vfs_close(upper);
    for (int i = 0; i < sb->n_lower; i++)
      if (ino->lowers[i])
        vfs_close(ino->lowers[i]);
    ovl_sb_put(sb);
    kfree(ino);
    return NULL;
  }
  vfs_node_init(node);
  strncpy(node->name, name, sizeof(node->name) - 1);
  node->name[sizeof(node->name) - 1] = '\0';
  node->device = ino;
  node->destroy = ovl_destroy_node;
  node->mount_id = mount_id;
  node->filesystem_mount_flags = sb->mount_flags;
  node->flags = type | FS_AUTODESTROY;
  if (sb->mount_flags & 1)
    node->flags |= FS_READONLY;
  if (is_root)
    node->flags |= FS_PERSISTENT;

  if (upper)
    node->inode = upper->inode;
  else {
    vfs_node_t *low = ovl_top_lower(ino);
    node->inode = low ? (low->inode ^ 0x80000000u) : 0;
    if (!node->inode)
      node->inode = 1;
  }
  if (type == FS_DIRECTORY && upper)
    ino->upper_opaque = ovl_dir_is_opaque(upper);

  static const struct vfs_node_ops overlay_node_ops = {
      .truncate = ovl_op_truncate,
      .fallocate = ovl_op_fallocate,
      .statfs = ovl_op_statfs,
      .get_nlink = ovl_op_nlink,
      .chmod = ovl_op_chmod,
      .chown = ovl_op_chown,
      .readlink = ovl_op_readlink,
      .create = ovl_op_create,
      .mkdir = ovl_op_mkdir,
      .unlink = ovl_op_unlink,
      .rmdir = ovl_op_rmdir,
      .rename = ovl_op_rename,
      .symlink = ovl_op_symlink,
      .mknod = ovl_op_mknod,
      .link = ovl_op_link,
  };
  node->io64 = &overlay_io64;
  node->read = ovl_op_read;
  node->write = ovl_op_write;
  node->poll = ovl_op_poll;
  node->ioctl = ovl_op_ioctl;
  node->readdir = ovl_op_readdir;
  node->finddir = ovl_op_finddir;
  node->ops = &overlay_node_ops;
  if (type == FS_FILE) {
    node->mmap = ovl_op_mmap;
    node->mmap_shared_only = true;
    node->mmap_shared_pmm_refs = true;
  }
  ovl_sync_meta(node);
  return node;
}

static void ovl_destroy_node(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return;
  node->device = NULL;
  ino->magic = 0;
  kfree(ino->path);
  kfree(ino->snap);
  if (ino->upper)
    vfs_close(ino->upper);
  for (int i = 0; i < ino->sb->n_lower; i++)
    if (ino->lowers[i])
      vfs_close(ino->lowers[i]);
  overlay_sb_t *sb = ino->sb;
  kfree(ino);
  ovl_sb_put(sb);
}

/* A cached overlay directory can outlive the moment its upper counterpart
 * springs into existence (copy-up of a child creates the upper directory
 * by path, without touching this inode). Probe the upper tree by path -
 * read-only, creates nothing - and adopt what is found, so whiteouts and
 * copied-up entries created since this node was materialised become
 * visible through it. */
static void ovl_probe_upper(overlay_inode_t *ino) {
  if (ino->upper || !ino->path || !ino->path[0])
    return;
  overlay_sb_t *sb = ino->sb;
  char *copy = ovl_strdup(ino->path);
  if (!copy)
    return;
  vfs_node_t *cur = sb->upper_root;
  vfs_open(cur);
  char *p = copy;
  bool ok = true;
  while (*p && ok) {
    while (*p == '/')
      p++;
    if (!*p)
      break;
    char *slash = strchr(p, '/');
    if (slash)
      *slash = '\0';
    vfs_node_t *next = ovl_backend_finddir(cur, p);
    vfs_close(cur);
    cur = next;
    if (!cur || ovl_type_of(cur) != FS_DIRECTORY)
      ok = false;
    p = slash ? slash + 1 : p + strlen(p);
  }
  kfree(copy);
  if (!ok) {
    if (cur)
      vfs_close(cur);
    return;
  }
  ino->upper = cur; /* adopt the probe reference */
  ovl_bump_gen(ino);
}

/* The upper counterpart of an overlay directory, creating it (with its
 * parent chain) if needed. The returned reference is the caller's; the
 * directory inode keeps its own. */
int ovl_dir_upper(vfs_node_t *dir_node, vfs_node_t **out) {
  overlay_inode_t *ino = dir_node ? (overlay_inode_t *)dir_node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ino->upper) {
    vfs_open(ino->upper);
    *out = ino->upper;
    return 0;
  }
  int rc = ovl_ensure_upper_dir(ino->sb, ino->path, out);
  if (rc)
    return rc;
  spinlock_acquire(&ino->snap_lock);
  if (!ino->upper)
    ino->upper = *out;
  vfs_open(ino->upper);
  spinlock_release(&ino->snap_lock);
  if (ino->upper != *out) {
    vfs_close(*out);
    *out = ino->upper;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* merged snapshot / readdir                                           */
/* ------------------------------------------------------------------ */

int ovl_build_snapshot(overlay_inode_t *ino) {
  ovl_probe_upper(ino);
  overlay_sb_t *sb = ino->sb;
  ovl_entry_list_t merged = {0};
  ovl_entry_list_t hidden = {0}; /* whiteout-shadowed names */
  bool opaque = ino->upper_opaque;
  int rc = 0;

  if (ino->upper) {
    ovl_entry_list_t up;
    rc = ovl_collect_dir(ino->upper, &up);
    if (rc)
      return rc;
    for (uint32_t i = 0; i < up.count && !rc; i++) {
      const char *name = up.items[i].name;
      if (!strcmp(name, OVL_OPAQUE_NAME)) {
        opaque = true;
        continue;
      }
      if (ovl_is_reserved(name)) {
        if (!ovl_list_push(&hidden, name + 4, 0, 0))
          rc = -OVL_ENOMEM;
        continue;
      }
      if (!ovl_list_push(&merged, name, up.items[i].ino, up.items[i].dtype))
        rc = -OVL_ENOMEM;
    }
    kfree(up.items);
    if (rc)
      goto out;
  }

  if (!opaque) {
    for (int layer = 0; layer < sb->n_lower && !rc; layer++) {
      vfs_node_t *ldir = ino->lowers[layer];
      if (!ldir)
        continue;
      ovl_entry_list_t low;
      rc = ovl_collect_dir(ldir, &low);
      if (rc)
        break;
      for (uint32_t i = 0; i < low.count && !rc; i++) {
        const char *name = low.items[i].name;
        if (ovl_is_reserved(name))
          continue;
        if (ovl_list_contains(&hidden, name))
          continue;
        if (ovl_list_contains(&merged, name))
          continue;
        uint32_t ino_no = low.items[i].ino ^ 0x80000000u;
        if (!ovl_list_push(&merged, name, ino_no, low.items[i].dtype))
          rc = -OVL_ENOMEM;
      }
      kfree(low.items);
    }
  }

out:
  kfree(hidden.items);
  if (rc) {
    kfree(merged.items);
    return rc;
  }
  ino->upper_opaque = opaque;
  spinlock_acquire(&ino->snap_lock);
  overlay_entry_t *old = ino->snap;
  ino->snap = merged.items;
  ino->snap_count = merged.count;
  ino->snap_gen = __atomic_load_n(&ino->gen, __ATOMIC_ACQUIRE);
  spinlock_release(&ino->snap_lock);
  kfree(old);
  return 0;
}

static struct dirent *ovl_op_readdir(vfs_node_t *node, uint64_t cookie) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return NULL;
  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));
  if (cookie == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    d->d_off = 1;
    return d;
  }
  if (cookie == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    d->d_off = 2;
    return d;
  }
  spinlock_acquire(&ino->snap_lock);
  bool stale = !ino->snap ||
               ino->snap_gen != __atomic_load_n(&ino->gen, __ATOMIC_ACQUIRE);
  spinlock_release(&ino->snap_lock);
  if (stale && ovl_build_snapshot(ino) != 0)
    return NULL;

  uint64_t index = cookie - 2;
  overlay_entry_t entry = {0};
  bool have = false;
  spinlock_acquire(&ino->snap_lock);
  if (index < ino->snap_count) {
    entry = ino->snap[index];
    have = true;
  }
  spinlock_release(&ino->snap_lock);
  if (!have)
    return NULL;
  strncpy(d->name, entry.name, sizeof(d->name) - 1);
  d->ino = entry.ino;
  d->d_type = entry.dtype;
  d->d_off = cookie + 1;
  return d;
}

/* Resolve `name` inside one overlay directory. References returned in
 * `out` are owned by the caller (close them on every path). Returns
 * false when the merged name does not exist (including whiteouted). */
bool ovl_lookup_child(overlay_inode_t *dir_ino, const char *name,
                             ovl_lookup_t *out) {
  memset(out, 0, sizeof(*out));
  ovl_probe_upper(dir_ino);
  overlay_sb_t *sb = dir_ino->sb;

  if (dir_ino->upper) {
    if (strlen(name) <= OVL_WH_MAX_NAME) {
      char wh[VFS_NAME_MAX + 1];
      snprintf(wh, sizeof(wh), "%s%s", OVL_WHITEOUT_PREFIX, name);
      vfs_node_t *marker = ovl_backend_finddir(dir_ino->upper, wh);
      if (marker) {
        vfs_close(marker);
        return false; /* whiteout hides every layer */
      }
    }
    out->upper = ovl_backend_finddir(dir_ino->upper, name);
  }

  if (!dir_ino->upper_opaque) {
    for (int i = 0; i < sb->n_lower; i++) {
      if (!dir_ino->lowers[i])
        continue;
      out->lowers[i] = ovl_backend_finddir(dir_ino->lowers[i], name);
      if (out->lowers[i])
        out->has_lower = true;
    }
  }
  return out->upper || out->has_lower;
}

vfs_node_t *ovl_op_finddir(vfs_node_t *node, char *name) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !name)
    return NULL;
  if (!strcmp(name, ".")) {
    vfs_open(node);
    return node;
  }
  if (!strcmp(name, "..")) {
    vfs_node_t *parent = vfs_node_parent_ref(node);
    if (parent)
      return parent;
    vfs_open(node);
    return node;
  }
  if (ovl_is_reserved(name))
    return NULL;

  ovl_lookup_t lk;
  if (!ovl_lookup_child(ino, name, &lk))
    return NULL;

  char *child_path = ovl_join_path(ino->path, name);
  if (!child_path) {
    ovl_lookup_close(&lk, ino->sb->n_lower);
    return NULL;
  }
  vfs_node_t *child = ovl_make_node(ino->sb, name, child_path, lk.upper,
                                    lk.lowers, node->mount_id, false);
  kfree(child_path);
  /* lk references were consumed by ovl_make_node on success; on failure
   * it closed them itself. */
  return child;
}

static const struct vfs_io64 overlay_io64 = {
    .size = ovl_io64_size,
    .read = ovl_io64_read,
    .write = ovl_io64_write,
    .append = ovl_io64_append,
    .truncate = ovl_io64_truncate,
};
