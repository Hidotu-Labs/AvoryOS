/* Shared by ext4_extent.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXT4_EXT4_EXTENT_INTERNAL_H
#define SRC_FS_EXT4_EXT4_EXTENT_INTERNAL_H

#include <ascension/fs/ext4/ext4_extent.h>
#include "drivers/storage/block.h"
#include "fs/ext2/ext2_internal.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>

#define EXT4_MAX_PHYS_BLOCK ((1ULL << 48) - 1)

struct rust_ext4_extent_lookup {
    uint64_t pblock;
    uint64_t child_phys;
    uint32_t run_len;
    uint32_t hole_limit;
};

extern int rust_ext4_lookup_extent_node(const uint8_t *node, size_t node_bytes,
                                        uint32_t logical_block,
                                        uint64_t blocks_count,
                                        uint16_t max_depth, uint32_t hole_limit,
                                        struct rust_ext4_extent_lookup *out);

uint64_t ext4_extent_get_pblock(ext4_extent_t *ex);
bool ext4_inode_has_extents(ext2_inode_t *inode);
uint64_t ext4_get_extent_state(ext2_mount_t *mnt, ext2_inode_t *inode,
                               uint32_t logical_block, uint32_t *out_run_len,
                               bool *out_unwritten);
uint64_t ext4_get_block_num(ext2_mount_t *mnt, ext2_inode_t *inode, uint32_t logical_block);
void ext4_extent_init_inode(ext2_inode_t *inode);
bool ext4_extent_node_valid(const ext4_extent_header_t *hdr,
                                   size_t node_bytes, uint16_t depth);
int ext4_extent_write_node(ext2_mount_t *mnt, uint64_t block,
                                  void *buffer);
int ext4_extent_insert_leaf_entry(ext4_extent_header_t *hdr,
                                         ext4_extent_t *exts,
                                         uint32_t logical_block,
                                         uint64_t phys_block,
                                         uint16_t raw_len);
int ext4_extent_insert(ext2_mount_t *mnt, ext2_inode_t *inode,
                       uint32_t inode_num, uint32_t logical_block,
                       uint64_t phys_block, uint16_t len);
uint64_t ext4_alloc_goal(ext2_mount_t *mnt, ext2_inode_t *inode,
                         uint32_t inode_num, uint32_t logical_block);

static inline void ext4_extent_set_pblock(ext4_extent_t *ex, uint64_t phys_block) {
    ex->ee_start_lo = (uint32_t)phys_block;
    ex->ee_start_hi = (uint16_t)(phys_block >> 32);
}

static inline uint64_t ext4_idx_get_pblock(ext4_extent_idx_t *idx) {
    return ((uint64_t)idx->ei_leaf_hi << 32) | idx->ei_leaf_lo;
}

#endif
