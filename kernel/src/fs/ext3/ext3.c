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

static int ext3_recover_journal(ext2_mount_t *mnt, jbd_superblock_t *jsb,
                                ext2_inode_t *j_inode);

static ext3_journal_state_t *ext3_journal_state(ext2_mount_t *mnt) {
  return &mnt->journal;
}

/*
 * Cache flushes.
 *
 * A disk with a volatile write cache may persist completed writes in any
 * order, so the commit sequence needs a flush wherever one step must be on
 * the medium before the next. The rules that keep a flush from ever hanging
 * the machine, since the committer holds up every other writer:
 *
 *  - Never from a context that cannot sleep. AHCI has to drain all queued
 *    commands first, and their owners may need this very CPU to finish.
 *  - A failed flush does not fail the commit: dropping the staged metadata
 *    would lose more than the missing ordering can. It is reported.
 *  - After a failure no flush is tried for a while. A sick disk can take the
 *    full command timeout per flush, and a commit issues several.
 */
#define EXT3_FLUSH_RETRY_MS 60000u

static int ext3_flush_device(ext2_mount_t *mnt) {
  ext3_journal_state_t *trans = &mnt->journal;
  struct thread *self = sched_get_current();
  if (block_device_gone(mnt->dev))
    return -1;
  if (!self || self->is_idle || !hal_irq_enabled()) {
    static bool warned;
    if (!__atomic_exchange_n(&warned, true, __ATOMIC_RELAXED))
      kprintf("[JBD2] %s: commit in a context that cannot sleep, "
              "cache flush skipped\n", mnt->dev->name);
    return -1;
  }
  if (lapic_timer_get_ms() <
      __atomic_load_n(&trans->flush_retry_ms, __ATOMIC_RELAXED))
    return -1;

  uint64_t retired = __atomic_load_n(&trans->retire_gen, __ATOMIC_ACQUIRE);
  int rc = block_flush(mnt->dev);
  if (rc != 0) {
    __atomic_store_n(&trans->flush_retry_ms,
                     lapic_timer_get_ms() + EXT3_FLUSH_RETRY_MS,
                     __ATOMIC_RELAXED);
    kprintf("[JBD2] %s: cache flush failed rc=%d, next try in %u s; a power "
            "cut until then can lose data\n",
            mnt->dev->name, rc, EXT3_FLUSH_RETRY_MS / 1000);
    return -1;
  }
  uint64_t seen = __atomic_load_n(&trans->retire_flushed_gen, __ATOMIC_RELAXED);
  while (seen < retired &&
         !__atomic_compare_exchange_n(&trans->retire_flushed_gen, &seen,
                                      retired, false, __ATOMIC_ACQ_REL,
                                      __ATOMIC_RELAXED))
    ;
  return 0;
}

extern ext2_mount_t *ext2_active_mounts;

/* Every ext mount since boot, newest first. Mounts are only ever added, and
 * only once they have succeeded, and are never freed: the list can be walked
 * without a lock, also by code that sleeps on each entry. */
static ext2_mount_t *ext3_first_mount(void) {
  return __atomic_load_n(&ext2_active_mounts, __ATOMIC_ACQUIRE);
}

static bool ext3_has_journal(const ext2_mount_t *mnt) {
  return (mnt->sb.s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) != 0;
}

static uint64_t g_journal_last_stall_report_ms;

/* Capture transient stalls while they still exist. Several writers can warn
 * about one owner; cap full reports to one per 30 s across every mount. No
 * journal/cache/wait-queue lock may be held by this caller. */
static void ext3_report_stall(ext2_mount_t *mnt, uint32_t waiter) {
  const ext3_journal_state_t *trans = &mnt->journal;
  uint64_t now = lapic_timer_get_ms();
  uint64_t previous = __atomic_load_n(&g_journal_last_stall_report_ms,
                                     __ATOMIC_RELAXED);
  if ((previous && (now <= previous || now - previous < 30000)) ||
      !__atomic_compare_exchange_n(&g_journal_last_stall_report_ms, &previous,
                                   now, false, __ATOMIC_RELAXED,
                                   __ATOMIC_RELAXED))
    return;
  /* The overlay is often the only output on real hardware (no serial), so
   * put the owner in the reason line itself. */
  static char reason[192];
  snprintf(reason, sizeof(reason),
           "JBD2 wait >5s: dev=%s waiter=%u owner=%u '%s' phase=%s depth=%u "
           "blocks=%u ip=%llx",
           mnt->dev ? mnt->dev->name : "?", waiter, trans->owner_tid, trans->owner_comm,
           trans->phase ? trans->phase : "?", trans->depth,
           trans->blocks_in_trans, (unsigned long long)trans->owner_ip);
  lockdiag_dump_all(reason);
}

/* Cumulative independent atomic samples: no journal lock or I/O on read. */
bool ext3_perf_snapshot(unsigned index, struct block_device **dev,
                         struct storage_latency *wait,
                         struct storage_latency *hold) {
  ext2_mount_t *mnt = ext3_first_mount();
  while (mnt && (!ext3_has_journal(mnt) || index-- > 0))
    mnt = mnt->next;
  if (!mnt) return false;
  *dev = mnt->dev;
  storage_latency_snapshot(&mnt->journal.perf_wait, wait);
  storage_latency_snapshot(&mnt->journal.perf_hold, hold);
  return true;
}

static void ext3_grant_next(ext3_journal_state_t *trans);
static void ext3_forward_grant(ext2_mount_t *mnt, ext3_journal_state_t *trans);
static ext3_txn_entry_t *ext3_find_closed(ext3_journal_state_t *trans,
                                          uint64_t block);
static void ext3_discard_write_set(ext2_mount_t *mnt,
                                   ext3_journal_state_t *trans);

/* Abort a transaction whose owner will never finish it, or hand off a grant
 * whose receiver died before consuming it. Staged images are discarded; the
 * filesystem stays consistent and live waiters proceed. */
void ext3_journal_release_owner(uint32_t tid) {
  if (!tid)
    return;
  for (ext2_mount_t *mnt = ext3_first_mount(); mnt; mnt = mnt->next) {
    if (!ext3_has_journal(mnt))
      continue;
    ext3_journal_state_t *trans = &mnt->journal;
    if (!__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&trans->owner_tid, __ATOMIC_RELAXED) != tid)
      continue;

    /* The previous owner finished and handed the still-held lock to this
     * thread, which died before its ext3_journal_start() consumed the grant.
     * Nothing was staged; pass ownership on. */
    hal_irq_state_t irq_flags = hal_irq_save();
    rawspinlock_acquire(&trans->sched_lock);
    bool pending_grant = trans->granted_tid == tid;
    if (pending_grant)
      trans->granted_tid = 0;
    rawspinlock_release(&trans->sched_lock);
    hal_irq_restore(irq_flags);
    if (pending_grant) {
      kprintf("[JBD2] granted owner tid=%u died before starting, handing off\n",
            tid);
      ext3_grant_next(trans);
      continue;
    }

    /* Owner recorded but lock free means it finished concurrently; take and
     * return avoids stealing a new owner's lock. */
    if (rawspinlock_try_acquire(&trans->lock)) {
      rawspinlock_release(&trans->lock);
      continue;
    }
    kprintf("[JBD2] owner tid=%u died holding the transaction, aborting "
          "(depth=%u blocks=%u phase=%s)\n",
          tid, trans->depth, trans->blocks_in_trans,
          trans->phase ? trans->phase : "unknown");
    storage_latency_record(&trans->perf_hold,
        lapic_timer_get_ms() - trans->started_ms, true);
    ext3_discard_write_set(mnt, trans);
    trans->phase = "aborted-owner-died";
    trans->depth = 0;
    trans->blocks_in_trans = 0;
    trans->io_failed = true;
    ext3_grant_next(trans);
  }
}

/* Called only with the transaction lock held. Recovery uses uncached
 * mappings; normal transactions never change the journal inode itself. */
static uint64_t ext3_journal_phys(ext2_mount_t *mnt, uint32_t logical) {
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  if (trans->journal_blocks && logical >= trans->journal_blocks)
    return 0;
  uint32_t slot = logical % EXT3_JOURNAL_MAP_SLOTS;
  if (trans->map_keys[slot] == logical + 1)
    return trans->map_blocks[slot];
  uint64_t phys = ext2_get_block_num(mnt, &trans->journal_inode, logical);
  if (!phys || phys >= mnt->blocks_count)
    return 0;
  trans->map_blocks[slot] = phys;
  trans->map_keys[slot] = logical + 1;
  return phys;
}

static size_t ext3_tag_size(const ext2_mount_t *mnt) {
  return (mnt->journal.journal_features_incompat &
          JBD_FEATURE_INCOMPAT_64BIT)
             ? sizeof(jbd_block_tag_t)
             : sizeof(jbd_block_tag_legacy_t);
}

static uint32_t ext3_tag_capacity(const ext2_mount_t *mnt) {
  size_t tag_size = ext3_tag_size(mnt);
  /* The first tag in each descriptor carries a UUID; subsequent tags use
   * SAME_UUID and omit it. Reserve that first-tag space when sizing. */
  if (mnt->block_size <= sizeof(jbd_header_t) + tag_size + 16)
    return 0;
  return (mnt->block_size - sizeof(jbd_header_t) - 16) / tag_size;
}

