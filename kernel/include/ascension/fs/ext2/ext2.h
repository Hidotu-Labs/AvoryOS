#ifndef FS_EXT2_H
#define FS_EXT2_H

#include "drivers/storage/block.h"
#include <ascension/fs/vfs.h>
#include "lock/spinlock.h"
#include <ascension/sched/wait.h>
#include <stdbool.h>
#include <stdint.h>

#define EXT2_MAGIC 0xEF53
#define EXT2_ROOT_INODE 2
#define EXT2_DIRECT_BLOCKS 12
#define EXT2_GOOD_OLD_INODE_SIZE 128
#define EXT2_FEATURE_COMPAT_DIR_INDEX 0x0020
#define EXT2_FEATURE_INCOMPAT_64BIT 0x0080
#define EXT2_INDEX_FL 0x00001000

#define EXT2_S_IFREG 0x8000
#define EXT2_S_IFDIR 0x4000
#define EXT2_S_IFLNK 0xA000
#define EXT2_S_IFSOCK 0xC000
#define EXT2_S_IFIFO 0x1000

#define EXT2_FT_UNKNOWN 0
#define EXT2_FT_REG_FILE 1
#define EXT2_FT_DIR 2
#define EXT2_FT_CHRDEV 3
#define EXT2_FT_BLKDEV 4
#define EXT2_FT_FIFO 5
#define EXT2_FT_SOCK 6
#define EXT2_FT_SYMLINK 7

typedef struct {
  uint32_t s_inodes_count;
  uint32_t s_blocks_count;
  uint32_t s_r_blocks_count;
  uint32_t s_free_blocks_count;
  uint32_t s_free_inodes_count;
  uint32_t s_first_data_block;
  uint32_t s_log_block_size;
  uint32_t s_log_frag_size;
  uint32_t s_blocks_per_group;
  uint32_t s_frags_per_group;
  uint32_t s_inodes_per_group;
  uint32_t s_mtime;
  uint32_t s_wtime;
  uint16_t s_mnt_count;
  uint16_t s_max_mnt_count;
  uint16_t s_magic;
  uint16_t s_state;
  uint16_t s_errors;
  uint16_t s_minor_rev_level;
  uint32_t s_lastcheck;
  uint32_t s_checkinterval;
  uint32_t s_creator_os;
  uint32_t s_rev_level;
  uint16_t s_def_resuid;
  uint16_t s_def_resgid;
  uint32_t s_first_ino;
  uint16_t s_inode_size;
  uint16_t s_block_group_nr;
  uint32_t s_feature_compat;
  uint32_t s_feature_incompat;
  uint32_t s_feature_ro_compat;
  uint8_t s_uuid[16];
  char s_volume_name[16];
  uint8_t s_last_mounted[64];
  uint32_t s_algo_bitmap;
  uint8_t s_prealloc_blocks;
  uint8_t s_prealloc_dir_blocks;
  uint16_t s_reserved_gdt_blocks;
  uint8_t s_journal_uuid[16];
  uint32_t s_journal_inum;
  uint32_t s_journal_dev;
  uint32_t s_last_orphan;
  uint32_t s_hash_seed[4];
  uint8_t s_def_hash_version;
  uint8_t s_jnl_backup_type;
  uint16_t s_desc_size;
  uint32_t s_default_mount_opts;
  uint32_t s_first_meta_bg;
  uint32_t s_mkfs_time;
  uint32_t s_jnl_blocks[17];
  uint32_t s_blocks_count_hi;
  uint32_t s_r_blocks_count_hi;
  uint32_t s_free_blocks_count_hi;
  uint8_t s_padding[676];
} __attribute__((packed)) ext2_superblock_t;
_Static_assert(sizeof(ext2_superblock_t) == 1024,
               "ext4 superblock must occupy exactly 1024 bytes");
_Static_assert(__builtin_offsetof(ext2_superblock_t, s_blocks_count_hi) == 0x150,
               "ext4 high block counters must match the on-disk offset");

