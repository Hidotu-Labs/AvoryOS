#include "ext3_internal.h"

static ext3_txn_entry_t *ext3_find_closed(ext3_journal_state_t *trans,
                                          uint64_t block);
static void ext3_flusher_ensure(void);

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

int ext3_journal_block(ext2_mount_t *mnt, uint64_t block_nr, const void *data) {
  if (!mnt || mnt->read_only)
    return -30;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  if (!ext3_has_journal(mnt))
    return ext2_write_block(mnt, block_nr, data);
  struct thread *current = sched_get_current();
  uint32_t tid = current ? current->tid : 0;
  bool owned = __atomic_load_n(&trans->active, __ATOMIC_ACQUIRE) &&
               __atomic_load_n(&trans->owner_tid, __ATOMIC_RELAXED) == tid;
  if (!owned) {
    /* The journal is not loaded yet: plain home write. */
    if (!trans->journal_blocks)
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
 * Whoever releases the lock with no successor commits what is left.
 *
 * These limits only hold until the flusher thread runs. With it, a queue of
 * writers gets the same limits as a lone one (EXT3_IDLE_*): closing the chain
 * every 50 ms meant that on a hard disk, where one commit with its cache
 * flushes takes about that long, several writers did little but commit.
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
volatile int ext3_flusher_up;
static volatile int ext3_flusher_starting;

enum ext3_defer_kind ext3_should_defer(ext2_mount_t *mnt,
                                              ext3_journal_state_t *trans) {
  if (!trans->closed_count)
    return EXT3_DEFER_NONE;
  uint32_t tagcap = ext3_tag_capacity(mnt);
  if (!tagcap || trans->closed_count > EXT3_JOURNAL_SEG_MAX * tagcap / 4)
    return EXT3_DEFER_NONE; /* leave room: the next handle must still fit */
  uint64_t age = trans->closed_handles
                     ? lapic_timer_get_ms() - trans->closed_since_ms
                     : 0;
  ext3_flusher_ensure();
  if (ext3_has_waiters(trans)) {
    bool flusher = __atomic_load_n(&ext3_flusher_up, __ATOMIC_ACQUIRE);
    if (trans->closed_handles >=
            (flusher ? EXT3_IDLE_MAX_HANDLES : EXT3_GROUP_MAX_HANDLES) ||
        age >= (flusher ? EXT3_IDLE_MAX_AGE_MS : EXT3_GROUP_MAX_AGE_MS))
      return EXT3_DEFER_NONE;
    return EXT3_DEFER_WAITERS;
  }
  if (!__atomic_load_n(&ext3_flusher_up, __ATOMIC_ACQUIRE))
    return EXT3_DEFER_NONE;
  if (trans->closed_handles >= EXT3_IDLE_MAX_HANDLES ||
      age >= EXT3_IDLE_MAX_AGE_MS)
    return EXT3_DEFER_NONE;
  return EXT3_DEFER_IDLE;
}

int ext3_merge_running(ext2_mount_t *mnt, ext3_journal_state_t *trans) {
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
int ext3_commit_closed(ext2_mount_t *mnt, ext3_journal_state_t *trans) {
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

static void ext3_flusher_ensure(void) {
  if (__atomic_load_n(&ext3_flusher_up, __ATOMIC_ACQUIRE) ||
      __atomic_exchange_n(&ext3_flusher_starting, 1, __ATOMIC_ACQ_REL))
    return;
  if (!sched_create_kernel_thread(ext3_flusher_worker, NULL, true))
    kprintf("%s", ("[JBD2] idle group commit off: no flusher thread\n"));
}