static uint32_t ext3_tag_flags(const ext2_mount_t *mnt, const uint8_t *tag) {
  if (mnt->journal.journal_features_incompat & JBD_FEATURE_INCOMPAT_64BIT) {
    const jbd_block_tag_t *v2 = (const jbd_block_tag_t *)tag;
    return __builtin_bswap16(v2->t_flags);
  }
  const jbd_block_tag_legacy_t *legacy =
      (const jbd_block_tag_legacy_t *)tag;
  return __builtin_bswap16(legacy->t_flags);
}

static uint64_t ext3_tag_block(const ext2_mount_t *mnt, const uint8_t *tag) {
  if (mnt->journal.journal_features_incompat & JBD_FEATURE_INCOMPAT_64BIT) {
    const jbd_block_tag_t *v2 = (const jbd_block_tag_t *)tag;
    return ((uint64_t)__builtin_bswap32(v2->t_blocknr_high) << 32) |
           __builtin_bswap32(v2->t_blocknr);
  }
  const jbd_block_tag_legacy_t *legacy =
      (const jbd_block_tag_legacy_t *)tag;
  return __builtin_bswap32(legacy->t_blocknr);
}

static bool ext3_descriptor_tag_count(const ext2_mount_t *mnt,
                                      const uint8_t *desc,
                                      uint32_t block_size, uint32_t tagcap,
                                      bool include_uuids,
                                      uint32_t *out_count,
                                      uint32_t *out_payload_count) {
  size_t tag_size = ext3_tag_size(mnt);
  size_t offset = sizeof(jbd_header_t);
  uint32_t count = 0;
  uint32_t payload_count = 0;
  while (count < tagcap && offset + tag_size <= block_size) {
    uint32_t flags = ext3_tag_flags(mnt, desc + offset);
    count++;
    if (!(flags & JBD_FLAG_DELETED))
      payload_count++;
    offset += tag_size;
    if (include_uuids && !(flags & JBD_FLAG_SAME_UUID))
      offset += 16;
    if (offset > block_size)
      return false;
    if (flags & JBD_FLAG_LAST_TAG) {
      *out_count = count;
      *out_payload_count = payload_count;
      return count != 0;
    }
  }
  return false;
}

static bool ext3_descriptor_tag_count_for_log(
    ext2_mount_t *mnt, const uint8_t *desc, uint32_t block_size,
    uint32_t tagcap, ext2_inode_t *j_inode, uint32_t log_pos,
    uint32_t journal_blocks, uint32_t sequence, uint8_t *probe_buf,
    uint32_t *out_count, uint32_t *out_payload_count,
    bool *out_include_uuids) {
  uint32_t candidates[2];
  uint32_t payload_candidates[2];
  bool valid[2];
  valid[0] = ext3_descriptor_tag_count(mnt, desc, block_size, tagcap, true,
                                       &candidates[0],
                                       &payload_candidates[0]);
  valid[1] = ext3_descriptor_tag_count(mnt, desc, block_size, tagcap, false,
                                       &candidates[1],
                                       &payload_candidates[1]);
  for (uint32_t candidate = 0; candidate < 2; candidate++) {
    if (!valid[candidate] ||
        payload_candidates[candidate] + 1 > journal_blocks - log_pos)
      continue;
    uint32_t next_pos = log_pos + 1 + payload_candidates[candidate];
    if (next_pos >= journal_blocks)
      continue;
    uint64_t next_phys = ext2_get_block_num(mnt, j_inode, next_pos);
    if (!next_phys || ext2_read_block(mnt, next_phys, probe_buf) != 0)
      continue;
    jbd_header_t *next = (jbd_header_t *)probe_buf;
    uint32_t next_type = __builtin_bswap32(next->h_blocktype);
    if (__builtin_bswap32(next->h_magic) == EXT3_JOURNAL_MAGIC_NUMBER &&
        __builtin_bswap32(next->h_sequence) == sequence &&
        (next_type == JBD_DESCRIPTOR_BLOCK ||
         next_type == JBD_REVOKE_BLOCK || next_type == JBD_COMMIT_BLOCK)) {
      *out_count = candidates[candidate];
      *out_payload_count = payload_candidates[candidate];
      if (out_include_uuids)
        *out_include_uuids = candidate == 0;
      return true;
    }
  }
  return false;
}

/* Logical journal position of the descriptor block that carries write-set
 * entry `index`. Descriptors are interleaved before the payloads they
 * describe: [desc0][payloads0][desc1][payloads1]... */
static uint32_t ext3_desc_pos(uint32_t index, uint32_t tagcap) {
  return 1 + (index / tagcap) * (tagcap + 1);
}

/* Logical journal position of the payload copy of entry `index`. */
static uint32_t ext3_payload_pos(uint32_t index, uint32_t tagcap) {
  return 2 + index + index / tagcap;
}

/* Consume a pending ownership grant for this tid. The grant keeps the
 * transaction lock held and `active` true across the handoff.
 *
 * sched_lock is a raw spinlock that ext3_grant_next() and the waiter recheck
 * take with IRQs masked, so every holder must mask them too: a holder
 * preempted on this CPU could otherwise never run again while the next
 * thread here spins on the lock with IRQs off (seen as a hung CPU in mkdir
 * right after a writer process exited). */
static bool ext3_take_grant(ext3_journal_state_t *trans, uint32_t tid) {
  if (!tid)
    return false;
  if (__atomic_load_n(&trans->granted_tid, __ATOMIC_ACQUIRE) != tid)
    return false;
  hal_irq_state_t irq_flags = hal_irq_save();
  rawspinlock_acquire(&trans->sched_lock);
  bool mine = trans->granted_tid == tid;
  if (mine)
    trans->granted_tid = 0;
  rawspinlock_release(&trans->sched_lock);
  hal_irq_restore(irq_flags);
  return mine;
}

static void ext3_discard_list(ext2_mount_t *mnt, ext3_txn_chunk_t **head,
                              ext3_txn_chunk_t **tail, uint32_t *count) {
  spinlock_acquire(&mnt->cache_lock);
  ext3_txn_chunk_t *chunk = *head;
  *head = NULL;
  *tail = NULL;
  *count = 0;
  spinlock_release(&mnt->cache_lock);

  while (chunk) {
    ext3_txn_chunk_t *next = chunk->next;
    for (uint32_t i = 0; i < chunk->count; i++)
      kfree(chunk->entries[i].image);
    kfree(chunk);
    chunk = next;
  }
}

/* Drops only the running handle's images; closed (already stopped) handles
 * keep theirs, so aborting one writer never loses another's committed work. */
static void ext3_discard_write_set(ext2_mount_t *mnt,
                                   ext3_journal_state_t *trans) {
  ext3_discard_list(mnt, &trans->txn_head, &trans->txn_tail, &trans->txn_count);
}

static void ext3_publish_grant(struct thread *next, void *arg) {
  ext3_journal_state_t *trans = arg;
  trans->started_ms = lapic_timer_get_ms();
  trans->owner_ip = 0; /* The recipient has not entered an operation yet. */
  memcpy(trans->owner_comm, next->comm, sizeof(trans->owner_comm));
  trans->owner_comm[sizeof(trans->owner_comm) - 1] = 0;
  trans->phase = "handoff";
  __atomic_store_n(&trans->owner_tid, next->tid, __ATOMIC_RELAXED);
  __atomic_store_n(&trans->granted_tid, next->tid, __ATOMIC_RELEASE);
}

/* Called with trans->lock held. Ownership moves to the oldest waiter; the
 * lock stays continuously held so a fresh writer cannot barge in. With no
 * waiters the transaction goes idle and the lock is released. */
static void ext3_grant_next(ext3_journal_state_t *trans) {
  /* Serialize selection as well as publication with an interrupted waiter's
   * grant check. Once it removes its entry and takes sched_lock, no grant
   * selected before that removal may still be waiting to be published. */
  hal_irq_state_t irq_flags = hal_irq_save();
  rawspinlock_acquire(&trans->sched_lock);
  if (!wait_queue_handoff(&trans->waiters, ext3_publish_grant, trans)) {
    __atomic_store_n(&trans->owner_tid, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&trans->active, false, __ATOMIC_RELEASE);
    trans->phase = "idle";
    rawspinlock_release(&trans->lock);
  }
  rawspinlock_release(&trans->sched_lock);
  hal_irq_restore(irq_flags);
}

static int ext3_finish_transaction(ext2_mount_t *mnt,
                                   ext3_journal_state_t *trans, int result) {
  storage_latency_record(&trans->perf_hold,
      lapic_timer_get_ms() - trans->started_ms, result != 0);
  ext3_discard_write_set(mnt, trans);
  /* Do not leave a finished transaction reserved while this CPU schedules
   * something else before the successor is selected and woken. Allocation
   * cleanup above stays outside this short IRQ-masked handoff. */
  hal_irq_state_t irq_flags = hal_irq_save();
  trans->depth = 0;
  trans->blocks_in_trans = 0;
  trans->phase = "handoff-pending";
  ext3_grant_next(trans);
  hal_irq_restore(irq_flags);
  sched_critical_exit();
  return result;
}

