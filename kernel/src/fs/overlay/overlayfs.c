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
#include <ascension/fs/overlayfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/mm/heap.h>
#include "console/klog.h"
#include "lib/string.h"
#include "lock/spinlock.h"

#define OVL_EPERM 1
#define OVL_ENOENT 2
#define OVL_EIO 5
#define OVL_ENOMEM 12
#define OVL_EACCES 13
#define OVL_EEXIST 17
#define OVL_EXDEV 18
#define OVL_ENODEV 19
#define OVL_ENOTDIR 20
#define OVL_EISDIR 21
#define OVL_EINVAL 22
#define OVL_ENAMETOOLONG 36
#define OVL_ENOTEMPTY 39
#define OVL_EROFS 30
#define OVL_ENOSPC 28
#define OVL_EOPNOTSUPP 95

#define OVL_MAGIC 0x4f564c31u /* "OVL1" */
#define OVL_SB_MAGIC 0x4f564c32u /* "OVL2" */
#define OVL_WHITEOUT_PREFIX ".wh."
#define OVL_OPAQUE_NAME ".wh..wh..opq"
#define OVL_WH_MAX_NAME (VFS_NAME_MAX - 4) /* minus strlen(".wh.") */
#define OVL_COPY_CHUNK 8192

typedef struct overlay_sb {
  uint32_t magic;
  uint32_t refs; /* pinned by every live overlay inode */
  vfs_node_t *upper_root;
  vfs_node_t *lowers[OVERLAY_MAX_LOWER];
  int n_lower;
  uint64_t mount_flags; /* MS_RDONLY(1) NOSUID(2) NODEV(4) NOEXEC(8) */
} overlay_sb_t;

typedef struct overlay_entry {
  char name[VFS_NAME_MAX + 1];
  uint32_t ino;
  uint8_t dtype;
} overlay_entry_t;

typedef struct overlay_inode {
  uint32_t magic;
  overlay_sb_t *sb;
  vfs_node_t *upper; /* owned reference, NULL while lower-only */
  vfs_node_t *lowers[OVERLAY_MAX_LOWER]; /* owned references or NULL */
  bool upper_opaque; /* upper dir hides every lower layer */
  char *path; /* merged-relative path, "" for the root */
  /* Merged directory snapshot, rebuilt lazily by readdir. */
  spinlock_t snap_lock;
  overlay_entry_t *snap;
  uint32_t snap_count;
  uint32_t snap_gen;
  uint32_t gen; /* bumped by mutations made through this directory */
} overlay_inode_t;

static const struct vfs_io64 overlay_io64;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static char *ovl_strdup(const char *s) {
  size_t len = strlen(s) + 1;
  char *copy = kmalloc(len);
  if (copy)
    memcpy(copy, s, len);
  return copy;
}

