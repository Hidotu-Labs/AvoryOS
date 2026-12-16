#ifndef AVORY_FS_FUSE_H
#define AVORY_FS_FUSE_H
#include <ascension/fs/vfs.h>
void fuse_init(void);
bool fuse_is_device(vfs_node_t *node);
void fuse_abort_device(vfs_node_t *node);
/* Caller has checked CAP_SYS_ADMIN; mount options are a kernel string. */
int fuse_mount_at(vfs_node_t *point, const char *source, const char *type,
                    const char *path, uint64_t flags, const char *options);
/* Only called for the root of a FUSE mount, after namespace/global detach. */
bool fuse_is_root(vfs_node_t *node);
bool fuse_mount_busy(vfs_node_t *node);
void fuse_detach_mount(vfs_node_t *node);
/* Any inode of a FUSE mount (view nodes resolve to their backing inode). */
bool fuse_is_inode(vfs_node_t *node);
/* Anonymous major-zero device shared by all inodes on one FUSE connection. */
uint32_t fuse_device_minor(vfs_node_t *node);
/* Linux's FUSE superblock options for /proc/mounts and mountinfo, comma-led:
 * ",user_id=U,group_id=G[,allow_other]". fusermount3 -u refuses to unmount
 * for a non-root caller unless it finds user_id=<its uid> there. Writes ""
 * for a node that is not a FUSE inode. */
void fuse_mount_options(vfs_node_t *node, char *out, size_t size);
/* On a writable open with O_TRUNC, use atomic FUSE OPEN when negotiated. */
int fuse_open_truncated(vfs_node_t *node, uint32_t access_mode);
/* SETATTR atime/mtime; the caller has done the permission check. */
int fuse_set_times(vfs_node_t *node, uint32_t atime, uint32_t mtime);
/* RENAME across directories of one connection; -EXDEV otherwise. */
int fuse_rename_cross(vfs_node_t *old_dir, char *old_name, vfs_node_t *new_dir, char *new_name);
void fuse_lockdiag_dump(void);
#endif
