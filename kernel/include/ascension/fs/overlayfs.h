#ifndef FS_OVERLAYFS_H
#define FS_OVERLAYFS_H

#include <ascension/fs/vfs.h>
#include <stdbool.h>
#include <stdint.h>

/* Linux overlayfs statfs magic ("ovl" + version markers). */
#define OVERLAYFS_MAGIC 0x794c7630u

#define OVERLAY_MAX_LOWER 8
#define OVERLAY_MAX_COMPONENTS 256

/* Create and attach an overlayfs mount at `point`.
 *
 * Options (comma-separated, in `data`): lowerdir=path[:path...] (leftmost
 * layer is the topmost), upperdir=path, workdir=path. When lowerdir is
 * absent, `source` is used as the lowerdir unless it is the literal type
 * name "overlay". Paths resolve relative to `base` (the caller's cwd node
 * for relative mount targets). `flags` carries the MS_* mount flags; bit 0
 * (MS_RDONLY) makes the whole mount read-only.
 *
 * On success the mount is attached through vfs_mount_ex(), which handles
 * both the initial mount table and a private mount namespace. Returns 0 or
 * a negative errno. */
int overlay_mount_at(vfs_node_t *point, const char *target, const char *source,
                     const char *data, uint64_t flags, vfs_node_t *base);

/* True when `node` (a view or its backing) is an overlayfs inode. */
bool overlay_is_inode(vfs_node_t *node);
/* True when `node` is the root of an overlayfs mount. */
bool overlay_is_mount_root(vfs_node_t *node);

/* Cross-directory rename inside one overlayfs mount. Both parents may be
 * namespace views; they are normalised to their backing inodes here.
 * Returns 0 or a negative errno (-EXDEV across mounts). */
int overlay_rename_cross(vfs_node_t *old_parent, char *old_name,
                         vfs_node_t *new_parent, char *new_name);

#endif