int ext3_init_journal(ext2_mount_t *mnt) {
  if (!mnt)
    return -1;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  rawspinlock_init(&trans->lock);
  wait_queue_init(&trans->waiters);
  memset(&trans->perf_wait, 0, sizeof(trans->perf_wait));
  memset(&trans->perf_hold, 0, sizeof(trans->perf_hold));
  trans->started_ms = trans->owner_ip = 0;
  trans->metadata_submitted = trans->metadata_unchanged = 0;
  trans->owner_comm[0] = 0;
  trans->phase = "idle";
  trans->active = false;
  trans->owner_tid = 0;
  trans->depth = 0;
  trans->io_failed = false;
  trans->journal_blocks = 0;
  trans->journal_features_incompat = 0;
  trans->txn_head = trans->txn_tail = NULL;
  trans->txn_count = 0;
  trans->closed_head = trans->closed_tail = NULL;
  trans->closed_count = trans->closed_handles = 0;
  trans->closed_since_ms = 0;
  trans->group_commits = trans->group_handles_batched = 0;
  rawspinlock_init(&trans->sched_lock);
  trans->granted_tid = 0;
  memset(trans->map_keys, 0, sizeof(trans->map_keys));
  if (!(mnt->sb.s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL)) {
    return 0;
  }

  uint32_t journal_ino = mnt->sb.s_journal_inum;
  if (journal_ino == 0) {
    kprintf("%s", ("[EXT3] Journal feature enabled but journal inode is 0\n"));
    return -1;
  }

  if (ext2_read_inode(mnt, journal_ino, &trans->journal_inode) != 0) {
    kprintf("%s", ("[EXT3] Failed to read journal inode\n"));
    return -1;
  }

  uint64_t disk_block =
      ext2_get_block_num(mnt, &trans->journal_inode, 0);
  if (!disk_block) {
    kprintf("%s", ("[EXT3] Journal inode has no blocks\n"));
    return -1;
  }

  uint8_t *buf = kmalloc(mnt->block_size);
  if (!buf) {
    kprintf("%s", ("[EXT3] Out of memory for journal read\n"));
    return -1;
  }

  if (ext2_read_block(mnt, disk_block, buf) != 0) {
    kprintf("%s", ("[EXT3] Failed to read journal block\n"));
    kfree(buf);
    return -1;
  }

  jbd_superblock_t *jsb = (jbd_superblock_t *)buf;

  uint32_t magic = __builtin_bswap32(jsb->s_header.h_magic);
  uint32_t type = __builtin_bswap32(jsb->s_header.h_blocktype);
  uint32_t block_size = __builtin_bswap32(jsb->s_blocksize);
  uint32_t incompat = __builtin_bswap32(jsb->s_feature_incompat);
  uint32_t start = __builtin_bswap32(jsb->s_start);
  uint32_t supported_journal_incompat =
      JBD_FEATURE_INCOMPAT_REVOKE | JBD_FEATURE_INCOMPAT_64BIT;
  if (mnt->read_only && start == 0) {
    supported_journal_incompat |=
        JBD_FEATURE_INCOMPAT_CSUM_V2 | JBD_FEATURE_INCOMPAT_CSUM_V3;
  }
  if (mnt->no_replay) {
    /* Nothing uses the journal on this mount, so its format does not matter
     * either. Refusing instead would lock the user out of a disk they are
     * trying to rescue. */
    if (magic == EXT3_JOURNAL_MAGIC_NUMBER && start != 0)
      kprintf("[EXT3] %s: read-only mount leaves a dirty journal unreplayed; "
              "the newest changes may be missing\n", mnt->dev->name);
    kfree(buf);
    return 0;
  }
  if (magic != EXT3_JOURNAL_MAGIC_NUMBER ||
      (type != JBD_SUPERBLOCK_V1 && type != JBD_SUPERBLOCK_V2) ||
      block_size != mnt->block_size ||
      (incompat & ~supported_journal_incompat) != 0 ||
      (mnt->blocks_count > UINT32_MAX &&
       !(incompat & JBD_FEATURE_INCOMPAT_64BIT))) {
    kprintf("%s", ("[JBD2] Unsupported journal format.\n"));
    kfree(buf);
    return -1;
  }

  trans->journal_features_incompat = incompat;
  memcpy(trans->journal_uuid, jsb->s_uuid, sizeof(trans->journal_uuid));
  trans->sequence = __builtin_bswap32(jsb->s_sequence);
  trans->journal_blocks = __builtin_bswap32(jsb->s_maxlen);

  kprintf("%s", ("[JBD2] Found valid journal.\n"));
  kprintf("%s", ("       Sequence:  "));
  kprintf("%llu", (unsigned long long)(trans->sequence));
  kprintf("%s", ("\n"));
  kprintf("%s", ("       Start:     "));
  kprintf("%llu", (unsigned long long)(start));
  kprintf("%s", ("\n"));

  if (start != 0) {
    kprintf("%s", ("[EXT3] Journal requires recovery!\n"));
    if (mnt->read_only) {
      kprintf("%s", ("[EXT3] Read-only mount cannot replay a dirty journal.\n"));
      kfree(buf);
      return -1;
    }
    if (ext3_recover_journal(mnt, jsb, &trans->journal_inode) != 0) {
      kprintf("%s", ("[EXT3] Journal recovery failed; refusing mount.\n"));
      kfree(buf);
      return -1;
    }
    /* The replayed blocks must be on the medium before the log that could
     * replay them again is retired. Flushed directly: at boot this may run
     * before threads can sleep, and nothing else uses the mount yet. */
    if (block_flush(mnt->dev) != 0)
      kprintf("[JBD2] %s: cache flush after recovery failed\n",
              mnt->dev->name);
    trans->sequence++;
    jsb->s_sequence = __builtin_bswap32(trans->sequence);
    jsb->s_start = 0;
    if (ext2_write_block(mnt, disk_block, buf) != 0) {
      kprintf("%s", ("[EXT3] Failed to retire recovered journal.\n"));
      kfree(buf);
      return -1;
    }
    __atomic_add_fetch(&trans->retire_gen, 1, __ATOMIC_RELEASE);
    if (ext2_reload_metadata(mnt) != 0) {
      kprintf("%s", ("[EXT3] Recovered superblock or group table is unusable.\n"));
      kfree(buf);
      return -1;
    }
  } else {
    kprintf("%s", ("[EXT3] Journal is clean.\n"));
  }

  kfree(buf);
  return 0;
}

int ext3_journal_start(ext2_mount_t *mnt) {
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  if (!(mnt->sb.s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL))
    return 0;

  struct thread *current = sched_get_current();
  uint32_t tid = current ? current->tid : 0;
  if (__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) &&
      __atomic_load_n(&trans->owner_tid, __ATOMIC_RELAXED) == tid) {
    trans->depth++;
    return 0;
  }

  /* Protect acquisition too: FIFO handoff reserves the mount for a woken
   * waiter before it resumes to consume the grant. A low-priority recipient
   * must not strand that reservation behind unrelated foreground work. */
  sched_critical_enter();

  /*
   * Only one thread may own the transaction at a time; it holds ownership
   * from this call until the matching stop().  Waiters queue in arrival
   * order and the finishing owner hands the (still held) lock to the oldest
   * one, so a stream of fresh short transactions cannot starve a blocked
   * writer the way a free-for-all try-acquire could.
   */
  uint64_t wait_start = lapic_timer_get_ms();
  bool warned = false;
  wait_queue_entry_t entry = {.thread = current};

  for (;;) {
    if (ext3_take_grant(trans, tid))
      break;
    if (!__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) &&
        rawspinlock_try_acquire(&trans->lock))
      break;

    if (!warned && lapic_timer_get_ms() - wait_start >= 5000) {
      kprintf("[JBD2] transaction wait tid=%u owner=%u comm='%s' active=%u "
            "depth=%u blocks=%u hold_ms=%llu phase=%s owner_ip=%llx "
            "submitted=%llu unchanged=%llu granted=%u\n",
            tid, trans->owner_tid, trans->owner_comm, trans->active,
            trans->depth, trans->blocks_in_trans,
            (unsigned long long)(lapic_timer_get_ms() - trans->started_ms),
            trans->phase ? trans->phase : "unknown",
            (unsigned long long)trans->owner_ip,
            (unsigned long long)trans->metadata_submitted,
            (unsigned long long)trans->metadata_unchanged,
            __atomic_load_n(&trans->granted_tid, __ATOMIC_ACQUIRE));
      warned = true;
      ext3_report_stall(mnt, tid);
    }
    if (!current || current->is_idle || !hal_irq_enabled()) {
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
      if (hal_irq_enabled())
        sched_yield(); /* early boot or idle-thread teardown must never set THREAD_BLOCKED */
      continue;
    }
    /* Publish blocked state before registering, then recheck the grant and
     * the lock. An unlock before registration is caught by the recheck; a
     * handoff after it wakes this entry. */
    hal_irq_state_t irq_flags = hal_irq_save();
    current->wakeup_ticks = lapic_timer_get_ticks() + 5000;
    current->state = THREAD_BLOCKED;
    wait_queue_add_tail(&trans->waiters, &entry);
    bool acquired = ext3_take_grant(trans, tid) ||
                    (!__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) &&
                     rawspinlock_try_acquire(&trans->lock));
    if (acquired) {
      current->wakeup_ticks = 0;
      current->state = THREAD_RUNNING;
    }
    hal_irq_restore(irq_flags);
    if (!acquired) {
      /* The old owner can decide to release with an empty queue in the window
       * between our registration and this recheck; nobody would ever grant us
       * then.  Never park while active is false: retry instead, the lock is
       * released momentarily. */
      if (!__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE)) {
        current->wakeup_ticks = 0;
        current->state = THREAD_RUNNING;
        wait_queue_remove(&trans->waiters, &entry);
        sched_yield();
        continue;
      }
      sched_yield();
    }
    current->wakeup_ticks = 0;
    current->state = THREAD_RUNNING;
    wait_queue_remove(&trans->waiters, &entry);
    if (acquired)
      break;
    /* A SIGKILLed waiter must die even while the journal is wedged (e.g.
     * owner died before the reaper reclaims it). Otherwise kill -9 loops
     * forever on the 5 s safety wake and shutdown hangs with it. */
    if (thread_has_pending_signal(current)) {
      /* A signal can wake us at the same time stop() hands us ownership.
       * We have removed our queue entry, but a handoff may already have
       * selected it. Wait for publication, then forward that unused grant;
       * returning EINTR with it would leave active=true, depth=0 forever. */
      hal_irq_state_t handoff_flags = hal_irq_save();
      rawspinlock_acquire(&trans->sched_lock);
      bool granted = trans->granted_tid == tid;
      if (granted)
        trans->granted_tid = 0;
      rawspinlock_release(&trans->sched_lock);
      hal_irq_restore(handoff_flags);
      /* Forwarding may have to commit a deferred chain first, which sleeps on
       * I/O, so it cannot stay inside the IRQ-masked window. We still own the
       * lock (active stays true), so nobody can slip in meanwhile. */
      if (granted)
        ext3_forward_grant(mnt, trans);
      storage_latency_record(&trans->perf_wait,
          lapic_timer_get_ms() - wait_start, true);
      sched_critical_exit();
      return -4;
    } /* EINTR */
  }
  storage_latency_record(&trans->perf_wait,
      lapic_timer_get_ms() - wait_start, false);

  /* A granted waiter already owns trans->lock; a fresh acquirer just took it
   * after seeing active == false. */
  __atomic_store_n(&trans->owner_tid, tid, __ATOMIC_RELAXED);
  trans->started_ms = lapic_timer_get_ms();
  trans->owner_ip = (uint64_t)__builtin_return_address(0);
  trans->phase = "operation";
  memset(trans->owner_comm, 0, sizeof(trans->owner_comm));
  if (current)
    memcpy(trans->owner_comm, current->comm, sizeof(trans->owner_comm) - 1);
  __atomic_store_n(&trans->active, true, __ATOMIC_RELEASE);
  trans->depth = 1;
  trans->blocks_in_trans = 0;
  trans->io_failed = false;
  trans->start_block = 1;
  /* The previous owner discards its write-set before granting, so this is
   * empty; discard defensively rather than commit another writer's images. */
  if (trans->txn_count)
    ext3_discard_write_set(mnt, trans);

  return 0;
}

