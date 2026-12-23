#ifndef FS_EXT3_H
#define FS_EXT3_H

#include <ascension/fs/ext2/ext2.h>
#include <stdint.h>

#define EXT3_FEATURE_COMPAT_HAS_JOURNAL 0x0004
#define EXT3_JOURNAL_MAGIC_NUMBER 0xc03b3998u

#define JBD_DESCRIPTOR_BLOCK 1
#define JBD_COMMIT_BLOCK 2
#define JBD_SUPERBLOCK_V1 3
#define JBD_SUPERBLOCK_V2 4
#define JBD_REVOKE_BLOCK 5

#define JBD_FLAG_ESCAPE 1
#define JBD_FLAG_SAME_UUID 2
#define JBD_FLAG_DELETED 4
#define JBD_FLAG_LAST_TAG 8

#define JBD_FEATURE_INCOMPAT_REVOKE  0x00000001u
#define JBD_FEATURE_INCOMPAT_64BIT   0x00000002u
#define JBD_FEATURE_INCOMPAT_CSUM_V2 0x00000008u
#define JBD_FEATURE_INCOMPAT_CSUM_V3 0x00000010u

typedef struct {
  uint32_t h_magic;
  uint32_t h_blocktype;
  uint32_t h_sequence;
} __attribute__((packed)) jbd_header_t;

typedef struct {
  uint32_t t_blocknr;
  uint16_t t_checksum;
  uint16_t t_flags;
  uint32_t t_blocknr_high;
} __attribute__((packed)) jbd_block_tag_t;

typedef struct {
  uint32_t t_blocknr;
  uint16_t t_checksum;
  uint16_t t_flags;
} __attribute__((packed)) jbd_block_tag_legacy_t;

typedef struct {
  jbd_header_t s_header;
} __attribute__((packed)) jbd_descriptor_block_t;

typedef struct {
  jbd_header_t s_header;
  uint32_t s_blocksize;
  uint32_t s_maxlen;
  uint32_t s_first;
  uint32_t s_sequence;
  uint32_t s_start;
  uint32_t s_errno;
  uint32_t s_feature_compat;
  uint32_t s_feature_incompat;
  uint32_t s_feature_ro_compat;
  uint8_t s_uuid[16];
  uint32_t s_nr_users;
  uint32_t s_dynsuper;
  uint32_t s_max_transaction;
  uint32_t s_max_trans_data;
  uint8_t s_padding[44];
  uint8_t s_users[16 * 48];
} __attribute__((packed)) jbd_superblock_t;

int ext3_init_journal(ext2_mount_t *mnt);

/* Abort any journal transaction owned by a dead thread and wake its waiters.
 * Called from the thread reaper, the one place every dead thread passes
 * through while off-CPU. Without this, SIGKILLing a process group while a
 * member holds a journal transaction wedges the mount forever: waiters loop
 * on try_acquire with 5 s warnings and even SIGKILL cannot free them. */
void ext3_journal_release_owner(uint32_t tid);

bool ext3_perf_snapshot(unsigned index, struct block_device **dev,
                         struct storage_latency *wait,
                         struct storage_latency *hold);

int ext3_journal_start(ext2_mount_t *mnt);
int ext3_journal_stop(ext2_mount_t *mnt);
/* Commit every deferred (idle group-commit) handle now: fsync/sync. */
void ext3_journal_commit_all(void);
/* The same for one mount, allocator counters included: unmount. */
int ext3_commit_mount(ext2_mount_t *mnt);
/* Second half of fsync/sync, after ext3_journal_commit_all(): flush the
 * device's volatile write cache. 0 or -EIO; nodes of other filesystems and
 * read-only mounts are 0. May sleep; call without the journal or a lock. */
int ext3_sync_node(const vfs_node_t *node);
void ext3_sync_all(void);
int ext3_journal_block(ext2_mount_t *mnt, uint64_t block_nr, const void *data);
/* Freed block: drop its staged metadata images (caller owns the journal). */
void ext3_journal_forget(ext2_mount_t *mnt, uint64_t block_nr);

/* True when the active journal transaction holds a newer full-block image of
 * this filesystem block. Called by ext2_read_block before the home cache and
 * device so read-modify-write sequences see staged metadata. */
bool ext3_journal_read_staged(ext2_mount_t *mnt, uint64_t block_nr,
                              void *buffer);

#endif
