/* Shared by ext4_mount.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXT4_EXT4_MOUNT_INTERNAL_H
#define SRC_FS_EXT4_EXT4_MOUNT_INTERNAL_H

#include <ascension/fs/ext4/ext4.h>
#include <ascension/fs/ext4/ext4_extent.h>
#include "fs/ext2/ext2_internal.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>
#include "lib/string.h"
#include "arch/uaccess.h"

/* Read-modify-write source for a partial head or tail block, read before the
 * journal is taken. The journal is a single owner: a disk read inside it made
 * every other writer (and the commit) wait out the seek, which on a hard disk
 * under boot-time readahead reached seconds ("JBD2 wait >5s" in phase
 * write-data-read). The image is used only if, under the journal, the block
 * maps to the same disk block and its write sequence has not moved. */
struct ext4_rmw_prefetch {
    uint32_t logical;
    uint64_t disk_block;
    uint64_t seq;
    uint8_t *data;
};

extern int rust_ext4_check_feature_flags(uint32_t log_block_size,
                                         uint16_t desc_size, uint32_t compat,
                                         uint32_t incompat, uint32_t ro_compat,
                                         bool require_extents,
                                         bool *out_read_only);

int ext4_check_feature_flags(const ext2_superblock_t *sb,
                             bool require_extents, bool *read_only);
uint32_t ext4_read_impl(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t ext4_write_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer);
int ext4_create_impl(vfs_node_t *node, char *name, uint16_t permission);
void ext4_log_flags(ext4_mount_t *mnt);

#endif