typedef struct {
  uint32_t bg_block_bitmap;
  uint32_t bg_inode_bitmap;
  uint32_t bg_inode_table;
  uint16_t bg_free_blocks_count;
  uint16_t bg_free_inodes_count;
  uint16_t bg_used_dirs_count;
  uint16_t bg_flags;
  uint32_t bg_exclude_bitmap_lo;
  uint16_t bg_block_bitmap_csum_lo;
  uint16_t bg_inode_bitmap_csum_lo;
  uint16_t bg_itable_unused_lo;
  uint16_t bg_checksum;
  uint32_t bg_block_bitmap_hi;
  uint32_t bg_inode_bitmap_hi;
  uint32_t bg_inode_table_hi;
  uint16_t bg_free_blocks_count_hi;
  uint16_t bg_free_inodes_count_hi;
  uint16_t bg_used_dirs_count_hi;
  uint16_t bg_itable_unused_hi;
  uint32_t bg_exclude_bitmap_hi;
  uint16_t bg_block_bitmap_csum_hi;
  uint16_t bg_inode_bitmap_csum_hi;
  uint32_t bg_reserved;
} __attribute__((packed)) ext2_bgd_t;
_Static_assert(sizeof(ext2_bgd_t) == 64,
               "extended ext4 group descriptor must occupy 64 bytes");
_Static_assert(__builtin_offsetof(ext2_bgd_t, bg_block_bitmap_hi) == 0x20,
               "ext4 high group fields must match the on-disk offset");

typedef struct {
  uint16_t i_mode;
  uint16_t i_uid;
  uint32_t i_size;
  uint32_t i_atime;
  uint32_t i_ctime;
  uint32_t i_mtime;
  uint32_t i_dtime;
  uint16_t i_gid;
  uint16_t i_links_count;
  uint32_t i_blocks;
  uint32_t i_flags;
  uint32_t i_osd1;
  uint32_t i_block[15];
  uint32_t i_generation;
  uint32_t i_file_acl;
  uint32_t i_dir_acl;
  uint32_t i_faddr;
  uint8_t i_osd2[12];
} __attribute__((packed)) ext2_inode_t;

typedef struct {
  uint32_t inode;
  uint16_t rec_len;
  uint8_t name_len;
  uint8_t file_type;
  char name[];
} __attribute__((packed)) ext2_dirent_t;

#define EXT3_JOURNAL_MAP_SLOTS 64

/* Host tests include this header directly; keep the lock/type dependencies
 * implicit through ext2.h's own includes. Journal descriptor tag capacity is
 * (block_size - header) / tag = 126 at 1 KiB. A transaction whose write-set
 * exceeds one descriptor uses consecutive descriptor/payload groups, capped
 * at EXT3_JOURNAL_SEG_MAX groups before it aborts instead of writing home
 * blocks unjournaled. */
#define EXT3_JOURNAL_SEG_MAX 8
#define EXT3_TXN_CHUNK_ENTRIES 32

/* One unique metadata block staged by the active transaction. `image` is the
 * latest full-block content for that block; `payload_pos`/`desc_pos` are
 * logical journal block indexes assigned when the block first appeared. */
typedef struct {
  uint64_t block;
  uint32_t payload_pos;
  uint32_t desc_pos;
  uint8_t *image;
  /* The block was freed after this image was staged (jbd2 "forget"). It may
   * already hold file data: never serve the image to readers and never
   * checkpoint it home. The log slot keeps its reserved position. */
  bool forgotten;
} ext3_txn_entry_t;

/* Appended-only chunks: readers (ext3_journal_read_staged) walk them under
 * cache_lock while the owner links new chunks, so nothing may move. */
typedef struct ext3_txn_chunk {
  struct ext3_txn_chunk *next;
  uint32_t count;
  ext3_txn_entry_t entries[EXT3_TXN_CHUNK_ENTRIES];
} ext3_txn_chunk_t;

