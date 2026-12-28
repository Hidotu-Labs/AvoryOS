#ifndef FS_EXT2_INTERNAL_H
#define FS_EXT2_INTERNAL_H

#include <ascension/fs/ext2/ext2.h>
#include <ascension/fs/ext3/ext3.h>
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "apic/lapic_timer.h"
#include <stdbool.h>

/* Optional owner-only diagnostic phase for synchronous metadata home writes. */
int ext2_write_block_phase(ext2_mount_t *mnt, uint64_t block_num,
                           const void *buffer, const char **phase);
/* Caller supplies four static labels: allocation, cache publication, device
 * I/O and cache completion. The labels must outlive the transaction. */
int ext2_write_block_traced(ext2_mount_t *mnt, uint64_t block_num,
                            const void *buffer, const char **phase,
                            const char *const stages[4]);

/* Try a contiguous read ending in a partial data block. The caller
 * supplies room for count whole blocks and copies only requested bytes. */
bool ext2_try_read_tail(ext2_mount_t *mnt, uint64_t first, uint32_t count,
                        uint8_t *scratch);

/* Data runs only; metadata keeps the single-block journal path. */
int ext2_write_blocks(ext2_mount_t *mnt, uint64_t first, uint32_t count,
                      const void *buffer);

/* Scattered metadata writes.  Each member is one full, distinct block and the
 * members may complete out of order; the driver's pipelined batch is used when
 * available, otherwise the single-block path runs in order.  `result` is
 * filled per entry: 0 success, -1 failure.  Returns 0 when every member
 * reached the device, -1 otherwise. */
typedef struct {
  uint64_t block_num;
  const void *buffer;
  int result;
} ext2_block_write_t;

int ext2_write_blocks_batch(ext2_mount_t *mnt, ext2_block_write_t *entries,
                            uint32_t count);
int ext2_write_blocks_batch_nocache(ext2_mount_t *mnt,
                                    ext2_block_write_t *entries,
                                    uint32_t count);

int  ext2_write_superblock(ext2_mount_t *mnt);
int  ext2_write_bgdt(ext2_mount_t *mnt);
int  ext2_load_bgdt(ext2_mount_t *mnt);
int  ext2_reload_metadata(ext2_mount_t *mnt);
void ext2_free_bgdt(ext2_mount_t *mnt);

/* Lazy metadata counters: allocators mark the mount dirty, the journal commit
 * (or an explicit flush when no transaction is active) writes bgdt + sb. */
void ext2_mark_metadata_dirty(ext2_mount_t *mnt);
void ext2_mark_group_dirty(ext2_mount_t *mnt, uint32_t group);
int ext2_flush_metadata(ext2_mount_t *mnt);

uint64_t ext2_get_block_num(ext2_mount_t *mnt, ext2_inode_t *inode,
                            uint32_t logical_block);
int ext2_get_block_num_checked(ext2_mount_t *mnt, ext2_inode_t *inode,
                                uint32_t logical_block, uint64_t *disk_block);
int      ext2_set_block_num(ext2_mount_t *mnt, ext2_inode_t *inode,
                            uint32_t logical_block, uint64_t disk_block);

/* Blocks one ext2 (block-mapped) write maps per transaction. */
#define EXT2_MAPPED_WRITE_BATCH 32u

/* Blocks one extent-mapped write puts in a single disk request and journal
 * transaction. A hard disk does about a hundred separate requests a second,
 * so this is what bounds unpacking speed: 128 KiB for every block size up to
 * 4 KiB, and never fewer than 32 blocks. */
static inline uint32_t ext2_write_batch_blocks(const ext2_mount_t *mnt) {
  uint32_t blocks = mnt->block_size ? 128u * 1024u / mnt->block_size : 32u;
  if (blocks > EXT2_WRITE_RUN_MAX)
    blocks = EXT2_WRITE_RUN_MAX;
  return blocks < 32u ? 32u : blocks;
}

uint64_t ext2_alloc_run_hint(ext2_mount_t *mnt, uint64_t goal,
                              uint32_t max_blocks, uint32_t *run_count);
uint64_t ext2_alloc_run_hint_low(ext2_mount_t *mnt, uint64_t goal,
                                  uint32_t max_blocks, uint32_t *run_count);
uint64_t ext2_alloc_block(ext2_mount_t *mnt);
uint64_t ext2_alloc_block_hint(ext2_mount_t *mnt, uint64_t goal);
uint64_t ext2_alloc_block_extent(ext2_mount_t *mnt);
uint64_t ext2_alloc_block_extent_hint(ext2_mount_t *mnt, uint64_t goal);
uint32_t ext2_alloc_inode(ext2_mount_t *mnt);
int      ext2_free_block(ext2_mount_t *mnt, uint64_t block_num);
int      ext2_free_inode(ext2_mount_t *mnt, uint32_t inode_num);
bool     ext2_inode_allocated(ext2_mount_t *mnt, uint32_t inode_num);

void ext2_free_indirect(ext2_mount_t *mnt, uint64_t indirect_block);
void ext2_free_dindirect(ext2_mount_t *mnt, uint64_t dindirect_block);
void ext2_free_tindirect(ext2_mount_t *mnt, uint64_t tindirect_block);
void ext2_free_all_blocks(ext2_mount_t *mnt, ext2_inode_t *inode);
int  ext2_block_truncate(ext2_mount_t *mnt, uint32_t ino, ext2_inode_t *inode,
                         uint32_t new_len);