int ext3_journal_block(ext2_mount_t *mnt, uint64_t block_nr, const void *data) {
  if (!mnt || mnt->read_only)
    return -30;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  struct thread *current = sched_get_current();
  uint32_t tid = current ? current->tid : 0;
  bool owned = __atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) &&
               __atomic_load_n(&trans->owner_tid, __ATOMIC_RELAXED) == tid;
  if (!owned) {
    /* No journal on this mount (or not loaded yet): plain home write. */
    if (!(mnt->sb.s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) ||
        !trans->journal_blocks)
      return ext2_write_block(mnt, block_nr, data);
    /* A caller outside any handle.  A direct home write here used to race
     * the deferred group commit: lookups prefer the closed image, and its
     * later checkpoint overwrote this write (symlinks created by pacman
     * vanished).  Journal it in an implicit one-block handle instead. */
    if (ext3_journal_start(mnt) != 0)
      return -1;
    int rc = -1;
    if (__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&trans->owner_tid, __ATOMIC_RELAXED) == tid)
      rc = ext3_journal_block(mnt, block_nr, data);
    int stop = ext3_journal_stop(mnt);
    return rc ? rc : stop;
  }
  if (trans->io_failed)
    return -1;

  if (block_nr >= mnt->blocks_count ||
      (block_nr > UINT32_MAX &&
       !(trans->journal_features_incompat & JBD_FEATURE_INCOMPAT_64BIT))) {
    trans->io_failed = true;
    return -1;
  }
  const char *previous_phase = trans->phase;
  trans->metadata_submitted++;

  /* Already in the write-set: keep the latest image only. This is the common
   * allocator pattern (the same bitmap and descriptor blocks are restaged for
   * every allocated block), and collapsing it removes the payload+home write
   * pair per repetition. */
  spinlock_acquire(&mnt->cache_lock);
  for (ext3_txn_chunk_t *chunk = trans->txn_head; chunk; chunk = chunk->next) {
    for (uint32_t i = 0; i < chunk->count; i++) {
      if (chunk->entries[i].block != block_nr)
        continue;
      if (chunk->entries[i].forgotten) {
        /* Freed and reused as metadata within this handle: live again. */
        memcpy(chunk->entries[i].image, data, mnt->block_size);
        chunk->entries[i].forgotten = false;
      } else if (!memcmp(chunk->entries[i].image, data, mnt->block_size))
        trans->metadata_unchanged++;
      else
        memcpy(chunk->entries[i].image, data, mnt->block_size);
      spinlock_release(&mnt->cache_lock);
      return 0;
    }
  }
  spinlock_release(&mnt->cache_lock);

  /* A completed coherent cache image equal to this metadata needs no new
   * journal or home write. In-flight writes and cache collisions are never
   * evidence of an unchanged disk block. */
  /* A closed handle may hold a newer image than home: restoring the old home
   * content is then a real change and must be staged, not dropped. */
  ext3_txn_entry_t *closed_hit = ext3_find_closed(trans, block_nr);
  bool in_closed = closed_hit && !closed_hit->forgotten;
  bool unchanged = !in_closed &&
                   ext2_bc_matches(mnt, block_nr, data);
  if (unchanged) {
    trans->metadata_unchanged++;
    return 0;
  }

  uint32_t tagcap = ext3_tag_capacity(mnt);
  uint32_t index = trans->txn_count;
  if (!tagcap || index >= (uint32_t)EXT3_JOURNAL_SEG_MAX * tagcap) {
    trans->io_failed = true;
    return -1;
  }
  uint32_t payload_pos = ext3_payload_pos(index, tagcap);
  uint32_t desc_pos = ext3_desc_pos(index, tagcap);
  uint32_t segments = index / tagcap + 1;
  uint32_t commit_pos = 2 + (index + 1) + segments - 1;
  if (!ext3_journal_phys(mnt, payload_pos) ||
      !ext3_journal_phys(mnt, desc_pos) ||
      !ext3_journal_phys(mnt, commit_pos)) {
    trans->io_failed = true;
    return -1;
  }

  uint8_t *image = kmalloc(mnt->block_size);
  if (!image) {
    trans->io_failed = true;
    return -1;
  }
  memcpy(image, data, mnt->block_size);

  ext3_txn_chunk_t *chunk = NULL;
  if (index % EXT3_TXN_CHUNK_ENTRIES == 0) {
    chunk = kmalloc(sizeof(*chunk));
    if (!chunk) {
      kfree(image);
      trans->io_failed = true;
      return -1;
    }
    chunk->next = NULL;
    chunk->count = 0;
  }

  spinlock_acquire(&mnt->cache_lock);
  if (chunk) {
    if (trans->txn_tail)
      trans->txn_tail->next = chunk;
    else
      trans->txn_head = chunk;
    trans->txn_tail = chunk;
  }
  ext3_txn_entry_t *slot = &trans->txn_tail->entries[trans->txn_tail->count++];
  slot->block = block_nr;
  slot->payload_pos = payload_pos;
  slot->desc_pos = desc_pos;
  slot->image = image;
  slot->forgotten = false;
  trans->txn_count = index + 1;
  spinlock_release(&mnt->cache_lock);

  trans->blocks_in_trans = index + 1;
  trans->phase = previous_phase;
  return 0;
}

/* jbd2 "forget": a freed block can be reallocated as file data at once, and
 * data blocks bypass the journal. Without this, every read of the reused
 * block (including a partial-block RMW) was answered from the stale staged
 * metadata image, and the commit checkpoint later wrote that image over the
 * new data - e.g. one silently corrupt 1 KiB block in a Steam download after
 * preallocation reshaped the extent tree. The journal is retired after each
 * commit, so no older logged copy can be replayed and no revoke record is
 * needed; the forgotten image is only logged in its reserved slot. */
void ext3_journal_forget(ext2_mount_t *mnt, uint64_t block_nr) {
  if (!mnt)
    return;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  spinlock_acquire(&mnt->cache_lock);
  for (ext3_txn_chunk_t *chunk = trans->txn_head; chunk; chunk = chunk->next)
    for (uint32_t i = 0; i < chunk->count; i++)
      if (chunk->entries[i].block == block_nr)
        chunk->entries[i].forgotten = true;
  for (ext3_txn_chunk_t *chunk = trans->closed_head; chunk; chunk = chunk->next)
    for (uint32_t i = 0; i < chunk->count; i++)
      if (chunk->entries[i].block == block_nr)
        chunk->entries[i].forgotten = true;
  spinlock_release(&mnt->cache_lock);
}

