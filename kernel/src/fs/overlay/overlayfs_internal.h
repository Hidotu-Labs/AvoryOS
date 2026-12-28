/* Shared by overlayfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_OVERLAY_OVERLAYFS_INTERNAL_H
#define SRC_FS_OVERLAY_OVERLAYFS_INTERNAL_H

#include <ascension/fs/overlayfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/mm/heap.h>
#include "console/klog.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#define OVL_ENOENT 2
#define OVL_EIO 5
#define OVL_ENOMEM 12
#define OVL_EEXIST 17
#define OVL_EINVAL 22
#define OVL_ENAMETOOLONG 36

#define OVL_MAGIC 0x4f564c31u /* "OVL1" */
#define OVL_SB_MAGIC 0x4f564c32u /* "OVL2" */
#define OVL_WHITEOUT_PREFIX ".wh."
#define OVL_OPAQUE_NAME ".wh..wh..opq"
#define OVL_WH_MAX_NAME (VFS_NAME_MAX - 4) /* minus strlen(".wh.") */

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

/* ------------------------------------------------------------------ */
/* entry collection (generic directory enumeration)                    */
/* ------------------------------------------------------------------ */

typedef struct {
  overlay_entry_t *items;
  uint32_t count;
  uint32_t cap;
} ovl_entry_list_t;

/* ------------------------------------------------------------------ */
/* lookup                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
  vfs_node_t *upper; /* owned or NULL */
  vfs_node_t *lowers[OVERLAY_MAX_LOWER]; /* owned or NULL */
  bool has_lower;
} ovl_lookup_t;

char *ovl_strdup(const char *s);
char *ovl_join_path(const char *parent, const char *name);
void ovl_sb_put(overlay_sb_t *sb);
vfs_node_t *ovl_backend_finddir(vfs_node_t *dir, const char *name);
int ovl_collect_dir(vfs_node_t *dir, ovl_entry_list_t *out);
bool ovl_remove_whiteout(vfs_node_t *upper_dir, const char *name);
void ovl_sync_meta(vfs_node_t *node);
vfs_node_t *ovl_make_node(overlay_sb_t *sb, const char *name,
                                 const char *path, vfs_node_t *upper,
                                 vfs_node_t **lowers, uint64_t mount_id,
                                 bool is_root);
int ovl_dir_upper(vfs_node_t *dir_node, vfs_node_t **out);
int ovl_build_snapshot(overlay_inode_t *ino);
bool ovl_lookup_child(overlay_inode_t *dir_ino, const char *name,
                             ovl_lookup_t *out);
vfs_node_t *ovl_op_finddir(vfs_node_t *node, char *name);
int ovl_ensure_upper_dir(overlay_sb_t *sb, const char *relpath,
                                vfs_node_t **out);
int ovl_copy_leaf(vfs_node_t *src, vfs_node_t *dst_parent,
                         const char *name);

/* Copy one (lower or upper) tree node into an upper directory as `name`,
 * recursively for directories. Existing destination entries win (this is
 * a merge copy used by copy-up and rename fallbacks); whiteouted names
 * in the destination are skipped when the destination pre-exists. */
int ovl_copy_tree(vfs_node_t *src, vfs_node_t *dst_parent,
                         const char *name);
int ovl_copy_up_tree(vfs_node_t *node);
int ovl_delete_tree(vfs_node_t *parent, const char *name);
uint32_t ovl_op_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer);
uint32_t ovl_op_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer);
uint64_t ovl_io64_size(vfs_node_t *node);
uint32_t ovl_io64_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                              uint8_t *buffer);
uint32_t ovl_io64_write(vfs_node_t *node, uint64_t offset,
                               uint32_t size, uint8_t *buffer);
uint32_t ovl_io64_append(vfs_node_t *node, uint32_t size,
                                uint8_t *buffer, uint64_t *end_offset);
int ovl_io64_truncate(vfs_node_t *node, uint64_t size);
int ovl_op_truncate(vfs_node_t *node, uint32_t size);
int ovl_op_fallocate(vfs_node_t *node, int mode, uint32_t offset,
                            uint32_t len);
uint64_t ovl_op_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                            uint64_t prot, uint64_t flags, uint64_t offset);
int ovl_op_poll(vfs_node_t *node, int events);
int ovl_op_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg);
int ovl_op_statfs(vfs_node_t *node, struct statfs_buf *buf);
int ovl_op_readlink(vfs_node_t *node, char *buf, uint32_t size);
int ovl_op_chmod(vfs_node_t *node, uint16_t permission);
int ovl_op_chown(vfs_node_t *node, uint32_t uid, uint32_t gid);
uint32_t ovl_op_nlink(vfs_node_t *node);
int ovl_op_create(vfs_node_t *node, char *name, uint16_t permission);
int ovl_op_mkdir(vfs_node_t *node, char *name, uint16_t permission);
int ovl_op_symlink(vfs_node_t *node, char *name, char *target);
int ovl_op_mknod(vfs_node_t *node, char *name, uint16_t permission,
                        uint32_t flags, void *device);
int ovl_op_unlink(vfs_node_t *node, char *name);
int ovl_op_rmdir(vfs_node_t *node, char *name);
int ovl_op_link(vfs_node_t *dir, char *name, vfs_node_t *target);
int ovl_op_rename(vfs_node_t *node, char *old_name, char *new_name);

static inline bool ovl_is_reserved(const char *name) {
  return strncmp(name, OVL_WHITEOUT_PREFIX, 4) == 0;
}

static inline uint32_t ovl_type_of(vfs_node_t *node) {
  return node ? (node->flags & FS_TYPE_MASK) : 0;
}

/* First lower-layer node an inode has, topmost layer first. */
static inline vfs_node_t *ovl_top_lower(overlay_inode_t *ino) {
  for (int i = 0; i < ino->sb->n_lower; i++)
    if (ino->lowers[i])
      return ino->lowers[i];
  return NULL;
}

/* The node reads/writes go to right now: upper when present. */
static inline vfs_node_t *ovl_eff(overlay_inode_t *ino) {
  return ino->upper ? ino->upper : ovl_top_lower(ino);
}

static inline void ovl_create_opaque_marker(vfs_node_t *upper_dir) {
  vfs_node_t *existing = ovl_backend_finddir(upper_dir, OVL_OPAQUE_NAME);
  if (existing) {
    vfs_close(existing);
    return;
  }
  vfs_create(upper_dir, (char *)OVL_OPAQUE_NAME, 0);
}

static inline void ovl_bump_gen(overlay_inode_t *ino) {
  if (ino)
    __atomic_add_fetch(&ino->gen, 1, __ATOMIC_RELEASE);
}

static inline void ovl_lookup_close(ovl_lookup_t *lk, int n_lower) {
  if (lk->upper)
    vfs_close(lk->upper);
  for (int i = 0; i < n_lower; i++)
    if (lk->lowers[i])
      vfs_close(lk->lowers[i]);
  memset(lk, 0, sizeof(*lk));
}

#endif
