/* Shared by tmpfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_TMPFS_INTERNAL_H
#define SRC_FS_PSEUDO_TMPFS_INTERNAL_H

#include <ascension/fs/tmpfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/vfs.h>
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "arch/uaccess.h"
#define PAGE_SIZE 4096

tmpfs_sb_t *tmpfs_sb_from_node(vfs_node_t *node);
void tmpfs_destroy_node(vfs_node_t *node);
uint32_t tmpfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer);
uint32_t tmpfs_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer);
int tmpfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len);
uint64_t tmpfs_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                           uint64_t prot, uint64_t flags, uint64_t offset);
int tmpfs_truncate(vfs_node_t *node, uint32_t new_len);
void tmpfs_wire_dir_ops(vfs_node_t *n);
vfs_node_t *tmpfs_make_node(tmpfs_sb_t *sb, const char *name,
                                    uint16_t perm, uint32_t type);
int tmpfs_unlink(vfs_node_t *node, char *name);
int tmpfs_rename(vfs_node_t *node, char *old_name, char *new_name);

#endif