bool ext3_journal_read_staged(ext2_mount_t *mnt, uint64_t block_nr,
                              void *buffer) {
  if (!mnt || !mnt->block_size || !buffer)
    return false;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  bool found = false;
  spinlock_acquire(&mnt->cache_lock);
  for (ext3_txn_chunk_t *chunk = trans->txn_head; chunk && !found;
       chunk = chunk->next) {
    for (uint32_t i = 0; i < chunk->count; i++) {
      if (chunk->entries[i].block != block_nr || !chunk->entries[i].image ||
          chunk->entries[i].forgotten)
        continue;
      memcpy(buffer, chunk->entries[i].image, mnt->block_size);
      found = true;
      break;
    }
  }
  for (ext3_txn_chunk_t *chunk = trans->closed_head; chunk && !found;
       chunk = chunk->next) {
    for (uint32_t i = 0; i < chunk->count; i++) {
      if (chunk->entries[i].block != block_nr || !chunk->entries[i].image ||
          chunk->entries[i].forgotten)
        continue;
      memcpy(buffer, chunk->entries[i].image, mnt->block_size);
      found = true;
      break;
    }
  }
  spinlock_release(&mnt->cache_lock);
  return found;
}

/*
 * Group commit.
 *
 * Handles stay exclusive, so allocator and directory code keeps its single-
 * writer assumptions.  What changes is when the log is written: a stopping
 * handle moves its images into the closed set and commits it only if nobody
 * else is queued (or a limit is hit).  A burst of N contended handles then
 * shares one payload/descriptor/commit/checkpoint round instead of paying N.
 * The uncontended path never defers, so a lone writer commits exactly as
 * before.  Whoever releases the lock with no successor commits what is left.
 */
#define EXT3_GROUP_MAX_HANDLES 16u
#define EXT3_GROUP_MAX_AGE_MS 50u

/* Owner-only lookup: only the lock holder mutates the lists, readers just copy
 * under cache_lock, so the owner can scan without taking it. */
static ext3_txn_entry_t *ext3_find_in(ext3_txn_chunk_t *head, uint64_t block) {
  for (ext3_txn_chunk_t *chunk = head; chunk; chunk = chunk->next)
    for (uint32_t i = 0; i < chunk->count; i++)
      if (chunk->entries[i].block == block)
        return &chunk->entries[i];
  return NULL;
}

static ext3_txn_entry_t *ext3_find_closed(ext3_journal_state_t *trans,
                                          uint64_t block) {
  return ext3_find_in(trans->closed_head, block);
}

static bool ext3_has_waiters(ext3_journal_state_t *trans) {
  /* A hint: a stale or dying entry only costs one extra drain, see stop(). */
  return __atomic_load_n(&trans->waiters.head, __ATOMIC_RELAXED) != NULL;
}

/*
 * Idle (timed) group commit.  A lone writer used to commit synchronously at
 * every handle stop: each create/link/write paid descriptor + payload + commit
 * + checkpoint + superblock writes, so unpacking thousands of files (git
 * checkout, pacman) was bound by journal round trips.  When the flusher thread
 * runs, an uncontended stop may leave its images in the closed set for up to
 * EXT3_IDLE_MAX_AGE_MS / EXT3_IDLE_MAX_HANDLES; the flusher, the next
 * non-deferring stop, or fsync/sync commits them.  Readers already see closed
 * images through ext3_journal_read_staged(), so visibility is unchanged; only
 * the durability point moves (bounded, like jbd2's commit interval).
 */
#define EXT3_IDLE_MAX_HANDLES 512u
#define EXT3_IDLE_MAX_AGE_MS 1000u
#define EXT3_FLUSH_PERIOD_MS 100u
static volatile int ext3_flusher_up;
static volatile int ext3_flusher_starting;
static void ext3_flusher_ensure(void);

enum ext3_defer_kind { EXT3_DEFER_NONE, EXT3_DEFER_WAITERS, EXT3_DEFER_IDLE };

static enum ext3_defer_kind ext3_should_defer(ext2_mount_t *mnt,
                                              ext3_journal_state_t *trans) {
  if (!trans->closed_count)
    return EXT3_DEFER_NONE;
  uint32_t tagcap = ext3_tag_capacity(mnt);
  if (!tagcap || trans->closed_count > EXT3_JOURNAL_SEG_MAX * tagcap / 4)
    return EXT3_DEFER_NONE; /* leave room: the next handle must still fit */
  uint64_t age = trans->closed_handles
                     ? lapic_timer_get_ms() - trans->closed_since_ms
                     : 0;
  if (ext3_has_waiters(trans)) {
    if (trans->closed_handles >= EXT3_GROUP_MAX_HANDLES ||
        age >= EXT3_GROUP_MAX_AGE_MS)
      return EXT3_DEFER_NONE;
    return EXT3_DEFER_WAITERS;
  }
  ext3_flusher_ensure();
  if (!__atomic_load_n(&ext3_flusher_up, __ATOMIC_ACQUIRE))
    return EXT3_DEFER_NONE;
  if (trans->closed_handles >= EXT3_IDLE_MAX_HANDLES ||
      age >= EXT3_IDLE_MAX_AGE_MS)
    return EXT3_DEFER_NONE;
  return EXT3_DEFER_IDLE;
}

/* Moves the running handle's images into the closed set, keeping only the
 * newest image per block and assigning journal positions in closed order.
 * Returns -1 on failure; the running set is left for the caller to discard. */
static int ext3_commit_closed(ext2_mount_t *mnt, ext3_journal_state_t *trans);

static int ext3_merge_running(ext2_mount_t *mnt, ext3_journal_state_t *trans) {
  uint32_t tagcap = ext3_tag_capacity(mnt);
  if (!tagcap)
    return -1;
  if (!trans->txn_count)
    return 0;
  /* Worst case every running block is new; flush the chain first if the log
   * could not hold both. */
  if (trans->closed_count + trans->txn_count >
      (uint32_t)EXT3_JOURNAL_SEG_MAX * tagcap) {
    if (ext3_commit_closed(mnt, trans) != 0)
      return -1;
  }

  /* Chunks are allocated up front: kmalloc must not run under cache_lock. */
  uint32_t need = (trans->closed_count % EXT3_TXN_CHUNK_ENTRIES +
                   trans->txn_count + EXT3_TXN_CHUNK_ENTRIES - 1) /
                  EXT3_TXN_CHUNK_ENTRIES;
  ext3_txn_chunk_t *spare = NULL;
  for (uint32_t i = 0; i < need; i++) {
    ext3_txn_chunk_t *c = kmalloc(sizeof(*c));
    if (!c) {
      while (spare) {
        ext3_txn_chunk_t *next = spare->next;
        kfree(spare);
        spare = next;
      }
      return -1;
    }
    c->next = spare;
    c->count = 0;
    spare = c;
  }

  int rc = 0;
  for (ext3_txn_chunk_t *chunk = trans->txn_head; chunk && rc == 0;
       chunk = chunk->next) {
    for (uint32_t i = 0; i < chunk->count; i++) {
      ext3_txn_entry_t *e = &chunk->entries[i];
      ext3_txn_entry_t *hit = ext3_find_in(trans->closed_head, e->block);
      if (hit) {
        spinlock_acquire(&mnt->cache_lock);
        uint8_t *old = hit->image;
        hit->image = e->image;
        hit->forgotten = e->forgotten;
        spinlock_release(&mnt->cache_lock);
        kfree(old);
        continue;
      }
      uint32_t index = trans->closed_count;
      if (!trans->closed_tail ||
          trans->closed_tail->count == EXT3_TXN_CHUNK_ENTRIES) {
        ext3_txn_chunk_t *c = spare;
        if (!c) { /* sized above; defensive */
          rc = -1;
          break;
        }
        spare = c->next;
        c->next = NULL;
        spinlock_acquire(&mnt->cache_lock);
        if (trans->closed_tail)
          trans->closed_tail->next = c;
        else
          trans->closed_head = c;
        trans->closed_tail = c;
        spinlock_release(&mnt->cache_lock);
      }
      spinlock_acquire(&mnt->cache_lock);
      ext3_txn_entry_t *slot =
          &trans->closed_tail->entries[trans->closed_tail->count++];
      slot->block = e->block;
      slot->payload_pos = ext3_payload_pos(index, tagcap);
      slot->desc_pos = ext3_desc_pos(index, tagcap);
      slot->image = e->image;
      slot->forgotten = e->forgotten;
      trans->closed_count = index + 1;
      spinlock_release(&mnt->cache_lock);
    }
  }
  while (spare) {
    ext3_txn_chunk_t *next = spare->next;
    kfree(spare);
    spare = next;
  }

  /* Images now belong to the closed set (or replaced a closed image); drop
   * the running chunks without freeing them. On failure the caller discards
   * the running set, which would double free the ones already moved, so null
   * those pointers out instead. */
  spinlock_acquire(&mnt->cache_lock);
  ext3_txn_chunk_t *chunk = trans->txn_head;
  trans->txn_head = NULL;
  trans->txn_tail = NULL;
  trans->txn_count = 0;
  spinlock_release(&mnt->cache_lock);
  while (chunk) {
    ext3_txn_chunk_t *next = chunk->next;
    if (rc != 0) {
      /* Entries not yet moved still own their image; free those only. */
      for (uint32_t i = 0; i < chunk->count; i++) {
        uint64_t b = chunk->entries[i].block;
        ext3_txn_entry_t *m = ext3_find_in(trans->closed_head, b);
        if (!m || m->image != chunk->entries[i].image)
          kfree(chunk->entries[i].image);
      }
    }
    kfree(chunk);
    chunk = next;
  }
  return rc;
}

/* End of a commit attempt, successful or not: the closed images are retired
 * (home writes either happened or the failure was already reported). */