typedef struct {
  bool active;
  bool io_failed;
  uint32_t owner_tid;
  uint32_t depth;
  uint32_t sequence;
  uint32_t start_block;
  ext2_inode_t journal_inode;
  uint8_t *desc_block_buf;
  uint8_t *commit_block_buf;
  uint8_t *super_block_buf;
  /* Write-set of the active transaction, guarded by the mount's cache_lock.
   * txn_head/txn_tail/count are written by the owner only; readers copy the
   * image of a matching block. */
  ext3_txn_chunk_t *txn_head;
  ext3_txn_chunk_t *txn_tail;
  uint32_t txn_count;
  /* Group commit: images of handles that already stopped but whose commit was
   * deferred because another writer was queued. Same locking as the running
   * write-set (cache_lock for list changes; only the lock holder mutates), and
   * newer than home but older than txn_*. Committed as one transaction by the
   * last handle of a chain, so N contended handles cost one commit, not N. */
  ext3_txn_chunk_t *closed_head;
  ext3_txn_chunk_t *closed_tail;
  uint32_t closed_count;
  uint32_t closed_handles;
  uint64_t closed_since_ms;
  uint64_t group_commits;
  uint64_t group_handles_batched;
  /* The journal inode's allocation is fixed for the lifetime of this mount.
   * Cache only mappings, never mutable journal contents. Keys are logical+1
   * so a zero-initialized slot is empty. Collisions just remap on demand. */
  uint32_t map_keys[EXT3_JOURNAL_MAP_SLOTS];
  uint64_t map_blocks[EXT3_JOURNAL_MAP_SLOTS];
  uint32_t journal_blocks;
  uint32_t journal_features_incompat;
  uint8_t journal_uuid[16];
  uint32_t blocks_in_trans;
  /* Cache flushes. Each log retire gets a number; the log area may only be
   * overwritten once a flush has covered the latest one. */
  uint64_t retire_gen, retire_flushed_gen;
  uint64_t flush_retry_ms; /* after a failed flush: none before this time */
  rawspinlock_t lock;
  /* Fair ownership handoff under lock: the finishing owner keeps `lock`
   * held and grants it to the oldest waiter through granted_tid, so a fresh
   * writer cannot acquire ahead of a queued one. */
  rawspinlock_t sched_lock;
  uint32_t granted_tid;
  wait_queue_t waiters;
  struct storage_latency perf_wait, perf_hold;
  uint64_t started_ms;
  uint64_t owner_ip;
  uint64_t metadata_submitted;
  uint64_t metadata_unchanged;
  char owner_comm[16];
  const char *phase;
} ext3_journal_state_t;

/* Metadata block cache: a demand-grown hash table with LRU eviction.  Write
 * ordering lives in a separate fixed table (bc_seq) so cached images can be
 * evicted at any time without losing the in-flight-write protection. */
#define EXT2_BC_BUCKETS 8192
#define EXT2_SEQ_BUCKETS 2048
#define EXT2_INFLIGHT_MAX_BLOCKS 32
/* Most blocks in one contiguous data write, see ext2_write_batch_blocks(). */
#define EXT2_WRITE_RUN_MAX 128u

typedef struct ext2_inflight_write {
  struct ext2_inflight_write *next;
  uint32_t owner_tid;
  uint32_t count;
  uint64_t first; /* start of a contiguous run, or 0: see blocks[] */
  uint64_t blocks[EXT2_INFLIGHT_MAX_BLOCKS];
} ext2_inflight_write_t;
/* Soft cap on cached blocks as a share of RAM; the shrinker trims below it. */
#define EXT2_BC_RAM_PERCENT 5

typedef struct ext2_bc_entry {
  uint64_t num;
  uint8_t *data;
  struct ext2_bc_entry *hnext;
  struct ext2_bc_entry *lru_prev, *lru_next;
  bool data_is_frame;
} ext2_bc_entry_t;
#define EXT2_DIRTY_BGD_MAX 64
#define EXT2_ICACHE_SLOTS 256
#define EXT4_ECACHE_SLOTS 256

typedef struct {
  uint32_t inode_num;
  bool valid;
  ext2_inode_t inode;
} ext2_icache_entry_t;

typedef struct {
  uint32_t inode_num;
  uint32_t lblock;
  uint32_t len;
  uint64_t pblock;
  bool valid;
} ext4_ecache_entry_t;

/* One directory's name index, see ext2_dir_index.c. */
#define EXT2_DINDEX_DIRS 32
typedef struct {
  struct ext2_dindex_slot *slots; /* NULL: entry unused */
  uint32_t ino;
  uint32_t capacity; /* power of two */
  uint32_t used;
  uint64_t last_used;
} ext2_dindex_t;

