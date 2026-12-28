/* Shared by sys_stat.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_FS_SYS_STAT_INTERNAL_H
#define SRC_SYSCALLS_FS_SYS_STAT_INTERNAL_H

#include <ascension/syscalls/sys_io_shared.h>
#include "../../console/klog.h"
#include "../../drivers/storage/block.h"
#include "../../fb/framebuffer.h"
#include <ascension/fs/fuse.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/procfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/syscall.h>
#include <stdint.h>

/* Block-backed filesystem statfs handlers. When a file/dir carries one of
 * these, node->device points at a mount struct whose first word is the
 * backing struct block_device* (ext2_mount_t::dev, fat_mount_t::dev). */
extern int ext4_statfs_impl(vfs_node_t *, struct statfs_buf *);
extern int ext2_statfs_impl(vfs_node_t *, struct statfs_buf *);
extern int fat_statfs_impl(vfs_node_t *, struct statfs_buf *);
extern int exfat_statfs_impl(vfs_node_t *, struct statfs_buf *);

uint64_t sys_stat(uint64_t path_ptr, uint64_t statbuf_ptr, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_lstat(uint64_t path_ptr, uint64_t statbuf_ptr, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_fstat(uint64_t fd, uint64_t statbuf_ptr, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_statx(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                           uint64_t mask, uint64_t statxbuf_ptr, uint64_t a5);
uint64_t sys_newfstatat(uint64_t dirfd, uint64_t pathname_ptr,
                                uint64_t statbuf_ptr, uint64_t flags,
                                uint64_t a4, uint64_t a5);

#endif
