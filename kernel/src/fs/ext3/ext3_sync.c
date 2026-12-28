#include "ext3_internal.h"
#define EXT3_FLUSH_PERIOD_MS 100u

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

static int ext3_journal_stop_impl(ext2_mount_t *mnt, bool allow_defer) {
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
  if (!trans->active)
    return 0;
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
  if (!ext3_has_journal(mnt))
    return ext3_finish_transaction(mnt, trans, ext2_flush_metadata(mnt));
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
      (VFS_OP(node, statfs) != ext2_statfs_impl &&
       VFS_OP(node, statfs) != ext4_statfs_impl))
    return 0;
  ext2_mount_t *mnt = node->device;
  return !mnt->read_only && ext3_flush_device(mnt) != 0 ? -5 : 0;
}

void ext3_sync_all(void) {
  for (ext2_mount_t *m = ext3_first_mount(); m; m = m->next)
    if (!m->read_only)
      (void)ext3_flush_device(m);
}

void ext3_flusher_worker(void) {
  struct thread *self = sched_get_current();
  __atomic_store_n(&ext3_flusher_up, 1, __ATOMIC_RELEASE);
  for (;;) {
    sched_prepare_sleep(self, lapic_timer_get_ticks() + EXT3_FLUSH_PERIOD_MS);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    ext3_commit_deferred(false);
  }
}

int ext3_recover_journal(ext2_mount_t *mnt, jbd_superblock_t *jsb,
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
