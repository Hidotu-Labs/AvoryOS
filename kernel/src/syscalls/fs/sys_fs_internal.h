/* Shared by sys_fs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_FS_SYS_FS_INTERNAL_H
#define SRC_SYSCALLS_FS_SYS_FS_INTERNAL_H

#include <ascension/syscalls/sys_io_shared.h>
#include "../../console/klog.h"
#include "../../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/socket/af_unix.h>
#include <ascension/syscalls/syscall.h>
#include "../../lib/tsc.h"
#include <stdint.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/fuse.h>
#include <ascension/sched/capability.h>
#define fs_root vfs_task_root()

#define AT_REMOVEDIR        0x200
#define AT_EMPTY_PATH       0x1000 /* linkat: use olddirfd as the source if oldpath is "" */

// open_tree/fspick: explicit -ENOSYS so libmount falls back to legacy
// mount(2). fsopen/fsconfig/fsmount/move_mount live in sys_mount_api.c.
void syscall_register_mount_api(void);

int fs_copy_user_path(const char *user_path, char *dst, size_t dst_size);
vfs_node_t *vfs_resolve_symlink_node(vfs_node_t *base, const char *path);
vfs_node_t *resolve_parent_and_name(const char *path, char *name_out,
                                     size_t name_size);
vfs_node_t *resolve_parent_and_name_at(vfs_node_t *dir, const char *path,
                                        char *name_out, size_t name_size);
uint64_t sys_mkdir(uint64_t pathname, uint64_t mode, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5);

// ---------------------------------------------------------------------------
// mkdir / mkdirat
// ---------------------------------------------------------------------------
uint64_t sys_mkdirat(uint64_t dirfd, uint64_t pathname, uint64_t mode,
                             uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_unlinkat(uint64_t dirfd, uint64_t pathname, uint64_t flags,
                              uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_unlink(uint64_t pathname_ptr, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_rmdir(uint64_t pathname_ptr, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_rename(uint64_t oldpath_ptr, uint64_t newpath_ptr,
                            uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5);

// ---------------------------------------------------------------------------
// rename
// ---------------------------------------------------------------------------
uint64_t sys_renameat(uint64_t olddfd, uint64_t oldname_ptr,
                             uint64_t newdfd, uint64_t newname_ptr,
                             uint64_t a4, uint64_t a5);
uint64_t sys_renameat2(uint64_t olddfd, uint64_t oldname_ptr,
                              uint64_t newdfd, uint64_t newname_ptr,
                              uint64_t flags, uint64_t a5);
uint64_t sys_symlink(uint64_t target_ptr, uint64_t linkpath_ptr,
                             uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5);
uint64_t sys_symlinkat(uint64_t target_ptr, uint64_t newdirfd,
                              uint64_t linkpath_ptr, uint64_t a3, uint64_t a4,
                              uint64_t a5);
uint64_t sys_mknod(uint64_t pathname_ptr, uint64_t mode, uint64_t dev,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_mknodat(uint64_t dirfd, uint64_t pathname_ptr, uint64_t mode,
                            uint64_t dev, uint64_t a4, uint64_t a5);
uint64_t sys_readlink(uint64_t pathname_ptr, uint64_t buf_ptr,
                              uint64_t bufsiz, uint64_t a3, uint64_t a4,
                              uint64_t a5);
uint64_t sys_readlinkat(uint64_t dirfd, uint64_t pathname_ptr,
                                uint64_t buf_ptr, uint64_t bufsiz,
                                uint64_t a4, uint64_t a5);
uint64_t sys_link(uint64_t oldpath_ptr, uint64_t newpath_ptr,
                          uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_linkat(uint64_t olddirfd, uint64_t oldpath_ptr,
                            uint64_t newdirfd, uint64_t newpath_ptr,
                            uint64_t flags, uint64_t a5);

#endif