static int ext3_commit_done(ext2_mount_t *mnt, ext3_journal_state_t *trans,
                            int result) {
  ext3_discard_list(mnt, &trans->closed_head, &trans->closed_tail,
                    &trans->closed_count);
  if (trans->closed_handles) { /* deferred handles plus the committing one */
    trans->group_commits++;
    trans->group_handles_batched += trans->closed_handles + 1;
  }
  trans->closed_handles = 0;
  trans->closed_since_ms = 0;
  return result;
}

/* Called with the lock held, instead of ext3_grant_next(), when the holder
 * leaves without an operation of its own (cancelled waiter, forwarded grant):
 * nobody is left to commit a deferred chain once the lock goes idle. */
static void ext3_forward_grant(ext2_mount_t *mnt, ext3_journal_state_t *trans) {
  if (trans->closed_count && !ext3_has_waiters(trans))
    (void)ext3_commit_closed(mnt, trans);
  ext3_grant_next(trans);
}

/*
 * Commit I/O batching.  Journal payloads and checkpoint home writes are sets
 * of independent whole blocks, so each set is gathered and handed to the
 * block layer as one batch: a driver with pipelined I/O keeps several commands
 * in flight per submitter, while every other device runs the members through
 * the single-request path in order.  Ordering barriers stay explicit - a
 * batch is always fully waited before the next commit step starts.
 */
#define EXT3_COMMIT_WRITE_BATCH 32u

/* Write one gathered batch and reset the count.  Returns 0 when every member
 * reached its device block, -1 otherwise. */
static int ext3_commit_io_batch(ext2_mount_t *mnt, ext2_block_write_t *batch,
                                uint32_t *count) {
  if (*count == 0)
    return 0;
  uint32_t n = *count;
  *count = 0;
  return ext2_write_blocks_batch_nocache(mnt, batch, n);
}

/* Like ext3_commit_io_batch(), but reports the first failed block (in
 * write-set order) so the metadata-home diagnostic keeps its meaning. */
static int ext3_commit_home_batch(ext2_mount_t *mnt, ext2_block_write_t *batch,
                                  uint32_t *count, uint64_t *failed_block) {
  if (*count == 0)
    return 0;
  uint32_t n = *count;
  *count = 0;
  if (ext2_write_blocks_batch(mnt, batch, n) == 0)
    return 0;
  for (uint32_t i = 0; i < n; i++) {
    if (batch[i].result != 0) {
      *failed_block = batch[i].block_num;
      break;
    }
  }
  return -1;
}

/* Writes every closed image as one journal transaction: payloads, descriptors,
 * commit record, log-head publish, checkpoint, log retire. Always retires the
 * closed set. Lock held. */
static int ext3_commit_closed(ext2_mount_t *mnt, ext3_journal_state_t *trans) {
  /* Nothing closed (read-only handles, unchanged chown): no log records. */
  uint32_t n = trans->closed_count;
  if (n == 0)
    return ext3_commit_done(mnt, trans, 0);

  uint32_t tagcap = ext3_tag_capacity(mnt);
  if (!tagcap)
    return ext3_commit_done(mnt, trans, -1);
  uint32_t segments = (n + tagcap - 1) / tagcap;
  uint32_t commit_pos = ext3_payload_pos(n - 1, tagcap) + 1;
  uint64_t commit_phys = ext3_journal_phys(mnt, commit_pos);
  uint64_t sb_phys = ext3_journal_phys(mnt, 0);
  if (segments > EXT3_JOURNAL_SEG_MAX || !commit_phys || !sb_phys) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }

  /* Reuse scratch storage under the mount's transaction lock. The journal
   * superblock is still reread for each commit; caching its contents could
   * hide changes after an I/O failure. */
  trans->phase = "commit-scratch";
  if (!trans->desc_block_buf)
    trans->desc_block_buf = kmalloc(mnt->block_size);
  if (!trans->commit_block_buf)
    trans->commit_block_buf = kmalloc(mnt->block_size);
  if (!trans->super_block_buf)
    trans->super_block_buf = kmalloc(mnt->block_size);
  if (!trans->desc_block_buf || !trans->commit_block_buf ||
      !trans->super_block_buf) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }

  /* The previous transaction must be retired on the medium before its log
   * blocks are overwritten, or a power cut would replay a mix of the two.
   * An fsync since then has usually flushed it already. */
  if (__atomic_load_n(&trans->retire_flushed_gen, __ATOMIC_ACQUIRE) !=
      trans->retire_gen) {
    trans->phase = "commit-flush-retired";
    (void)ext3_flush_device(mnt);
  }

  /* Journal payloads first: each unique write-set block is copied once, no
   * matter how many times it was restaged during the transaction. A payload
   * whose first word is the journal magic is escaped (zeroed in the log copy,
   * restored by recovery) so log scans never mistake it for a header.  The
   * independent payload blocks are gathered into batches so a pipelined
   * driver keeps more than one command in flight per submitter. */
  trans->phase = "commit-payload";
  ext2_block_write_t payload_batch[EXT3_COMMIT_WRITE_BATCH];
  uint32_t payload_batch_count = 0;
  bool payload_failed = false;
  for (ext3_txn_chunk_t *chunk = trans->closed_head; chunk && !payload_failed;
       chunk = chunk->next) {
    for (uint32_t i = 0; i < chunk->count; i++) {
      ext3_txn_entry_t *entry = &chunk->entries[i];
      uint64_t phys = ext3_journal_phys(mnt, entry->payload_pos);
      if (!phys) {
        payload_failed = true;
        break;
      }
      if (*(const uint32_t *)entry->image ==
          __builtin_bswap32(EXT3_JOURNAL_MAGIC_NUMBER)) {
        /* The escaped copy uses the shared descriptor scratch, so an
         * in-flight batch must drain before it is overwritten. */
        if (ext3_commit_io_batch(mnt, payload_batch, &payload_batch_count) !=
            0) {
          payload_failed = true;
          break;
        }
        memcpy(trans->desc_block_buf, entry->image, mnt->block_size);
        memset(trans->desc_block_buf, 0, sizeof(uint32_t));
        if (ext2_write_block_nocache(mnt, phys, trans->desc_block_buf, NULL,
                                     NULL) != 0) {
          payload_failed = true;
          break;
        }
        continue;
      }
      payload_batch[payload_batch_count].block_num = phys;
      payload_batch[payload_batch_count].buffer = entry->image;
      payload_batch_count++;
      if (payload_batch_count == EXT3_COMMIT_WRITE_BATCH &&
          ext3_commit_io_batch(mnt, payload_batch, &payload_batch_count) != 0) {
        payload_failed = true;
        break;
      }
    }
  }
  if (!payload_failed &&
      ext3_commit_io_batch(mnt, payload_batch, &payload_batch_count) != 0)
    payload_failed = true;
  if (payload_failed) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }

  /* One descriptor per tag-capacity group, each terminated by LAST_TAG. */
  trans->phase = "commit-descriptor-build";
  static const char *const descriptor_stages[4] = {
      "commit-descriptor-cache-alloc", "commit-descriptor-cache-publish",
      "commit-descriptor-io", "commit-descriptor-cache-finish"};
  uint32_t index = 0;
  ext3_txn_chunk_t *chunk = trans->closed_head;
  uint32_t chunk_index = 0;
  while (index < n) {
    trans->phase = "commit-descriptor-build";
    uint8_t *desc = trans->desc_block_buf;
    memset(desc, 0, mnt->block_size);
    jbd_header_t *dh = (jbd_header_t *)desc;
    dh->h_magic = __builtin_bswap32(EXT3_JOURNAL_MAGIC_NUMBER);
    dh->h_blocktype = __builtin_bswap32(JBD_DESCRIPTOR_BLOCK);
    dh->h_sequence = __builtin_bswap32(trans->sequence);

    uint32_t in_segment = 0;
    uint32_t tag_bytes_used = 0;
    size_t tag_size = ext3_tag_size(mnt);
    while (in_segment < tagcap && index < n) {
      while (chunk && chunk_index == chunk->count) {
        chunk = chunk->next;
        chunk_index = 0;
      }
      if (!chunk) {
        trans->io_failed = true;
        return ext3_commit_done(mnt, trans, -1);
      }
      ext3_txn_entry_t *entry = &chunk->entries[chunk_index++];
      uint8_t *tag_bytes = desc + sizeof(jbd_header_t) +
          tag_bytes_used;
      bool first_tag = in_segment == 0;
      uint32_t flags = first_tag ? 0 : JBD_FLAG_SAME_UUID;
      if (*(const uint32_t *)entry->image ==
          __builtin_bswap32(EXT3_JOURNAL_MAGIC_NUMBER))
        flags |= JBD_FLAG_ESCAPE;
      index++;
      in_segment++;
      if (in_segment == tagcap || index == n)
        flags |= JBD_FLAG_LAST_TAG;
      if (mnt->journal.journal_features_incompat &
          JBD_FEATURE_INCOMPAT_64BIT) {
        jbd_block_tag_t *tag = (jbd_block_tag_t *)tag_bytes;
        tag->t_blocknr = __builtin_bswap32((uint32_t)entry->block);
        tag->t_checksum = 0;
        tag->t_flags = __builtin_bswap16((uint16_t)flags);
        tag->t_blocknr_high =
            __builtin_bswap32((uint32_t)(entry->block >> 32));
      } else {
        jbd_block_tag_legacy_t *tag =
            (jbd_block_tag_legacy_t *)tag_bytes;
        tag->t_blocknr = __builtin_bswap32((uint32_t)entry->block);
        tag->t_checksum = 0;
        tag->t_flags = __builtin_bswap16((uint16_t)flags);
      }
      if (first_tag) {
        memcpy(tag_bytes + tag_size, trans->journal_uuid,
               sizeof(trans->journal_uuid));
        tag_bytes_used += 16;
      }
      tag_bytes_used += (uint32_t)tag_size;
    }
    trans->phase = "commit-descriptor-map";
    uint64_t desc_phys = ext3_journal_phys(mnt, ext3_desc_pos(index - 1, tagcap));
    if (!desc_phys || ext2_write_block_nocache(mnt, desc_phys, desc,
                            &trans->phase, descriptor_stages) != 0) {
      trans->io_failed = true;
      return ext3_commit_done(mnt, trans, -1);
    }
  }

  uint8_t *commit_buf = trans->commit_block_buf;
  memset(commit_buf, 0, mnt->block_size);
  jbd_header_t *ch = (jbd_header_t *)commit_buf;
  ch->h_magic = __builtin_bswap32(EXT3_JOURNAL_MAGIC_NUMBER);
  ch->h_blocktype = __builtin_bswap32(JBD_COMMIT_BLOCK);
  ch->h_sequence = __builtin_bswap32(trans->sequence);
  trans->phase = "commit-record";
  if (ext2_write_block_nocache(mnt, commit_phys, commit_buf, NULL, NULL) != 0) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }

  /* s_start is what makes recovery look at the log, so everything it leads
   * to, and the file data this metadata points at, goes to the medium first. */
  trans->phase = "commit-flush-log";
  (void)ext3_flush_device(mnt);

  /* Publish the log head before any home block is written: a crash from here
   * on is recovered by replaying the images above. */
  uint8_t *sb_buf = trans->super_block_buf;
  trans->phase = "commit-super-read";
  if (ext2_read_block(mnt, sb_phys, sb_buf) != 0) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }
  jbd_superblock_t *jsb = (jbd_superblock_t *)sb_buf;
  jsb->s_start = __builtin_bswap32(trans->start_block);
  trans->phase = "commit-super-publish";
  if (ext2_write_block(mnt, sb_phys, sb_buf) != 0) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }

  /* From here the transaction is durable; home blocks may change. */
  trans->phase = "commit-flush-publish";
  (void)ext3_flush_device(mnt);

  /* Checkpoint: one home write for each unique block.  These blocks are
   * independent, so they are gathered into batches like the payloads; a
   * failure reports the first affected block and still retires the log. */
  bool home_failed = false;
  uint64_t failed_block = 0;
  ext2_block_write_t home_batch[EXT3_COMMIT_WRITE_BATCH];
  uint32_t home_batch_count = 0;
  for (chunk = trans->closed_head; chunk && !home_failed; chunk = chunk->next) {
    for (uint32_t i = 0; i < chunk->count; i++) {
      ext3_txn_entry_t *entry = &chunk->entries[i];
      if (entry->forgotten)
        continue; /* freed: home may already hold the block's new data */
      trans->phase = "metadata-home";
      home_batch[home_batch_count].block_num = entry->block;
      home_batch[home_batch_count].buffer = entry->image;
      home_batch_count++;
      if (home_batch_count == EXT3_COMMIT_WRITE_BATCH &&
          ext3_commit_home_batch(mnt, home_batch, &home_batch_count,
                                 &failed_block) != 0) {
        home_failed = true;
        break;
      }
    }
  }
  if (!home_failed &&
      ext3_commit_home_batch(mnt, home_batch, &home_batch_count,
                             &failed_block) != 0)
    home_failed = true;

  /* Retire the committed sequence even when a home write failed: the log
   * record is complete, and leaving s_start set would make every later
   * transaction overwrite the same replay region. The failed block is
   * reported to the caller and its dirty state stays recorded for retry. */
  trans->phase = "commit-flush-home";
  (void)ext3_flush_device(mnt);
  jsb->s_sequence = __builtin_bswap32(trans->sequence + 1);
  jsb->s_start = 0;
  trans->phase = "commit-super-clear";
  if (ext2_write_block(mnt, sb_phys, sb_buf) != 0) {
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }
  __atomic_add_fetch(&trans->retire_gen, 1, __ATOMIC_RELEASE);
  trans->sequence++;
  if (home_failed) {
    kprintf("[JBD2] home checkpoint failed after commit, journal retired "
          "block=%llu sequence=%u\n",
          (unsigned long long)failed_block, trans->sequence - 1);
    trans->io_failed = true;
    return ext3_commit_done(mnt, trans, -1);
  }
  return ext3_commit_done(mnt, trans, 0);
}