typedef struct ext2_mount {
  struct block_device *dev;
  ext2_superblock_t sb;
  ext2_bgd_t *bgdt;
  uint8_t *bgdt_raw;
  uint16_t bgdt_desc_size;
  uint64_t blocks_count;
  uint64_t free_blocks_count;
  uint64_t reserved_blocks_count;
  uint32_t block_size;
  uint32_t groups_count;
  uint32_t inodes_per_group;
  uint32_t inode_size;
  /* Set when a filesystem advertises read-only-compatible features this
   * driver does not implement, or was mounted read-only. All VFS writes and
   * block writes must reject. Decided before the mount is published and never
   * changed later: a journal owner that saw it change could not let go. */
  bool read_only;
  bool no_replay; /* read-only by request: never write, not even recovery */
  vfs_node_t *root_node;
  /* All bc_* fields are protected by cache_lock. */
  ext2_bc_entry_t *bc_hash[EXT2_BC_BUCKETS];
  ext2_bc_entry_t *bc_lru_head; // most recently used
  ext2_bc_entry_t *bc_lru_tail; // eviction candidate
  uint32_t bc_count;
  uint64_t bc_hits, bc_misses, bc_evictions;
  /* Misses must not install an image read across a write, even if the
   * writer's cache entry has since been evicted.  Shared by every block that
   * hashes to the bucket; a collision only causes a conservative retry. */
  struct {
    uint64_t write_seq;
    uint32_t writes_inflight;
  } bc_seq[EXT2_SEQ_BUCKETS];
  spinlock_t cache_lock;
  ext2_icache_entry_t icache[EXT2_ICACHE_SLOTS];
  spinlock_t icache_lock;
  ext4_ecache_entry_t ecache[EXT4_ECACHE_SLOTS];
  spinlock_t ecache_lock;
  /* All dindex* fields are protected by dindex_lock. */
  ext2_dindex_t dindex[EXT2_DINDEX_DIRS];
  uint64_t dindex_gen, dindex_clock;
  uint32_t dindex_bytes;
  spinlock_t dindex_lock;
  ext2_inflight_write_t *inflight_writes;
  struct ext2_mount *next;
  /* Group-descriptor table and superblock counters are mutated in memory by
   * the block/inode allocators.  The on-disk copies are only updated once per
   * journal transaction (ext2_flush_metadata, called from
   * ext3_journal_stop), not after every single allocation. */
  bool metadata_dirty;
  /* Descriptor blocks touched by allocator counters. Overflow falls back
   * to the full table; correctness never depends on this list fitting. */
  bool bgdt_all_dirty;
  uint32_t dirty_bgd_count;
  uint32_t dirty_bgd_blocks[EXT2_DIRTY_BGD_MAX];
  ext3_journal_state_t journal;
} ext2_mount_t;

int ext2_mount(struct block_device *dev, vfs_node_t *mountpoint, bool read_only);
// Commit everything still held in memory for an in-place mount.  The
// mount struct is not freed: open descriptors may still reference it.
int ext2_unmount(vfs_node_t *root);
int ext2_mount_root(struct block_device *dev);
int ext2_statfs_impl(vfs_node_t *node, struct statfs_buf *buf);
int ext2_read_block(ext2_mount_t *mnt, uint64_t block_num, void *buffer);
int ext2_read_block_clustered(ext2_mount_t *mnt, uint64_t block_num,
                              void *buffer, uint64_t lo, uint64_t hi);
bool ext2_block_is_cached(ext2_mount_t *mnt, uint64_t block_num);
void ext2_prefetch_blocks(ext2_mount_t *mnt, const uint64_t *blocks,
                          uint32_t count);
int ext2_read_block_data(ext2_mount_t *mnt, uint64_t block_num, void *buffer);
#define EXT2_NO_SEQ UINT64_MAX
int ext2_read_block_data_seq(ext2_mount_t *mnt, uint64_t block_num,
                             void *buffer, uint64_t *seq);
bool ext2_block_seq_unchanged(ext2_mount_t *mnt, uint64_t block_num,
                              uint64_t seq);
int ext2_write_block_nocache(ext2_mount_t *mnt, uint64_t block_num,
                             const void *buffer, const char **phase,
                             const char *const stages[4]);
