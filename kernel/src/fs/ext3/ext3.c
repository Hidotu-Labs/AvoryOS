#include "ext3_internal.h"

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

static void ext3_forward_grant(ext2_mount_t *mnt, ext3_journal_state_t *trans);

int ext3_flush_device(ext2_mount_t *mnt) {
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
           "blocks=%u held=%llums ip=%llx",
           mnt->dev ? mnt->dev->name : "?", waiter, trans->owner_tid, trans->owner_comm,
           trans->phase ? trans->phase : "?", trans->depth,
           trans->blocks_in_trans,
           (unsigned long long)(now - trans->started_ms),
           (unsigned long long)trans->owner_ip);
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

/* Abort a transaction whose owner will never finish it, or hand off a grant
 * whose receiver died before consuming it. Staged images are discarded; the
 * filesystem stays consistent and live waiters proceed. */
void ext3_journal_release_owner(uint32_t tid) {
  if (!tid)
    return;
  for (ext2_mount_t *mnt = ext3_first_mount(); mnt; mnt = mnt->next) {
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

uint32_t ext3_tag_flags(const ext2_mount_t *mnt, const uint8_t *tag) {
  if (mnt->journal.journal_features_incompat & JBD_FEATURE_INCOMPAT_64BIT) {
    const jbd_block_tag_t *v2 = (const jbd_block_tag_t *)tag;
    return __builtin_bswap16(v2->t_flags);
  }
  const jbd_block_tag_legacy_t *legacy =
      (const jbd_block_tag_legacy_t *)tag;
  return __builtin_bswap16(legacy->t_flags);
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

bool ext3_descriptor_tag_count_for_log(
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

void ext3_discard_list(ext2_mount_t *mnt, ext3_txn_chunk_t **head,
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
void ext3_grant_next(ext3_journal_state_t *trans) {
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

#define JOURNAL_SIGNAL_WAIT_MS 30000u
int ext3_journal_start(ext2_mount_t *mnt) {
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  /* A mount without a journal takes ownership as well: allocation bitmaps and
   * inodes are read, changed and written back under it. Its blocks go straight
   * home, see ext3_journal_block(). */
  ext3_journal_state_t *trans = ext3_journal_state(mnt);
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
    /* A signal does not cut the wait short: the caller may be giving back a
     * deleted file's blocks on the way out of a killed process, and any other
     * operation would fail for no reason its program can see. Only a wedged
     * journal lets a signalled waiter go, so that shutdown cannot hang. */
    if (lapic_timer_get_ms() - wait_start >= JOURNAL_SIGNAL_WAIT_MS &&
        thread_has_pending_signal(current)) {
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

/* Called with the lock held, instead of ext3_grant_next(), when the holder
 * leaves without an operation of its own (cancelled waiter, forwarded grant):
 * nobody is left to commit a deferred chain once the lock goes idle. */
static void ext3_forward_grant(ext2_mount_t *mnt, ext3_journal_state_t *trans) {
  if (trans->closed_count && !ext3_has_waiters(trans))
    (void)ext3_commit_closed(mnt, trans);
  ext3_grant_next(trans);
}