static int ext3_journal_stop_impl(ext2_mount_t *mnt, bool allow_defer) {
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  if (!trans->active) {
    /* A mount without a journal has no commit point, so write back the lazy
     * allocator counters here.  On journaled mounts stop() is only reached by
     * the transaction owner, which takes the commit path below. */
    if (!(mnt->sb.s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL))
      return ext2_flush_metadata(mnt);
    return 0;
  }
  struct thread *current = sched_get_current();
  uint32_t tid = current ? current->tid : 0;
  if (__atomic_load_n(&trans->owner_tid, __ATOMIC_RELAXED) != tid)
    return -1;
  if (trans->depth > 1) {
    trans->depth--;
    return 0;
  }

  trans->phase = "commit-metadata";
  /* All group-descriptor and superblock changes made by this handle are staged
   * into the write-set first, so recovery replays them together with the
   * bitmap blocks in one descriptor set. */
  int rc = 0;
  if (trans->io_failed || ext2_flush_metadata(mnt) != 0 || trans->io_failed)
    rc = -1;
  else
    rc = ext3_merge_running(mnt, trans);
  if (rc != 0)
    ext3_discard_write_set(mnt, trans); /* this handle only */

  bool deferred = false;
  enum ext3_defer_kind kind = EXT3_DEFER_NONE;
  if (trans->closed_count) {
    if (allow_defer && rc == 0 &&
        (kind = ext3_should_defer(mnt, trans)) != EXT3_DEFER_NONE) {
      if (!trans->closed_handles)
        trans->closed_since_ms = lapic_timer_get_ms();
      trans->closed_handles++;
      deferred = true;
    } else {
      int crc = ext3_commit_closed(mnt, trans);
      if (rc == 0)
        rc = crc;
    }
  }
  int ret = ext3_finish_transaction(mnt, trans, rc);

  /* The queue head we saw may have been a dead or cancelled waiter, in which
   * case the lock just went idle with a chain still uncommitted. Close it
   * with an empty handle that must not defer again. */
  if (deferred && kind == EXT3_DEFER_WAITERS &&
      __atomic_load_n(&trans->closed_count, __ATOMIC_RELAXED) &&
      !__atomic_load_n(&trans->active, __ATOMIC_ACQUIRE)) {
    if (ext3_journal_start(mnt) == 0)
      (void)ext3_journal_stop_impl(mnt, false);
  }
  return ret;
}

int ext3_journal_stop(ext2_mount_t *mnt) {
  return ext3_journal_stop_impl(mnt, true);
}

/* Commit deferred handles: all of them (force) or those older than the idle
 * age.  An empty handle that may not defer closes the chain. */
static void ext3_commit_deferred(bool force) {
  for (ext2_mount_t *m = ext3_first_mount(); m; m = m->next) {
    if (m->read_only)
      continue;
    ext3_journal_state_t *trans = ext3_journal_state(m);
    if (!__atomic_load_n(&trans->closed_count, __ATOMIC_RELAXED))
      continue;
    if (!force &&
        lapic_timer_get_ms() - trans->closed_since_ms < EXT3_IDLE_MAX_AGE_MS)
      continue;
    if (ext3_journal_start(m) == 0)
      (void)ext3_journal_stop_impl(m, false);
  }
}

void ext3_journal_commit_all(void) {
  ext3_commit_deferred(true);
}

int ext3_commit_mount(ext2_mount_t *mnt) {
  if (mnt->read_only)
    return 0;
  int rc = ext3_journal_start(mnt);
  return rc ? rc : ext3_journal_stop_impl(mnt, false);
}

int ext3_sync_node(const vfs_node_t *node) {
  if (!node || !node->device ||
      (node->statfs != ext2_statfs_impl && node->statfs != ext4_statfs_impl))
    return 0;
  ext2_mount_t *mnt = node->device;
  return !mnt->read_only && ext3_flush_device(mnt) != 0 ? -5 : 0;
}

void ext3_sync_all(void) {
  for (ext2_mount_t *m = ext3_first_mount(); m; m = m->next)
    if (!m->read_only)
      (void)ext3_flush_device(m);
}

static void ext3_flusher_worker(void) {
  struct thread *self = sched_get_current();
  __atomic_store_n(&ext3_flusher_up, 1, __ATOMIC_RELEASE);
  for (;;) {
    self->state = THREAD_SLEEPING;
    self->wakeup_ticks = lapic_timer_get_ticks() + EXT3_FLUSH_PERIOD_MS;
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    ext3_commit_deferred(false);
  }
}

static void ext3_flusher_ensure(void) {
  if (__atomic_load_n(&ext3_flusher_up, __ATOMIC_ACQUIRE) ||
      __atomic_exchange_n(&ext3_flusher_starting, 1, __ATOMIC_ACQ_REL))
    return;
  if (!sched_create_kernel_thread(ext3_flusher_worker, NULL, true))
    kprintf("%s", ("[JBD2] idle group commit off: no flusher thread\n"));
}