bool ext2_bc_matches(ext2_mount_t *mnt, uint64_t num, const void *data);
int ext2_write_block(ext2_mount_t *mnt, uint64_t block_num, const void *buffer);
int ext2_read_inode(ext2_mount_t *mnt, uint32_t inode_num, ext2_inode_t *out);
uint64_t ext2_get_block_num(ext2_mount_t *mnt, ext2_inode_t *inode, uint32_t logical_block);

static inline uint64_t ext2_bgd_block_bitmap(const ext2_bgd_t *bgd) {
  return ((uint64_t)bgd->bg_block_bitmap_hi << 32) | bgd->bg_block_bitmap;
}
static inline uint64_t ext2_bgd_inode_bitmap(const ext2_bgd_t *bgd) {
  return ((uint64_t)bgd->bg_inode_bitmap_hi << 32) | bgd->bg_inode_bitmap;
}
static inline uint64_t ext2_bgd_inode_table(const ext2_bgd_t *bgd) {
  return ((uint64_t)bgd->bg_inode_table_hi << 32) | bgd->bg_inode_table;
}
static inline uint32_t ext2_bgd_free_blocks(const ext2_bgd_t *bgd) {
  return ((uint32_t)bgd->bg_free_blocks_count_hi << 16) |
         bgd->bg_free_blocks_count;
}
static inline void ext2_bgd_set_free_blocks(ext2_bgd_t *bgd, uint32_t count) {
  bgd->bg_free_blocks_count = (uint16_t)count;
  bgd->bg_free_blocks_count_hi = (uint16_t)(count >> 16);
}
static inline uint32_t ext2_bgd_free_inodes(const ext2_bgd_t *bgd) {
  return ((uint32_t)bgd->bg_free_inodes_count_hi << 16) |
         bgd->bg_free_inodes_count;
}
static inline void ext2_bgd_set_free_inodes(ext2_bgd_t *bgd, uint32_t count) {
  bgd->bg_free_inodes_count = (uint16_t)count;
  bgd->bg_free_inodes_count_hi = (uint16_t)(count >> 16);
}
static inline uint32_t ext2_bgd_used_dirs(const ext2_bgd_t *bgd) {
  return ((uint32_t)bgd->bg_used_dirs_count_hi << 16) |
         bgd->bg_used_dirs_count;
}
static inline void ext2_bgd_set_used_dirs(ext2_bgd_t *bgd, uint32_t count) {
  bgd->bg_used_dirs_count = (uint16_t)count;
  bgd->bg_used_dirs_count_hi = (uint16_t)(count >> 16);
}
static inline uint64_t ext2_sb_blocks_count(const ext2_superblock_t *sb) {
  uint64_t high = (sb->s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT)
                      ? sb->s_blocks_count_hi : 0;
  return (high << 32) | sb->s_blocks_count;
}
static inline uint64_t ext2_sb_free_blocks_count(const ext2_superblock_t *sb) {
  uint64_t high = (sb->s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT)
                      ? sb->s_free_blocks_count_hi : 0;
  return (high << 32) | sb->s_free_blocks_count;
}
static inline uint64_t ext2_sb_reserved_blocks_count(const ext2_superblock_t *sb) {
  uint64_t high = (sb->s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT)
                      ? sb->s_r_blocks_count_hi : 0;
  return (high << 32) | sb->s_r_blocks_count;
}
static inline void ext2_sb_set_blocks_count(ext2_superblock_t *sb,
                                            uint64_t count) {
  sb->s_blocks_count = (uint32_t)count;
  if (sb->s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT)
    sb->s_blocks_count_hi = (uint32_t)(count >> 32);
}
static inline void ext2_sb_set_free_blocks_count(ext2_superblock_t *sb,
                                                 uint64_t count) {
  sb->s_free_blocks_count = (uint32_t)count;
  if (sb->s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT)
    sb->s_free_blocks_count_hi = (uint32_t)(count >> 32);
}
static inline void ext2_sb_set_reserved_blocks_count(ext2_superblock_t *sb,
                                                     uint64_t count) {
  sb->s_r_blocks_count = (uint32_t)count;
  if (sb->s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT)
    sb->s_r_blocks_count_hi = (uint32_t)(count >> 32);
}
size_t ext2_buffer_cache_total_kb(void);
size_t ext2_buffer_cache_shrink(size_t max_buffers);
void ext2_register_mount(ext2_mount_t *mnt);

#endif