int          ext2_write_inode(ext2_mount_t *mnt, uint32_t inode_num,
                              const ext2_inode_t *inode);
vfs_node_t  *ext2_make_vfs_node(ext2_mount_t *mnt, uint32_t inode_num,
                                ext2_inode_t *inode);

uint32_t ext2_current_time(void);

/* Fault user pages before entering a filesystem transaction. The callback
 * writes kernel memory and releases its transaction before returning. */
uint32_t ext2_write_staged(vfs_node_t *node, uint32_t offset, uint32_t size,
                           uint8_t *buffer,
                           uint32_t (*write_kernel)(vfs_node_t *, uint32_t,
                                                    uint32_t, uint8_t *));

int              ext2_add_dir_entry(ext2_mount_t *mnt, uint32_t dir_inode_num,
                                    uint32_t child_inode_num, const char *name,
                                    uint8_t file_type);
int              ext2_remove_dir_entry(ext2_mount_t *mnt, uint32_t dir_inode_num,
                                       const char *name);
int              ext2_replace_dir_entry(ext2_mount_t *mnt, uint32_t dir_inode_num,
                                        const char *name, uint32_t child_inode_num,
                                        uint8_t file_type);
bool             ext2_dir_is_empty(ext2_mount_t *mnt, uint32_t inode_num);

typedef enum {
  EXT2_DINDEX_NONE,   /* no index: search the directory */
  EXT2_DINDEX_ABSENT, /* the name is not in the directory */
  EXT2_DINDEX_MAYBE,  /* probably there; *block is where to look first */
} ext2_dindex_result_t;
uint32_t ext2_dindex_hash(const char *name, uint32_t len);
ext2_dindex_result_t ext2_dindex_lookup(ext2_mount_t *mnt, uint32_t ino,
                                        uint32_t hash, uint32_t *block);
void ext2_dindex_found(ext2_mount_t *mnt, uint32_t ino, uint32_t hash,
                       uint32_t block);
void ext2_dindex_add(ext2_mount_t *mnt, uint32_t ino, const char *name);
void ext2_dindex_drop(ext2_mount_t *mnt, uint32_t ino);
void ext2_dindex_build(ext2_mount_t *mnt, uint32_t ino);

/* Directory blocks come from disk and are untrusted. True when the record at
 * `offset` lies inside its block and is long enough for its own name; only
 * then may its fields be used to compute sizes or to edit the block. */
static inline bool ext2_dirent_valid(const ext2_mount_t *mnt,
                                     const uint8_t *block, uint32_t offset) {
  if (mnt->block_size - offset < 8)
    return false;
  const ext2_dirent_t *entry = (const ext2_dirent_t *)(block + offset);
  return entry->rec_len >= 8 && (entry->rec_len & 3) == 0 &&
         entry->rec_len <= mnt->block_size - offset &&
         entry->name_len <= entry->rec_len - 8;
}

struct dirent   *ext2_readdir_impl(vfs_node_t *node, uint64_t cookie);
int ext2_readdir_batch_impl(vfs_node_t *node, uint64_t cookie,
                            readdir_emit_t emit, void *ctx);
vfs_node_t      *ext2_finddir_impl(vfs_node_t *node, char *name);
vfs_node_t      *ext2_finddir_vfs(vfs_node_t *node, char *name);
void             ext2_node_drop(vfs_node_t *node);
int              ext2_create_impl(vfs_node_t *node, char *name, uint16_t permission);
int              ext2_mkdir_impl(vfs_node_t *node, char *name, uint16_t permission);

uint32_t ext2_read_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer);
uint32_t ext2_write_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer);
uint32_t ext2_append_impl(vfs_node_t *node, uint32_t size, uint8_t *buffer,
                          uint32_t *end_offset);
void     ext2_node_written(vfs_node_t *node, uint32_t offset, uint32_t length,
                           const uint8_t *buffer);
int      ext2_truncate_impl(vfs_node_t *node, uint32_t new_len);
int      ext2_fallocate_impl(vfs_node_t *node, int mode, uint32_t offset,
                              uint32_t len);

int ext2_unlink_impl(vfs_node_t *node, char *name);
int ext2_rmdir_impl(vfs_node_t *node, char *name);
int ext2_readlink_impl(vfs_node_t *node, char *buf, uint32_t size);
int ext2_symlink_impl(vfs_node_t *node, char *name, char *target);
int ext2_link_impl(vfs_node_t *dir, char *name, vfs_node_t *target);
int ext2_rename_impl(vfs_node_t *node, char *old_name, char *new_name);
int ext2_rename_cross(vfs_node_t *old_parent, char *old_name,
                      vfs_node_t *new_parent, char *new_name);
int ext2_chmod_impl(vfs_node_t *node, uint16_t permission);
int ext2_chown_impl(vfs_node_t *node, uint32_t uid, uint32_t gid);
int ext2_utime_impl(vfs_node_t *node, uint32_t atime, uint32_t mtime);
int ext2_mknod_impl(vfs_node_t *node, char *name, uint16_t permission,
                    uint32_t flags, void *device);

ext2_mount_t *ext2_init_mount(struct block_device *dev, bool read_only);

#endif