static int ext3_recover_journal(ext2_mount_t *mnt, jbd_superblock_t *jsb,
                                ext2_inode_t *j_inode) {
  uint32_t block_size = mnt->block_size;
  uint32_t start_block = __builtin_bswap32(jsb->s_start);
  uint32_t sequence = __builtin_bswap32(jsb->s_sequence);
  uint32_t journal_blocks = __builtin_bswap32(jsb->s_maxlen);
  uint32_t tagcap = ext3_tag_capacity(mnt);
  size_t tag_size = ext3_tag_size(mnt);

  typedef struct ext3_revoke_entry {
    struct ext3_revoke_entry *next;
    uint64_t block;
    uint32_t sequence;
  } ext3_revoke_entry_t;

  ext3_revoke_entry_t *revoked = NULL;
  ext3_revoke_entry_t *revoked_tail = NULL;
  uint32_t recovered = 0;
  uint32_t committed_end = start_block;

  kprintf("%s", ("[EXT3] Starting journal recovery...\n"));

  if (!start_block || !tagcap || journal_blocks < 4 ||
      start_block >= journal_blocks)
    return -1;

  uint8_t *desc_buf = kmalloc(block_size);
  uint8_t *data_buf = kmalloc(block_size);
  if (!desc_buf || !data_buf) {
    kfree(desc_buf);
    kfree(data_buf);
    return -1;
  }

  /* First validate every complete transaction and collect revoke records.
   * This lets a revoke in a later transaction suppress an older logged image
   * before any home blocks are changed. */
  uint32_t pos = start_block;
  while (pos < journal_blocks) {
    uint32_t scan = pos;
    ext3_revoke_entry_t *txn_revoked = NULL;
    ext3_revoke_entry_t *txn_revoked_tail = NULL;
    bool complete = false;
    for (;;) {
      if (scan >= journal_blocks)
        break;
      uint64_t phys = ext2_get_block_num(mnt, j_inode, scan);
      if (!phys || ext2_read_block(mnt, phys, desc_buf) != 0)
        break;
      jbd_header_t *h = (jbd_header_t *)desc_buf;
      if (__builtin_bswap32(h->h_magic) != EXT3_JOURNAL_MAGIC_NUMBER ||
          __builtin_bswap32(h->h_sequence) != sequence)
        break;
      uint32_t type = __builtin_bswap32(h->h_blocktype);
      if (type == JBD_COMMIT_BLOCK) {
        complete = true;
        break;
      }
      if (type == JBD_DESCRIPTOR_BLOCK) {
        uint32_t tag_count = 0;
        uint32_t payload_count = 0;
        if (!ext3_descriptor_tag_count_for_log(
                mnt, desc_buf, block_size, tagcap, j_inode, scan,
                journal_blocks, sequence, data_buf, &tag_count,
                &payload_count, NULL) ||
            payload_count + 1 > journal_blocks - scan)
          break;
        scan += 1 + payload_count;
        continue;
      }

      if (type == JBD_REVOKE_BLOCK &&
          (mnt->journal.journal_features_incompat &
           JBD_FEATURE_INCOMPAT_REVOKE)) {
        uint32_t bytes = __builtin_bswap32(*(uint32_t *)(desc_buf + 12));
        uint32_t entry_size =
            (mnt->journal.journal_features_incompat &
             JBD_FEATURE_INCOMPAT_64BIT) ? 8 : 4;
        if (bytes < sizeof(jbd_header_t) + sizeof(uint32_t) ||
            bytes > block_size ||
            (bytes - sizeof(jbd_header_t) - sizeof(uint32_t)) % entry_size)
          break;
        bool bad_revoke = false;
        for (uint32_t off = sizeof(jbd_header_t) + sizeof(uint32_t);
             off < bytes; off += entry_size) {
          uint32_t high_or_low =
              __builtin_bswap32(*(uint32_t *)(desc_buf + off));
          uint64_t block = high_or_low;
          if (entry_size == 8) {
            uint32_t low =
                __builtin_bswap32(*(uint32_t *)(desc_buf + off + 4));
            block = ((uint64_t)high_or_low << 32) | low;
          }
          if (block >= mnt->blocks_count) {
            bad_revoke = true;
            break;
          }
          ext3_revoke_entry_t *entry = kmalloc(sizeof(*entry));
          if (!entry) {
            bad_revoke = true;
            break;
          }
          entry->next = NULL;
          entry->block = block;
          entry->sequence = sequence;
          if (txn_revoked_tail)
            txn_revoked_tail->next = entry;
          else
            txn_revoked = entry;
          txn_revoked_tail = entry;
        }
        if (bad_revoke)
          break;
        scan++;
        continue;
      }
      break;
    }
    if (!complete) {
      while (txn_revoked) {
        ext3_revoke_entry_t *next = txn_revoked->next;
        kfree(txn_revoked);
        txn_revoked = next;
      }
      break;
    }

    if (txn_revoked) {
      if (revoked_tail)
        revoked_tail->next = txn_revoked;
      else
        revoked = txn_revoked;
      revoked_tail = txn_revoked_tail;
    }
    recovered++;
    pos = scan + 1;
    committed_end = pos;
    sequence++;
  }

  if (!recovered) {
    kfree(desc_buf);
    kfree(data_buf);
    kprintf("%s", ("[EXT3] Ignoring incomplete journal transaction.\n"));
    return -1;
  }

  /* Replay only after the complete committed prefix is known and all revoke
   * records have been collected. */
  pos = start_block;
  sequence = __builtin_bswap32(jsb->s_sequence);
  while (pos < committed_end) {
    uint32_t cursor = pos;
    bool committed = false;
    while (cursor < committed_end) {
      uint64_t desc_phys = ext2_get_block_num(mnt, j_inode, cursor);
      if (!desc_phys || ext2_read_block(mnt, desc_phys, desc_buf) != 0)
        goto replay_failed;
      jbd_header_t *h = (jbd_header_t *)desc_buf;
      if (__builtin_bswap32(h->h_magic) != EXT3_JOURNAL_MAGIC_NUMBER ||
          __builtin_bswap32(h->h_sequence) != sequence)
        goto replay_failed;
      uint32_t type = __builtin_bswap32(h->h_blocktype);
      if (type == JBD_COMMIT_BLOCK) {
        cursor++;
        pos = cursor;
        sequence++;
        committed = true;
        break;
      }
      if (type == JBD_REVOKE_BLOCK) {
        cursor++;
        continue;
      }
      if (type != JBD_DESCRIPTOR_BLOCK)
        goto replay_failed;

      uint32_t tag_count = 0;
      uint32_t payload_count = 0;
      bool include_uuids = false;
      if (!ext3_descriptor_tag_count_for_log(
              mnt, desc_buf, block_size, tagcap, j_inode, cursor,
              journal_blocks, sequence, data_buf, &tag_count,
              &payload_count, &include_uuids))
        goto replay_failed;
      size_t tag_offset = sizeof(jbd_header_t);
      uint32_t data_cursor = cursor + 1;
      for (uint32_t i = 0; i < tag_count; i++) {
        uint8_t *tag = desc_buf + tag_offset;
        uint32_t flags = ext3_tag_flags(mnt, tag);
        uint64_t target_block = ext3_tag_block(mnt, tag);
        if (!(flags & JBD_FLAG_DELETED)) {
          uint64_t data_phys =
              ext2_get_block_num(mnt, j_inode, data_cursor++);
          if (!data_phys || ext2_read_block(mnt, data_phys, data_buf) != 0)
            goto replay_failed;
          if (flags & JBD_FLAG_ESCAPE) {
            uint32_t magic = __builtin_bswap32(EXT3_JOURNAL_MAGIC_NUMBER);
            memcpy(data_buf, &magic, sizeof(magic));
          }
        }

        bool is_revoked = (flags & JBD_FLAG_DELETED) != 0;
        for (ext3_revoke_entry_t *entry = revoked; entry && !is_revoked;
             entry = entry->next)
          is_revoked = entry->block == target_block &&
                       (int32_t)(entry->sequence - sequence) >= 0;
        if (target_block >= mnt->blocks_count)
          goto replay_failed;
        if (!(flags & JBD_FLAG_DELETED) && !is_revoked) {
          kprintf("%s", ("       Recovering block: "));
          kprintf("%llu", (unsigned long long)(target_block));
          kprintf("%s", ("\n"));
          if (ext2_write_block(mnt, target_block, data_buf) != 0)
            goto replay_failed;
        }
        tag_offset += tag_size;
        if (include_uuids && !(flags & JBD_FLAG_SAME_UUID))
          tag_offset += 16;
      }
      cursor += 1 + payload_count;
    }
    if (!committed)
      goto replay_failed;
  }

  kprintf("%s", ("[EXT3] Journal recovery complete.\n"));
  kfree(desc_buf);
  kfree(data_buf);
  while (revoked) {
    ext3_revoke_entry_t *next = revoked->next;
    kfree(revoked);
    revoked = next;
  }
  return 0;

replay_failed:
  kfree(desc_buf);
  kfree(data_buf);
  while (revoked) {
    ext3_revoke_entry_t *next = revoked->next;
    kfree(revoked);
    revoked = next;
  }
  kprintf("%s", ("[EXT3] Journal recovery failed during replay.\n"));
  return -1;
}
