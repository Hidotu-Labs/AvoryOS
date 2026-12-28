/* Shared by ext3.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXT3_EXT3_INTERNAL_H
#define SRC_FS_EXT3_EXT3_INTERNAL_H

#include <ascension/fs/ext3/ext3.h>
#include <ascension/fs/ext4/ext4.h>
#include "drivers/storage/block.h"
#include "hal/hal.h"
#include "fs/ext2/ext2_internal.h"
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/sched/sched.h>
#include <ascension/mm/heap.h>
#include "apic/lapic_timer.h"
#include "lock/lockdiag.h"
#include <stdbool.h>
#define EXT3_IDLE_MAX_AGE_MS 1000u

enum ext3_defer_kind { EXT3_DEFER_NONE, EXT3_DEFER_WAITERS, EXT3_DEFER_IDLE };

extern ext2_mount_t *ext2_active_mounts;
static void ext3_discard_write_set(ext2_mount_t *mnt,
                                   ext3_journal_state_t *trans);

int ext3_flush_device(ext2_mount_t *mnt);
uint32_t ext3_tag_flags(const ext2_mount_t *mnt, const uint8_t *tag);
bool ext3_descriptor_tag_count_for_log(
    ext2_mount_t *mnt, const uint8_t *desc, uint32_t block_size,
    uint32_t tagcap, ext2_inode_t *j_inode, uint32_t log_pos,
    uint32_t journal_blocks, uint32_t sequence, uint8_t *probe_buf,
    uint32_t *out_count, uint32_t *out_payload_count,
    bool *out_include_uuids);
void ext3_discard_list(ext2_mount_t *mnt, ext3_txn_chunk_t **head,
                              ext3_txn_chunk_t **tail, uint32_t *count);
void ext3_grant_next(ext3_journal_state_t *trans);
int ext3_journal_start(ext2_mount_t *mnt);
extern volatile int ext3_flusher_up;
enum ext3_defer_kind ext3_should_defer(ext2_mount_t *mnt,
                                              ext3_journal_state_t *trans);
int ext3_merge_running(ext2_mount_t *mnt, ext3_journal_state_t *trans);

/* Moves the running handle's images into the closed set, keeping only the
 * newest image per block and assigning journal positions in closed order.
 * Returns -1 on failure; the running set is left for the caller to discard. */
int ext3_commit_closed(ext2_mount_t *mnt, ext3_journal_state_t *trans);
int ext3_journal_stop(ext2_mount_t *mnt);
void ext3_flusher_worker(void);
int ext3_recover_journal(ext2_mount_t *mnt, jbd_superblock_t *jsb,
                                ext2_inode_t *j_inode);

static inline ext3_journal_state_t *ext3_journal_state(ext2_mount_t *mnt) {
  return &mnt->journal;
}

/* Every ext mount since boot, newest first. Mounts are only ever added, and
 * only once they have succeeded, and are never freed: the list can be walked
 * without a lock, also by code that sleeps on each entry. */
static inline ext2_mount_t *ext3_first_mount(void) {
  return __atomic_load_n(&ext2_active_mounts, __ATOMIC_ACQUIRE);
}

static inline bool ext3_has_journal(const ext2_mount_t *mnt) {
  return (mnt->sb.s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) != 0;
}

static inline size_t ext3_tag_size(const ext2_mount_t *mnt) {
  return (mnt->journal.journal_features_incompat &
          JBD_FEATURE_INCOMPAT_64BIT)
             ? sizeof(jbd_block_tag_t)
             : sizeof(jbd_block_tag_legacy_t);
}

static inline uint32_t ext3_tag_capacity(const ext2_mount_t *mnt) {
  size_t tag_size = ext3_tag_size(mnt);
  /* The first tag in each descriptor carries a UUID; subsequent tags use
   * SAME_UUID and omit it. Reserve that first-tag space when sizing. */
  if (mnt->block_size <= sizeof(jbd_header_t) + tag_size + 16)
    return 0;
  return (mnt->block_size - sizeof(jbd_header_t) - 16) / tag_size;
}

/* Drops only the running handle's images; closed (already stopped) handles
 * keep theirs, so aborting one writer never loses another's committed work. */
static inline void ext3_discard_write_set(ext2_mount_t *mnt,
                                   ext3_journal_state_t *trans) {
  ext3_discard_list(mnt, &trans->txn_head, &trans->txn_tail, &trans->txn_count);
}

static inline bool ext3_has_waiters(ext3_journal_state_t *trans) {
  /* A hint: a stale or dying entry only costs one extra drain, see stop(). */
  return __atomic_load_n(&trans->waiters.head, __ATOMIC_RELAXED) != NULL;
}

#endif