static char *ovl_join_path(const char *parent, const char *name) {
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

static bool ovl_is_reserved(const char *name) {
  return strncmp(name, OVL_WHITEOUT_PREFIX, 4) == 0;
}

static uint32_t ovl_type_of(vfs_node_t *node) {
  return node ? (node->flags & FS_TYPE_MASK) : 0;
}

/* First lower-layer node an inode has, topmost layer first. */
static vfs_node_t *ovl_top_lower(overlay_inode_t *ino) {
  for (int i = 0; i < ino->sb->n_lower; i++)
    if (ino->lowers[i])
      return ino->lowers[i];
  return NULL;
}

/* The node reads/writes go to right now: upper when present. */
static vfs_node_t *ovl_eff(overlay_inode_t *ino) {
  return ino->upper ? ino->upper : ovl_top_lower(ino);
}

static bool ovl_same_node(vfs_node_t *a, vfs_node_t *b) {
  if (!a || !b)
    return false;
  a = vfs_backing_node(a);
  b = vfs_backing_node(b);
  return a == b || (a->inode == b->inode && a->inode != 0 &&
                    a->device == b->device &&
                    (a->mount_id == b->mount_id || !a->mount_id ||
                     !b->mount_id));
}

static void ovl_sb_ref(overlay_sb_t *sb) {
  __atomic_add_fetch(&sb->refs, 1, __ATOMIC_RELAXED);
}

static void ovl_sb_put(overlay_sb_t *sb) {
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
static vfs_node_t *ovl_backend_finddir(vfs_node_t *dir, const char *name) {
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

/* ------------------------------------------------------------------ */
/* entry collection (generic directory enumeration)                    */
/* ------------------------------------------------------------------ */

typedef struct {
  overlay_entry_t *items;
  uint32_t count;
  uint32_t cap;
} ovl_entry_list_t;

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
static int ovl_collect_dir(vfs_node_t *dir, ovl_entry_list_t *out) {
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

static bool ovl_remove_whiteout(vfs_node_t *upper_dir, const char *name) {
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

static int ovl_create_whiteout(vfs_node_t *upper_dir, const char *name) {
  if (strlen(name) > OVL_WH_MAX_NAME)
    return -OVL_ENAMETOOLONG;
  char wh[VFS_NAME_MAX + 1];
  snprintf(wh, sizeof(wh), "%s%s", OVL_WHITEOUT_PREFIX, name);
  vfs_node_t *existing = ovl_backend_finddir(upper_dir, wh);
  if (existing) {
    vfs_close(existing);
    return 0;
  }
  int rc = vfs_create(upper_dir, wh, 0);
  return rc == 0 ? 0 : (rc < -1 ? rc : -OVL_EIO);
}

static void ovl_create_opaque_marker(vfs_node_t *upper_dir) {
  vfs_node_t *existing = ovl_backend_finddir(upper_dir, OVL_OPAQUE_NAME);
  if (existing) {
    vfs_close(existing);
    return;
  }
  vfs_create(upper_dir, (char *)OVL_OPAQUE_NAME, 0);
}

/* ------------------------------------------------------------------ */
/* node construction                                                   */
/* ------------------------------------------------------------------ */

static void ovl_destroy_node(vfs_node_t *node);
static uint32_t ovl_op_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer);
static uint32_t ovl_op_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer);
static int ovl_op_truncate(vfs_node_t *node, uint32_t size);
static int ovl_op_fallocate(vfs_node_t *node, int mode, uint32_t offset,
                            uint32_t len);
static uint64_t ovl_op_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                            uint64_t prot, uint64_t flags, uint64_t offset);
static int ovl_op_poll(vfs_node_t *node, int events);
static int ovl_op_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg);
static int ovl_op_statfs(vfs_node_t *node, struct statfs_buf *buf);
static int ovl_op_readlink(vfs_node_t *node, char *buf, uint32_t size);
static int ovl_op_chmod(vfs_node_t *node, uint16_t permission);
static int ovl_op_chown(vfs_node_t *node, uint32_t uid, uint32_t gid);
static uint32_t ovl_op_nlink(vfs_node_t *node);
static struct dirent *ovl_op_readdir(vfs_node_t *node, uint64_t cookie);
static vfs_node_t *ovl_op_finddir(vfs_node_t *node, char *name);
static int ovl_op_create(vfs_node_t *node, char *name, uint16_t permission);
static int ovl_op_mkdir(vfs_node_t *node, char *name, uint16_t permission);
static int ovl_op_unlink(vfs_node_t *node, char *name);
static int ovl_op_rmdir(vfs_node_t *node, char *name);
static int ovl_op_rename(vfs_node_t *node, char *old_name, char *new_name);
static int ovl_op_symlink(vfs_node_t *node, char *name, char *target);
static int ovl_op_mknod(vfs_node_t *node, char *name, uint16_t permission,
                        uint32_t flags, void *device);
static int ovl_op_link(vfs_node_t *dir, char *name, vfs_node_t *target);
static int ovl_copy_up_node(vfs_node_t *node);
static int ovl_ensure_upper_dir(overlay_sb_t *sb, const char *relpath,
                                vfs_node_t **out);

static void ovl_sync_meta(vfs_node_t *node) {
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
static vfs_node_t *ovl_make_node(overlay_sb_t *sb, const char *name,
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

  node->io64 = &overlay_io64;
  node->read = ovl_op_read;
  node->write = ovl_op_write;
  node->truncate = ovl_op_truncate;
  node->fallocate = ovl_op_fallocate;
  node->poll = ovl_op_poll;
  node->ioctl = ovl_op_ioctl;
  node->statfs = ovl_op_statfs;
  node->get_nlink = ovl_op_nlink;
  node->chmod = ovl_op_chmod;
  node->chown = ovl_op_chown;
  node->readlink = ovl_op_readlink;
  node->readdir = ovl_op_readdir;
  node->finddir = ovl_op_finddir;
  node->create = ovl_op_create;
  node->mkdir = ovl_op_mkdir;
  node->unlink = ovl_op_unlink;
  node->rmdir = ovl_op_rmdir;
  node->rename = ovl_op_rename;
  node->symlink = ovl_op_symlink;
  node->mknod = ovl_op_mknod;
  node->link = ovl_op_link;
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

static void ovl_bump_gen(overlay_inode_t *ino) {
  if (ino)
    __atomic_add_fetch(&ino->gen, 1, __ATOMIC_RELEASE);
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
static int ovl_dir_upper(vfs_node_t *dir_node, vfs_node_t **out) {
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

static int ovl_build_snapshot(overlay_inode_t *ino) {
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

/* ------------------------------------------------------------------ */
/* lookup                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
  vfs_node_t *upper; /* owned or NULL */
  vfs_node_t *lowers[OVERLAY_MAX_LOWER]; /* owned or NULL */
  bool has_lower;
} ovl_lookup_t;

/* Resolve `name` inside one overlay directory. References returned in
 * `out` are owned by the caller (close them on every path). Returns
 * false when the merged name does not exist (including whiteouted). */
static bool ovl_lookup_child(overlay_inode_t *dir_ino, const char *name,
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

static void ovl_lookup_close(ovl_lookup_t *lk, int n_lower) {
  if (lk->upper)
    vfs_close(lk->upper);
  for (int i = 0; i < n_lower; i++)
    if (lk->lowers[i])
      vfs_close(lk->lowers[i]);
  memset(lk, 0, sizeof(*lk));
}

static vfs_node_t *ovl_op_finddir(vfs_node_t *node, char *name) {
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
static int ovl_ensure_upper_dir(overlay_sb_t *sb, const char *relpath,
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

/* Copy one (lower or upper) tree node into an upper directory as `name`,
 * recursively for directories. Existing destination entries win (this is
 * a merge copy used by copy-up and rename fallbacks); whiteouted names
 * in the destination are skipped when the destination pre-exists. */
static int ovl_copy_tree(vfs_node_t *src, vfs_node_t *dst_parent,
                         const char *name);

static int ovl_copy_leaf(vfs_node_t *src, vfs_node_t *dst_parent,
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

static int ovl_copy_tree(vfs_node_t *src, vfs_node_t *dst_parent,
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
static int ovl_copy_up_tree(vfs_node_t *node) {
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
static int ovl_delete_tree(vfs_node_t *parent, const char *name) {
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

static uint32_t ovl_op_read(vfs_node_t *node, uint32_t offset, uint32_t size,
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

static uint32_t ovl_op_write(vfs_node_t *node, uint32_t offset, uint32_t size,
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

static uint64_t ovl_io64_size(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 0;
  vfs_node_t *eff = ovl_eff(ino);
  return eff ? vfs_size(eff) : 0;
}

static uint32_t ovl_io64_read(vfs_node_t *node, uint64_t offset, uint32_t size,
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

static uint32_t ovl_io64_write(vfs_node_t *node, uint64_t offset,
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

static uint32_t ovl_io64_append(vfs_node_t *node, uint32_t size,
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

static int ovl_io64_truncate(vfs_node_t *node, uint64_t size) {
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

static const struct vfs_io64 overlay_io64 = {
    .size = ovl_io64_size,
    .read = ovl_io64_read,
    .write = ovl_io64_write,
    .append = ovl_io64_append,
    .truncate = ovl_io64_truncate,
};

static int ovl_op_truncate(vfs_node_t *node, uint32_t size) {
  return ovl_io64_truncate(node, size);
}

static int ovl_op_fallocate(vfs_node_t *node, int mode, uint32_t offset,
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

static uint64_t ovl_op_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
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

static int ovl_op_poll(vfs_node_t *node, int events) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 0;
  vfs_node_t *eff = ovl_eff(ino);
  return eff ? vfs_poll(eff, events) : 0;
}

static int ovl_op_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -25; /* ENOTTY */
  vfs_node_t *eff = ovl_eff(ino);
  return eff && eff->ioctl ? eff->ioctl(eff, request, arg) : -25;
}

static int ovl_op_statfs(vfs_node_t *node, struct statfs_buf *buf) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !buf)
    return -OVL_EINVAL;
  /* Space accounting comes from the writable layer when there is one. */
  vfs_node_t *report = ino->sb->upper_root;
  int rc = report && report->statfs ? vfs_statfs(report, buf) : -OVL_EOPNOTSUPP;
  if (rc) {
    vfs_node_t *low_root =
        ino->sb->n_lower ? ino->sb->lowers[0] : NULL;
    if (low_root && low_root->statfs)
      rc = vfs_statfs(low_root, buf);
  }
  if (rc)
    return rc;
  buf->f_type = OVERLAYFS_MAGIC;
  return 0;
}

static int ovl_op_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  vfs_node_t *eff = ovl_eff(ino);
  return eff ? vfs_readlink(eff, buf, size) : -OVL_EINVAL;
}

static int ovl_op_chmod(vfs_node_t *node, uint16_t permission) {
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

static int ovl_op_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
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

static uint32_t ovl_op_nlink(vfs_node_t *node) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return 1;
  vfs_node_t *eff = ovl_eff(ino);
  if (eff && eff->get_nlink)
    return eff->get_nlink(eff);
  return (node->flags & FS_TYPE_MASK) == FS_DIRECTORY ? 2 : 1;
}

/* ------------------------------------------------------------------ */
/* directory mutation operations                                       */
/* ------------------------------------------------------------------ */

static int ovl_op_create(vfs_node_t *node, char *name, uint16_t permission) {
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

static int ovl_op_mkdir(vfs_node_t *node, char *name, uint16_t permission) {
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

static int ovl_op_symlink(vfs_node_t *node, char *name, char *target) {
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

static int ovl_op_mknod(vfs_node_t *node, char *name, uint16_t permission,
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

static int ovl_op_unlink(vfs_node_t *node, char *name) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_ENOENT;
  ovl_lookup_t lk;
  if (!ovl_lookup_child(ino, name, &lk))
    return -OVL_ENOENT;
  vfs_node_t *eff = lk.upper;
  if (!eff) {
    for (int i = 0; i < ino->sb->n_lower; i++)
      if (lk.lowers[i]) {
        eff = lk.lowers[i];
        break;
      }
  }
  uint32_t type = ovl_type_of(eff);
  bool has_upper = lk.upper != NULL;
  bool has_lower = lk.has_lower;
  ovl_lookup_close(&lk, ino->sb->n_lower);
  if (type == FS_DIRECTORY)
    return -OVL_EISDIR;

  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  if (has_upper) {
    rc = vfs_unlink(uparent, name);
    if (rc) {
      vfs_close(uparent);
      return rc;
    }
  }
  if (has_lower)
    rc = ovl_create_whiteout(uparent, name);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

static int ovl_op_rmdir(vfs_node_t *node, char *name) {
  overlay_inode_t *ino = node ? (overlay_inode_t *)node->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC)
    return -OVL_EINVAL;
  if (ovl_is_reserved(name))
    return -OVL_ENOENT;
  vfs_node_t *child = ovl_op_finddir(node, name);
  if (!child)
    return -OVL_ENOENT;
  overlay_inode_t *cino = (overlay_inode_t *)child->device;
  uint32_t type = child->flags & FS_TYPE_MASK;
  bool has_upper = cino->upper != NULL;
  bool has_lower = ovl_top_lower(cino) != NULL;
  int rc = 0;
  if (type != FS_DIRECTORY) {
    rc = -OVL_ENOTDIR;
  } else {
    if (ovl_build_snapshot(cino) != 0)
      rc = -OVL_ENOMEM;
    else if (cino->snap_count != 0)
      rc = -OVL_ENOTEMPTY;
  }
  vfs_close(child);
  if (rc)
    return rc;

  vfs_node_t *uparent = NULL;
  rc = ovl_dir_upper(node, &uparent);
  if (rc)
    return rc;
  if (has_upper) {
    rc = vfs_rmdir(uparent, name);
    if (rc) {
      vfs_close(uparent);
      return rc;
    }
  }
  if (has_lower)
    rc = ovl_create_whiteout(uparent, name);
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

static int ovl_op_link(vfs_node_t *dir, char *name, vfs_node_t *target) {
  overlay_inode_t *ino = dir ? (overlay_inode_t *)dir->device : NULL;
  vfs_node_t *tback = target ? vfs_backing_node(target) : NULL;
  overlay_inode_t *tino =
      tback && tback->device ? (overlay_inode_t *)tback->device : NULL;
  if (!ino || ino->magic != OVL_MAGIC || !tino ||
      tino->magic != OVL_MAGIC || tino->sb != ino->sb)
    return -OVL_EXDEV;
  if (ovl_is_reserved(name))
    return -OVL_EINVAL;
  uint32_t type = tback->flags & FS_TYPE_MASK;
  if (type == FS_DIRECTORY)
    return -OVL_EPERM;

  vfs_node_t *existing = ovl_op_finddir(dir, name);
  if (existing) {
    vfs_close(existing);
    return -OVL_EEXIST;
  }
  vfs_node_t *uparent = NULL;
  int rc = ovl_dir_upper(dir, &uparent);
  if (rc)
    return rc;
  ovl_remove_whiteout(uparent, name);

  if (tino->upper && uparent->link) {
    rc = uparent->link(uparent, name, tino->upper);
    if (!rc) {
      vfs_close(uparent);
      ovl_bump_gen(ino);
      return 0;
    }
    if (rc == -OVL_EEXIST) {
      vfs_close(uparent);
      return rc;
    }
  }
  /* Fallback (and the lower-only case): materialise a copy in the upper
   * layer. Hard-link identity is not preserved for lower-only targets. */
  vfs_node_t *top = ovl_eff(tino);
  rc = top ? ovl_copy_leaf(top, uparent, name) : -OVL_ENOENT;
  vfs_close(uparent);
  if (!rc)
    ovl_bump_gen(ino);
  return rc;
}

/* ------------------------------------------------------------------ */
/* rename                                                              */
/* ------------------------------------------------------------------ */

static int ovl_rename_common(vfs_node_t *old_parent, const char *old_name,
                             vfs_node_t *new_parent, const char *new_name) {
  vfs_node_t *opar = vfs_backing_node(old_parent);
  vfs_node_t *npar = vfs_backing_node(new_parent);
  overlay_inode_t *oino = opar ? (overlay_inode_t *)opar->device : NULL;
  overlay_inode_t *nino = npar ? (overlay_inode_t *)npar->device : NULL;
  if (!oino || oino->magic != OVL_MAGIC || !nino || nino->magic != OVL_MAGIC)
    return -OVL_EXDEV;
  if (oino->sb != nino->sb)
    return -OVL_EXDEV;
  if (opar == npar && !strcmp(old_name, new_name))
    return 0;
  if (ovl_is_reserved(old_name) || ovl_is_reserved(new_name))
    return -OVL_EINVAL;

  vfs_node_t *src = ovl_op_finddir(opar, (char *)old_name);
  if (!src)
    return -OVL_ENOENT;
  overlay_inode_t *sino = (overlay_inode_t *)src->device;
  uint32_t src_type = src->flags & FS_TYPE_MASK;
  bool src_has_lower = ovl_top_lower(sino) != NULL;
  char *src_path = ovl_strdup(sino->path);

  vfs_node_t *dst = ovl_op_finddir(npar, (char *)new_name);
  uint32_t dst_type = 0;
  bool dst_has_upper = false;
  uint16_t dst_perm = 0755;
  if (dst) {
    overlay_inode_t *dino = (overlay_inode_t *)dst->device;
    dst_type = dst->flags & FS_TYPE_MASK;
    dst_has_upper = dino->upper != NULL;
    dst_perm = (uint16_t)(dst->mask & 07777);
  }

  int rc = 0;
  if (!src_path) {
    rc = -OVL_ENOMEM;
    goto out;
  }
  if (dst) {
    if (src_type == FS_DIRECTORY && dst_type != FS_DIRECTORY)
      rc = -OVL_ENOTDIR;
    else if (src_type != FS_DIRECTORY && dst_type == FS_DIRECTORY)
      rc = -OVL_EISDIR;
    else if (src_type == FS_DIRECTORY && dst_type == FS_DIRECTORY) {
      overlay_inode_t *dino = (overlay_inode_t *)dst->device;
      if (ovl_build_snapshot(dino) != 0)
        rc = -OVL_ENOMEM;
      else if (dino->snap_count != 0)
        rc = -OVL_ENOTEMPTY;
    }
  }
  if (!rc && src_type == FS_DIRECTORY) {
    char *dst_path = ovl_join_path(nino->path, new_name);
    if (!dst_path) {
      rc = -OVL_ENOMEM;
    } else {
      size_t slen = strlen(src_path);
      if (!strcmp(dst_path, src_path) ||
          (strncmp(dst_path, src_path, slen) == 0 && dst_path[slen] == '/'))
        rc = -OVL_EINVAL; /* into own subtree */
      kfree(dst_path);
    }
  }
  if (rc)
    goto out;

  /* Move only upper entries: copy the source up in full first. */
  rc = ovl_copy_up_tree(src);
  if (rc)
    goto out;

  vfs_node_t *old_uparent = NULL, *new_uparent = NULL;
  rc = ovl_dir_upper(opar, &old_uparent);
  if (!rc)
    rc = ovl_dir_upper(npar, &new_uparent);
  if (rc)
    goto out_uparents;

  if (dst && !dst_has_upper && dst_type == FS_DIRECTORY) {
    /* Give the backend rename an (empty, opaque) upper directory to
     * replace; it shadows the empty lower destination. */
    int mrc = vfs_mkdir(new_uparent, (char *)new_name, dst_perm);
    if (!mrc) {
      vfs_node_t *created = ovl_backend_finddir(new_uparent, new_name);
      if (created) {
        ovl_create_opaque_marker(created);
        vfs_close(created);
      }
    }
  }

  if (ovl_same_node(old_uparent, new_uparent))
    rc = vfs_rename(old_uparent, (char *)old_name, (char *)new_name);
  else
    rc = vfs_rename_cross(old_uparent, (char *)old_name, new_uparent,
                          (char *)new_name);
  if (rc == -OVL_EXDEV) {
    /* Fallback for backends without cross-directory rename: copy the
     * (already copied-up) source tree across, then delete the source. */
    vfs_node_t *src_upper = ovl_backend_finddir(old_uparent, old_name);
    if (!src_upper) {
      rc = -OVL_ENOENT;
    } else {
      rc = ovl_copy_tree(src_upper, new_uparent, new_name);
      vfs_close(src_upper);
      if (!rc)
        rc = ovl_delete_tree(old_uparent, old_name);
    }
  }
  if (!rc && src_has_lower)
    ovl_create_whiteout(old_uparent, old_name);

out_uparents:
  if (old_uparent)
    vfs_close(old_uparent);
  if (new_uparent)
    vfs_close(new_uparent);
out:
  if (dst)
    vfs_close(dst);
  vfs_close(src);
  kfree(src_path);
  if (!rc) {
    ovl_bump_gen(oino);
    ovl_bump_gen(nino);
  }
  return rc;
}

static int ovl_op_rename(vfs_node_t *node, char *old_name, char *new_name) {
  return ovl_rename_common(node, old_name, node, new_name);
}

int overlay_rename_cross(vfs_node_t *old_parent, char *old_name,
                         vfs_node_t *new_parent, char *new_name) {
  return ovl_rename_common(old_parent, old_name, new_parent, new_name);
}

/* ------------------------------------------------------------------ */
/* identity predicates                                                 */
/* ------------------------------------------------------------------ */

bool overlay_is_inode(vfs_node_t *node) {
  vfs_node_t *b = node ? vfs_backing_node(node) : NULL;
  if (!b || b->finddir != ovl_op_finddir || !b->device)
    return false;
  overlay_inode_t *ino = (overlay_inode_t *)b->device;
  return ino->magic == OVL_MAGIC && ino->sb && ino->sb->magic == OVL_SB_MAGIC;
}

bool overlay_is_mount_root(vfs_node_t *node) {
  vfs_node_t *b = node ? vfs_backing_node(node) : NULL;
  if (!overlay_is_inode(b))
    return false;
  overlay_inode_t *ino = (overlay_inode_t *)b->device;
  return ino->path && ino->path[0] == '\0';
}

/* ------------------------------------------------------------------ */
/* mounting                                                            */
/* ------------------------------------------------------------------ */

/* Resolve an option path to a backing directory node (reference owned by
 * the caller). */
static vfs_node_t *ovl_resolve_dir(vfs_node_t *base, const char *path) {
  if (!path || !path[0])
    return NULL;
  vfs_node_t *resolved = vfs_resolve_path_at(base ? base : fs_root, path);
  if (!resolved)
    return NULL;
  vfs_node_t *backing = vfs_backing_node(resolved);
  if (backing != resolved) {
    vfs_open(backing);
    vfs_close(resolved);
    resolved = backing;
  }
  if ((resolved->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
    vfs_close(resolved);
    return NULL;
  }
  return resolved;
}

static void ovl_close_many(vfs_node_t *upper, vfs_node_t **lowers, int n,
                           vfs_node_t *work) {
  if (upper)
    vfs_close(upper);
  for (int i = 0; i < n; i++)
    if (lowers[i])
      vfs_close(lowers[i]);
  if (work)
    vfs_close(work);
}

int overlay_mount_at(vfs_node_t *point, const char *target,
                     const char *source, const char *data, uint64_t flags,
                     vfs_node_t *base) {
  if (!point || (point->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -OVL_ENOTDIR;
  if (!data || !data[0])
    return -OVL_EINVAL;

  char *opts = ovl_strdup(data);
  if (!opts)
    return -OVL_ENOMEM;

  char lower_paths[OVERLAY_MAX_LOWER][512] = {0};
  int n_lower_paths = 0;
  char upper_path[512] = "";
  char work_path[512] = "";
  bool have_upper = false, have_work = false;

  char *cursor = opts;
  while (cursor && *cursor) {
    char *comma = strchr(cursor, '=');
    char *token_end = strchr(cursor, ',');
    /* key runs to '=' (or ',' for value-less flags, which we ignore) */
    char *value = NULL;
    char *next = token_end ? token_end + 1 : NULL;
    if (comma && (!token_end || comma < token_end)) {
      value = comma + 1;
      *comma = '\0';
      if (token_end)
        *token_end = '\0';
    } else if (token_end) {
      *token_end = '\0';
    }
    const char *key = cursor;
    if (value) {
      if (strlen(value) >= 512) {
        kfree(opts);
        return -OVL_ENAMETOOLONG;
      }
      if (!strcmp(key, "lowerdir")) {
        char *layers = value;
        while (layers && *layers && n_lower_paths < OVERLAY_MAX_LOWER) {
          char *colon = strchr(layers, ':');
          if (colon)
            *colon = '\0';
          if (layers[0] && strlen(layers) < 512)
            strncpy(lower_paths[n_lower_paths++], layers, 511);
          layers = colon ? colon + 1 : NULL;
        }
      } else if (!strcmp(key, "upperdir")) {
        strncpy(upper_path, value, sizeof(upper_path) - 1);
        have_upper = true;
      } else if (!strcmp(key, "workdir")) {
        strncpy(work_path, value, sizeof(work_path) - 1);
        have_work = true;
      }
      /* index=, metacopy=, userxattr, ... and anything else: accepted
       * and ignored for now rather than failing the mount. */
    }
    cursor = next;
  }
  if (!have_upper || !have_work) {
    kfree(opts);
    return -OVL_EINVAL;
  }
  if (n_lower_paths == 0 && source && source[0] &&
      strcmp(source, "overlay") != 0 && strlen(source) < 512) {
    strncpy(lower_paths[0], source, 511);
    n_lower_paths = 1;
  }
  if (n_lower_paths == 0) {
    kfree(opts);
    return -OVL_EINVAL;
  }

  vfs_node_t *upper = ovl_resolve_dir(base, upper_path);
  vfs_node_t *work = ovl_resolve_dir(base, work_path);
  vfs_node_t *lowers[OVERLAY_MAX_LOWER] = {0};
  int rc = -OVL_ENOENT;
  if (!upper || !work)
    goto out;
  for (int i = 0; i < n_lower_paths; i++) {
    lowers[i] = ovl_resolve_dir(base, lower_paths[i]);
    if (!lowers[i])
      goto out;
  }

  /* The upper layer receives writes: it cannot be an overlay itself, nor
   * share a node with a lower layer or with the work directory. */
  if (overlay_is_inode(upper) || ovl_same_node(upper, work))
    goto out_einval;
  for (int i = 0; i < n_lower_paths; i++)
    if (ovl_same_node(upper, lowers[i]))
      goto out_einval;
  if (upper->mount_id && work->mount_id && upper->mount_id != work->mount_id)
    goto out_einval; /* workdir must share the upper layer's filesystem */

  {
    ovl_entry_list_t work_entries;
    int crc = ovl_collect_dir(work, &work_entries);
    uint32_t wcount = work_entries.count;
    kfree(work_entries.items);
    if (crc || wcount != 0)
      goto out_einval; /* workdir must exist and be empty */
  }

  overlay_sb_t *sb = kcalloc(1, sizeof(*sb));
  if (!sb) {
    rc = -OVL_ENOMEM;
    goto out;
  }
  sb->magic = OVL_SB_MAGIC;
  sb->refs = 1; /* released when the root inode dies */
  sb->upper_root = upper;
  upper = NULL; /* sb owns it now */
  sb->n_lower = n_lower_paths;
  for (int i = 0; i < n_lower_paths; i++) {
    sb->lowers[i] = lowers[i];
    lowers[i] = NULL;
  }
  sb->mount_flags = flags & 0xf;

  /* The root inode holds its own references on the layer roots. */
  vfs_node_t *root_lowers[OVERLAY_MAX_LOWER] = {0};
  vfs_open(sb->upper_root);
  for (int i = 0; i < sb->n_lower; i++) {
    root_lowers[i] = sb->lowers[i];
    vfs_open(root_lowers[i]);
  }
  const char *root_name = "overlay";
  char name_buf[VFS_NAME_MAX + 1];
  if (target && target[0]) {
    const char *slash = strrchr(target, '/');
    const char *base_name = slash ? slash + 1 : target;
    if (base_name[0]) {
      strncpy(name_buf, base_name, sizeof(name_buf) - 1);
      name_buf[sizeof(name_buf) - 1] = '\0';
      root_name = name_buf;
    }
  }
  vfs_node_t *root = ovl_make_node(sb, root_name, "", sb->upper_root,
                                   root_lowers, 0, true);
  if (!root) {
    rc = -OVL_ENOMEM;
    ovl_sb_put(sb);
    goto out;
  }
  rc = vfs_mount_ex(point, root, source && source[0] ? source : "overlay",
                    "overlay", target);
  if (rc) {
    /* Mount failed: our root reference is the only one left. */
    vfs_close(root);
    ovl_sb_put(sb);
    goto out;
  }
  /* vfs_mount_ex() consumed the root reference; drop the creator's
   * superblock reference too, leaving the root inode's own reference as
   * the one released when the mount root is finally destroyed. */
  ovl_sb_put(sb);
  kfree(opts);
  vfs_close(work);
  return 0;

out_einval:
  rc = -OVL_EINVAL;
out:
  ovl_close_many(upper, lowers, n_lower_paths, work);
  kfree(opts);
  return rc;
}
