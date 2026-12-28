#include "ext2_block_internal.h"

uint32_t ext2_current_time(void) {
  /* Never touch the CMOS RTC here: rtc_get_timestamp() costs ~50us (eight
   * register reads through ports 0x70/0x71 plus the update-in-progress wait)
   * and this runs on every write/create/mkdir for inode timestamps.  The RTC
   * snapshot taken at boot plus monotonic uptime yields the same
   * second-granularity wall time with no port I/O. */
  return (uint32_t)(rtc_get_boot_timestamp() + lapic_timer_get_ms() / 1000);
}

void ext2_inflight_unlink_locked(ext2_mount_t *mnt,
                                        ext2_inflight_write_t *iw) {
  if (!iw->owner_tid || !iw->count)
    return;
  ext2_inflight_write_t **pp = &mnt->inflight_writes;
  while (*pp && *pp != iw)
    pp = &(*pp)->next;
  if (*pp)
    *pp = iw->next;
  iw->next = NULL;
}

static inline uint32_t ext2_bc_hash(uint64_t num) {
  return (uint32_t)((num * 0x9E3779B97F4A7C15ULL) >> 51) & (EXT2_BC_BUCKETS - 1);
}

static uint32_t ext2_bc_cap(const ext2_mount_t *mnt) {
  uint64_t cap = pmm_get_total_memory() / 100 * EXT2_BC_RAM_PERCENT /
                 mnt->block_size;
  if (cap < 2048)
    cap = 2048; // never below the old fixed cache
  return cap > UINT32_MAX ? UINT32_MAX : (uint32_t)cap;
}

static void ext2_bc_lru_unlink(ext2_mount_t *mnt, ext2_bc_entry_t *e) {
  if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
  else mnt->bc_lru_head = e->lru_next;
  if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
  else mnt->bc_lru_tail = e->lru_prev;
  e->lru_prev = e->lru_next = NULL;
}

static void ext2_bc_lru_push(ext2_mount_t *mnt, ext2_bc_entry_t *e) {
  e->lru_prev = NULL;
  e->lru_next = mnt->bc_lru_head;
  if (mnt->bc_lru_head) mnt->bc_lru_head->lru_prev = e;
  else mnt->bc_lru_tail = e;
  mnt->bc_lru_head = e;
}

/* Caller holds cache_lock.  A hit becomes the most recently used entry. */
static ext2_bc_entry_t *ext2_bc_find_locked(ext2_mount_t *mnt, uint64_t num) {
  for (ext2_bc_entry_t *e = mnt->bc_hash[ext2_bc_hash(num)]; e; e = e->hnext) {
    if (e->num != num)
      continue;
    if (mnt->bc_lru_head != e) {
      ext2_bc_lru_unlink(mnt, e);
      ext2_bc_lru_push(mnt, e);
    }
    return e;
  }
  return NULL;
}

/* Caller holds cache_lock.  The entry joins *to_free (chained through hnext)
 * so the caller can release its memory after dropping the lock. */
void ext2_bc_remove_locked(ext2_mount_t *mnt, ext2_bc_entry_t *e,
                                  ext2_bc_entry_t **to_free) {
  ext2_bc_entry_t **pp = &mnt->bc_hash[ext2_bc_hash(e->num)];
  while (*pp && *pp != e)
    pp = &(*pp)->hnext;
  if (*pp)
    *pp = e->hnext;
  ext2_bc_lru_unlink(mnt, e);
  mnt->bc_count--;
  e->hnext = *to_free;
  *to_free = e;
}

/* Drop any cached image of `num` (caller holds cache_lock). */
void ext2_bc_invalidate_locked(ext2_mount_t *mnt, uint64_t num,
                                      ext2_bc_entry_t **to_free) {
  for (ext2_bc_entry_t *e = mnt->bc_hash[ext2_bc_hash(num)]; e; e = e->hnext) {
    if (e->num == num) {
      ext2_bc_remove_locked(mnt, e, to_free);
      return;
    }
  }
}

/*
 * Publish `src` as the cached image of `num` (caller holds cache_lock).  An
 * existing entry is overwritten in place; otherwise *spare (allocated by the
 * caller outside the lock) is consumed.  Without a spare the block is simply
 * left uncached, which is always safe.  Inserting past the soft cap evicts
 * the least recently used entry into *to_free.
 */
void ext2_bc_store_locked(ext2_mount_t *mnt, uint64_t num,
                                 const void *src, ext2_bc_entry_t **spare,
                                 ext2_bc_entry_t **to_free) {
  ext2_bc_entry_t *e = ext2_bc_find_locked(mnt, num);
  if (!e) {
    if (!spare || !*spare)
      return;
    e = *spare;
    *spare = NULL;
    e->num = num;
    uint32_t h = ext2_bc_hash(num);
    e->hnext = mnt->bc_hash[h];
    mnt->bc_hash[h] = e;
    ext2_bc_lru_push(mnt, e);
    mnt->bc_count++;
    if (mnt->bc_count > ext2_bc_cap(mnt) && mnt->bc_lru_tail != e) {
      ext2_bc_remove_locked(mnt, mnt->bc_lru_tail, to_free);
      mnt->bc_evictions++;
    }
  }
  memcpy(e->data, src, mnt->block_size);
}

/* Allocate outside cache_lock: kmalloc may reclaim file pages and take other
 * filesystem locks (including this cache's shrinker).  Holding an IRQ-masking
 * spinlock across that can freeze readers and the journal owner together. */
static ext2_bc_entry_t *ext2_bc_alloc(ext2_mount_t *mnt) {
  ext2_bc_entry_t *e = kmalloc(sizeof(*e));
  if (!e)
    return NULL;
  /* An exact page through kmalloc needs a second frame for its heap header.
   * This cache already has a descriptor, so keep that bookkeeping here. */
  void *frame = mnt->block_size == PAGE_SIZE ? pmm_alloc_page() : NULL;
  e->data_is_frame = frame != NULL;
  e->data = frame ? (void *)((uint64_t)frame + pmm_get_hhdm_offset())
                  : kmalloc(mnt->block_size);
  if (!e->data) {
    kfree(e);
    return NULL;
  }
  e->hnext = e->lru_prev = e->lru_next = NULL;
  return e;
}

/* Spare entry for a block about to be published, or NULL if it is already
 * cached (a racing insert just leaves the spare unused). */
ext2_bc_entry_t *ext2_bc_spare_for(ext2_mount_t *mnt, uint64_t num) {
  spinlock_acquire(&mnt->cache_lock);
  bool cached = false;
  for (ext2_bc_entry_t *e = mnt->bc_hash[ext2_bc_hash(num)]; e; e = e->hnext)
    if (e->num == num) { cached = true; break; }
  spinlock_release(&mnt->cache_lock);
  return cached ? NULL : ext2_bc_alloc(mnt);
}

/* True when `num` has a cached image equal to `data` and no write to it is in
 * flight: evidence that the home block already holds `data`. */
bool ext2_bc_matches(ext2_mount_t *mnt, uint64_t num, const void *data) {
  spinlock_acquire(&mnt->cache_lock);
  ext2_bc_entry_t *e = ext2_bc_find_locked(mnt, num);
  bool same = e && !EXT2_SEQ(mnt, num)->writes_inflight &&
              memcmp(e->data, data, mnt->block_size) == 0;
  spinlock_release(&mnt->cache_lock);
  return same;
}

/* Free entries chained through hnext; never call with cache_lock held. */
void ext2_bc_free_chain(ext2_bc_entry_t *e) {
  while (e) {
    ext2_bc_entry_t *next = e->hnext;
    if (e->data_is_frame)
      pmm_free_page((void *)((uint64_t)e->data - pmm_get_hhdm_offset()));
    else
      kfree(e->data);
    kfree(e);
    e = next;
  }
}

/* `install` false is for file data: return a cached image if one exists but
 * never add one, since the page cache already holds file contents. */
static int ext2_read_block_impl(ext2_mount_t *mnt, uint64_t block_num,
                                void *buffer, bool install,
                                uint64_t *seq_out) {
  if (seq_out)
    *seq_out = EXT2_NO_SEQ; /* journal-staged and hole images carry none */
  if (!mnt || !buffer || !mnt->block_size)
    return -1;
  if (ext3_journal_read_staged(mnt, block_num, buffer))
    return 0;
  /* Physical block 0 remains the hole/sentinel result used by inode maps.
   * Metadata may still stage its full image there (the >1 KiB superblock). */
  if (block_num == 0) {
    memset(buffer, 0, mnt->block_size);
    return 0;
  }

  /* The active journal transaction keeps the latest metadata image in memory
   * until its commit checkpoint; read-modify-write sequences must see that
   * image even though the home block still holds the pre-transaction copy. */
  uint32_t sectors_per_block = mnt->block_size / 512;
  if (!sectors_per_block || mnt->block_size % 512 ||
      block_num >= mnt->blocks_count ||
      block_num >
          (UINT64_MAX - (sectors_per_block - 1)) / sectors_per_block)
    return -1;

  bool counted_miss = !install; // only metadata lookups feed the hit rate
read_retry:
  spinlock_acquire(&mnt->cache_lock);
  ext2_bc_entry_t *hit = ext2_bc_find_locked(mnt, block_num);
  if (hit) {
    memcpy(buffer, hit->data, mnt->block_size);
    if (!counted_miss)
      mnt->bc_hits++;
    if (seq_out && !EXT2_SEQ(mnt, block_num)->writes_inflight)
      *seq_out = EXT2_SEQ(mnt, block_num)->write_seq;
    spinlock_release(&mnt->cache_lock);
    return 0;
  }
  if (!counted_miss) {
    mnt->bc_misses++;
    counted_miss = true;
  }
  if (EXT2_SEQ(mnt, block_num)->writes_inflight) {
    spinlock_release(&mnt->cache_lock);
    sched_yield();
    goto read_retry;
  }
  uint64_t write_seq = EXT2_SEQ(mnt, block_num)->write_seq;
  spinlock_release(&mnt->cache_lock);

  uint64_t lba     = block_num * sectors_per_block;
  uint32_t sectors = sectors_per_block;
  int err = mnt->dev->read_sectors(mnt->dev, lba, sectors, buffer);
  if (err) {
    static uint32_t err_count;
    if (__atomic_add_fetch(&err_count, 1, __ATOMIC_RELAXED) <= 8) {
      union { uint32_t u; char s[4]; } alias = { .u = (uint32_t)block_num };
      struct thread *ct = sched_get_current();
      kprintf("[EXT2] block %llu read failed: lba=%llu sectors=%u err=%d"
            " ascii='%c%c%c%c' bs=%u nblocks=%llu comm='%s' tid=%u tgid=%u\n",
            (unsigned long long)block_num, (unsigned long long)lba, sectors, err,
            alias.s[0] >= 32 && alias.s[0] < 127 ? alias.s[0] : '.',
            alias.s[1] >= 32 && alias.s[1] < 127 ? alias.s[1] : '.',
            alias.s[2] >= 32 && alias.s[2] < 127 ? alias.s[2] : '.',
            alias.s[3] >= 32 && alias.s[3] < 127 ? alias.s[3] : '.',
            mnt->block_size, (unsigned long long)mnt->blocks_count,
            (ct && ct->comm[0]) ? ct->comm : "?",
            ct ? ct->tid : 0, ct ? ct->tgid : 0);
    }
    return err;
  }

  ext2_bc_entry_t *spare = install ? ext2_bc_alloc(mnt) : NULL;
  ext2_bc_entry_t *to_free = NULL;
  spinlock_acquire(&mnt->cache_lock);
  ext2_bc_entry_t *raced = ext2_bc_find_locked(mnt, block_num);
  if (raced) {
    /* A writer populated this block while the device read was in flight.
     * Keep and return the newer cached version instead of restoring stale data. */
    memcpy(buffer, raced->data, mnt->block_size);
    if (seq_out && !EXT2_SEQ(mnt, block_num)->writes_inflight)
      *seq_out = EXT2_SEQ(mnt, block_num)->write_seq;
  } else {
    if (EXT2_SEQ(mnt, block_num)->write_seq != write_seq ||
        EXT2_SEQ(mnt, block_num)->writes_inflight) {
      /* The disk image may predate a write whose cache entry was evicted.
       * Do not return it or use it as a later metadata RMW's starting image. */
      spinlock_release(&mnt->cache_lock);
      if (spare)
        spare->hnext = NULL;
      ext2_bc_free_chain(spare);
      sched_yield();
      goto read_retry;
    }
    ext2_bc_store_locked(mnt, block_num, buffer, &spare, &to_free);
    if (seq_out)
      *seq_out = write_seq;
  }
  spinlock_release(&mnt->cache_lock);
  if (spare)
    spare->hnext = to_free, to_free = spare;
  ext2_bc_free_chain(to_free);

  return 0;
}

int ext2_read_block(ext2_mount_t *mnt, uint64_t block_num, void *buffer) {
  return ext2_read_block_impl(mnt, block_num, buffer, true, NULL);
}

int ext2_read_block_data(ext2_mount_t *mnt, uint64_t block_num, void *buffer) {
  return ext2_read_block_impl(mnt, block_num, buffer, false, NULL);
}

/* Read a data block and report the write sequence the image belongs to, so a
 * caller can read it early (outside the journal) and check later that no
 * write, allocation or free touched it since. EXT2_NO_SEQ means the image
 * cannot be revalidated (journal-staged, hole, or a write was in flight). */
int ext2_read_block_data_seq(ext2_mount_t *mnt, uint64_t block_num,
                             void *buffer, uint64_t *seq) {
  /* Only partial-write edge blocks use this path. Retain their images for
   * subsequent read-modify-write operations. The normal block write and
   * free paths update or invalidate them under the same sequence lock. */
  return ext2_read_block_impl(mnt, block_num, buffer, true, seq);
}

/* Metadata read with neighbour clustering, for tables read in index order
 * (inode tables, linear directories). A miss reads the aligned
 * EXT2_CLUSTER_BLOCKS window inside
 * [lo, hi) with one request and publishes every neighbour that is not cached,
 * not journal-staged and was not written while the read was in flight; the
 * requested block itself always goes through ext2_read_block's checks. On a
 * small-block filesystem one inode-table block holds only a few inodes, so a
 * directory's worth of lookups otherwise costs one device round trip each
 * (Linux ext4 reads inode_readahead_blks for the same reason). */
#define EXT2_CLUSTER_BLOCKS 32u
int ext2_read_block_clustered(ext2_mount_t *mnt, uint64_t block_num,
                              void *buffer, uint64_t lo, uint64_t hi) {
  if (!mnt || !mnt->dev || !mnt->block_size || block_num < lo ||
      block_num >= hi || hi > mnt->blocks_count ||
      mnt->block_size > PAGE_SIZE)
    return ext2_read_block(mnt, block_num, buffer);

  spinlock_acquire(&mnt->cache_lock);
  bool cached = ext2_bc_find_locked(mnt, block_num) != NULL;
  spinlock_release(&mnt->cache_lock);
  if (cached)
    return ext2_read_block(mnt, block_num, buffer);

  uint64_t first = block_num & ~(uint64_t)(EXT2_CLUSTER_BLOCKS - 1);
  if (first < lo)
    first = lo;
  uint64_t end = first + EXT2_CLUSTER_BLOCKS;
  if (end > hi)
    end = hi;
  uint32_t count = (uint32_t)(end - first);
  if (count < 2)
    return ext2_read_block(mnt, block_num, buffer);

  uint32_t bs = mnt->block_size;
  uint8_t *win = kmalloc_try((size_t)count * bs);
  uint8_t *probe = kmalloc(bs);
  if (!win || !probe) {
    kfree(win);
    kfree(probe);
    return ext2_read_block(mnt, block_num, buffer);
  }

  uint64_t seq[EXT2_CLUSTER_BLOCKS];
  bool usable[EXT2_CLUSTER_BLOCKS];
  for (uint32_t i = 0; i < count; i++)
    usable[i] = !ext3_journal_read_staged(mnt, first + i, probe);
  spinlock_acquire(&mnt->cache_lock);
  for (uint32_t i = 0; i < count; i++) {
    seq[i] = EXT2_SEQ(mnt, first + i)->write_seq;
    if (EXT2_SEQ(mnt, first + i)->writes_inflight)
      usable[i] = false;
  }
  spinlock_release(&mnt->cache_lock);

  uint32_t spb = bs / 512;
  if (mnt->dev->read_sectors(mnt->dev, first * spb, count * spb, win) == 0) {
    for (uint32_t i = 0; i < count; i++) {
      if (!usable[i] || first + i == block_num)
        continue;
      ext2_bc_entry_t *spare = ext2_bc_alloc(mnt);
      if (!spare)
        break;
      ext2_bc_entry_t *to_free = NULL;
      spinlock_acquire(&mnt->cache_lock);
      if (!ext2_bc_find_locked(mnt, first + i) &&
          EXT2_SEQ(mnt, first + i)->write_seq == seq[i] &&
          !EXT2_SEQ(mnt, first + i)->writes_inflight)
        ext2_bc_store_locked(mnt, first + i, win + (size_t)i * bs, &spare,
                             &to_free);
      spinlock_release(&mnt->cache_lock);
      if (spare)
        spare->hnext = to_free, to_free = spare;
      ext2_bc_free_chain(to_free);
    }
    /* Publish the requested block under the same sequence rule; any doubt
     * falls back to the ordinary checked read below. */
    uint32_t i = (uint32_t)(block_num - first);
    if (usable[i]) {
      ext2_bc_entry_t *spare = ext2_bc_alloc(mnt);
      ext2_bc_entry_t *to_free = NULL;
      bool done = false;
      spinlock_acquire(&mnt->cache_lock);
      ext2_bc_entry_t *hit = ext2_bc_find_locked(mnt, block_num);
      if (hit) {
        memcpy(buffer, hit->data, bs);
        done = true;
      } else if (EXT2_SEQ(mnt, block_num)->write_seq == seq[i] &&
                 !EXT2_SEQ(mnt, block_num)->writes_inflight) {
        memcpy(buffer, win + (size_t)i * bs, bs);
        ext2_bc_store_locked(mnt, block_num, buffer, &spare, &to_free);
        mnt->bc_misses++;
        done = true;
      }
      spinlock_release(&mnt->cache_lock);
      if (spare)
        spare->hnext = to_free, to_free = spare;
      ext2_bc_free_chain(to_free);
      if (done) {
        kfree(win);
        kfree(probe);
        return 0;
      }
    }
  }
  kfree(win);
  kfree(probe);
  return ext2_read_block(mnt, block_num, buffer);
}

bool ext2_block_is_cached(ext2_mount_t *mnt, uint64_t block_num) {
  if (!mnt || block_num == 0)
    return false;
  spinlock_acquire(&mnt->cache_lock);
  bool cached = ext2_bc_find_locked(mnt, block_num) != NULL;
  spinlock_release(&mnt->cache_lock);
  return cached;
}

#define EXT2_PREFETCH_MAX 32u
void ext2_prefetch_blocks(ext2_mount_t *mnt, const uint64_t *blocks,
                          uint32_t count) {
  if (!mnt || !mnt->dev || !mnt->block_size || mnt->block_size > PAGE_SIZE ||
      !blocks || count == 0)
    return;

  if (count > EXT2_PREFETCH_MAX)
    count = EXT2_PREFETCH_MAX;

  uint64_t sorted[EXT2_PREFETCH_MAX];
  uint32_t valid_n = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint64_t b = blocks[i];
    if (b == 0 || b >= mnt->blocks_count)
      continue;
    sorted[valid_n++] = b;
  }
  if (valid_n == 0)
    return;

  /* Insertion sort ascending + deduplicate. */
  for (uint32_t i = 1; i < valid_n; i++) {
    uint64_t key = sorted[i];
    uint32_t j = i;
    while (j > 0 && sorted[j - 1] > key) {
      sorted[j] = sorted[j - 1];
      j--;
    }
    sorted[j] = key;
  }
  uint32_t uniq_n = 1;
  for (uint32_t i = 1; i < valid_n; i++) {
    if (sorted[i] != sorted[uniq_n - 1])
      sorted[uniq_n++] = sorted[i];
  }

  uint32_t bs = mnt->block_size;
  uint8_t *probe = kmalloc(bs);
  if (!probe)
    return;

  uint64_t todo[EXT2_PREFETCH_MAX];
  uint64_t seq[EXT2_PREFETCH_MAX];
  uint32_t todo_n = 0;

  for (uint32_t i = 0; i < uniq_n; i++) {
    if (!ext3_journal_read_staged(mnt, sorted[i], probe))
      todo[todo_n++] = sorted[i];
  }
  if (todo_n == 0) {
    kfree(probe);
    return;
  }

  uint32_t keep_n = 0;
  spinlock_acquire(&mnt->cache_lock);
  for (uint32_t i = 0; i < todo_n; i++) {
    uint64_t b = todo[i];
    if (ext2_bc_find_locked(mnt, b) || EXT2_SEQ(mnt, b)->writes_inflight)
      continue;
    todo[keep_n] = b;
    seq[keep_n] = EXT2_SEQ(mnt, b)->write_seq;
    keep_n++;
  }
  spinlock_release(&mnt->cache_lock);

  kfree(probe);
  if (keep_n == 0)
    return;

  uint8_t *buf = kmalloc_try((size_t)keep_n * bs);
  if (!buf)
    return;

  struct block_io_req reqs[EXT2_PREFETCH_MAX];
  uint32_t req_start[EXT2_PREFETCH_MAX];
  uint32_t req_blocks[EXT2_PREFETCH_MAX];
  uint32_t nreqs = 0;
  uint32_t spb = bs / 512;

  for (uint32_t i = 0; i < keep_n;) {
    uint32_t run = 1;
    while (i + run < keep_n && todo[i + run] == todo[i + run - 1] + 1)
      run++;
    reqs[nreqs].lba = todo[i] * spb;
    reqs[nreqs].count = run * spb;
    reqs[nreqs].buf = buf + (size_t)i * bs;
    reqs[nreqs].result = -1;
    req_start[nreqs] = i;
    req_blocks[nreqs] = run;
    nreqs++;
    i += run;
  }

  block_read_batch(mnt->dev, reqs, nreqs);

  for (uint32_t r = 0; r < nreqs; r++) {
    if (reqs[r].result != 0)
      continue;
    uint32_t base = req_start[r];
    for (uint32_t k = 0; k < req_blocks[r]; k++) {
      uint32_t idx = base + k;
      uint64_t b = todo[idx];
      ext2_bc_entry_t *spare = ext2_bc_alloc(mnt);
      if (!spare)
        break;
      ext2_bc_entry_t *to_free = NULL;
      spinlock_acquire(&mnt->cache_lock);
      if (!ext2_bc_find_locked(mnt, b) &&
          EXT2_SEQ(mnt, b)->write_seq == seq[idx] &&
          !EXT2_SEQ(mnt, b)->writes_inflight) {
        ext2_bc_store_locked(mnt, b, buf + (size_t)idx * bs, &spare, &to_free);
      }
      spinlock_release(&mnt->cache_lock);
      if (spare)
        spare->hnext = to_free, to_free = spare;
      ext2_bc_free_chain(to_free);
    }
  }

  kfree(buf);
}

/* True if nothing wrote, allocated or freed `block_num` since its image was
 * read under `seq`. Sequences are per hash bucket, so a write to another
 * block in the bucket also reports a change; that only costs a reread. */
bool ext2_block_seq_unchanged(ext2_mount_t *mnt, uint64_t block_num,
                              uint64_t seq) {
  if (!mnt || seq == EXT2_NO_SEQ)
    return false;
  spinlock_acquire(&mnt->cache_lock);
  bool same = EXT2_SEQ(mnt, block_num)->write_seq == seq &&
              !EXT2_SEQ(mnt, block_num)->writes_inflight;
  spinlock_release(&mnt->cache_lock);
  return same;
}

/* A partial final block would normally go through ext2_read_block_data.
 * Coalesce it with the preceding full blocks only on a cache miss. If the
 * tail races a writer, discard the speculative image and use the ordinary
 * path, including its staged-image and short-read handling. */
bool ext2_try_read_tail(ext2_mount_t *mnt, uint64_t first, uint32_t count,
                        uint8_t *scratch) {
  if (count < 2 || first >= mnt->blocks_count ||
      count > mnt->blocks_count - first)
    return false;
  uint64_t last = first + count - 1;
  uint32_t sectors = mnt->block_size / 512;
  if (!sectors || last > (UINT64_MAX - (sectors - 1)) / sectors ||
      ext3_journal_read_staged(mnt, last, scratch))
    return false;

  spinlock_acquire(&mnt->cache_lock);
  bool busy = EXT2_SEQ(mnt, last)->writes_inflight ||
              ext2_bc_find_locked(mnt, last);
  uint64_t seq = EXT2_SEQ(mnt, last)->write_seq;
  spinlock_release(&mnt->cache_lock);
  if (busy || mnt->dev->read_sectors(mnt->dev, first * sectors,
                                     count * sectors, scratch))
    return false;
  return ext2_block_seq_unchanged(mnt, last, seq);
}

/* An optional phase pointer belongs to the owning journal transaction. It
 * exposes which part of the home write is stalled without a new mount layout. */
static int ext2_write_block_impl(ext2_mount_t *mnt, uint64_t block_num,
                                 const void *buffer, const char **phase,
                                 const char *const stages[4], bool cache_new) {
  if (!mnt || mnt->read_only || !buffer ||
      !mnt->block_size || block_num >= mnt->blocks_count ||
      mnt->block_size % 512 || !mnt->dev ||
      !mnt->dev->write_sectors)
    return -1;
  uint32_t sectors = mnt->block_size / 512;
  if (!sectors || block_num > (UINT64_MAX - (sectors - 1)) / sectors)
    return -1;

  if (phase) *phase = stages[0];
  ext2_bc_entry_t *spare = cache_new ? ext2_bc_spare_for(mnt, block_num) : NULL;
  ext2_bc_entry_t *to_free = NULL;
  ext2_inflight_write_t iw = {
      .owner_tid = ext2_current_tid(),
      .count = 1,
      .blocks = { block_num },
  };
  if (phase) *phase = stages[1];
  sched_hold_enter(); /* iw is on this stack and other threads see it */
  spinlock_acquire(&mnt->cache_lock);
  EXT2_SEQ(mnt, block_num)->write_seq++;
  EXT2_SEQ(mnt, block_num)->writes_inflight++;
  ext2_inflight_link_locked(mnt, &iw);
  ext2_bc_store_locked(mnt, block_num, buffer, &spare, &to_free);
  spinlock_release(&mnt->cache_lock);
  if (spare)
    spare->hnext = to_free, to_free = spare;
  ext2_bc_free_chain(to_free);
  to_free = NULL;

  uint64_t lba = block_num * sectors;
  if (phase) *phase = stages[2];
  int err = mnt->dev->write_sectors(mnt->dev, lba, sectors, buffer);
  if (phase) *phase = stages[3];
  spinlock_acquire(&mnt->cache_lock);
  ext2_inflight_unlink_locked(mnt, &iw);
  EXT2_SEQ(mnt, block_num)->write_seq++;
  EXT2_SEQ(mnt, block_num)->writes_inflight--;
  if (err)
    ext2_bc_invalidate_locked(mnt, block_num, &to_free);
  spinlock_release(&mnt->cache_lock);
  sched_hold_exit();
  ext2_bc_free_chain(to_free);
  return err;
}

int ext2_write_block_traced(ext2_mount_t *mnt, uint64_t block_num,
                            const void *buffer, const char **phase,
                            const char *const stages[4]) {
  return ext2_write_block_impl(mnt, block_num, buffer, phase, stages, true);
}

/* File data and journal-area blocks: refresh a cached image, never add one.
 * `phase`/`stages` may be NULL. */
int ext2_write_block_nocache(ext2_mount_t *mnt, uint64_t block_num,
                             const void *buffer, const char **phase,
                             const char *const stages[4]) {
  static const char *const none[4] = {"", "", "", ""};
  return ext2_write_block_impl(mnt, block_num, buffer, phase,
                               stages ? stages : none, false);
}

int ext2_write_block_phase(ext2_mount_t *mnt, uint64_t block_num,
                           const void *buffer, const char **phase) {
  static const char *const stages[4] = {
      "metadata-home-cache-alloc", "metadata-home-cache-publish",
      "metadata-home-io", "metadata-home-cache-finish"};
  return ext2_write_block_traced(mnt, block_num, buffer, phase, stages);
}

int ext2_write_block(ext2_mount_t *mnt, uint64_t block_num,
                     const void *buffer) {
  return ext2_write_block_phase(mnt, block_num, buffer, NULL);
}

/* Publish and version every member before issuing a bounded contiguous data
 * transfer. Even colliding readers must detect writes across cache eviction.
 * Journal ownership serializes filesystem writers, as for write_block(). */
int ext2_write_blocks(ext2_mount_t *mnt, uint64_t first, uint32_t count,
                      const void *buffer) {
  if (!mnt || mnt->read_only || !buffer || !mnt->dev ||
      !mnt->dev->write_sectors ||
      !first || !count || count > EXT2_WRITE_RUN_MAX || !mnt->block_size ||
      mnt->block_size % 512 || first >= mnt->blocks_count ||
      count > mnt->blocks_count - first)
    return -1;
  uint32_t sectors_per_block = mnt->block_size / 512;
  uint64_t request_sectors = (uint64_t)count * sectors_per_block;
  if (!sectors_per_block ||
      first > (UINT64_MAX - (request_sectors - 1)) / sectors_per_block)
    return -1;
  /* File data runs (ext4 writes, fallocate zeroing) refresh blocks that are
   * already cached but never add new ones: caching data here would fill the
   * metadata cache with file contents the page cache already holds. */
  ext2_bc_entry_t *to_free = NULL;
  ext2_inflight_write_t iw = {
      .owner_tid = ext2_current_tid(),
      .count = count,
      .first = first,
  };
  sched_hold_enter(); /* iw is on this stack and other threads see it */
  spinlock_acquire(&mnt->cache_lock);
  for (uint32_t i = 0; i < count; i++) {
    EXT2_SEQ(mnt, first + i)->write_seq++;
    EXT2_SEQ(mnt, first + i)->writes_inflight++;
    ext2_bc_store_locked(mnt, first + i, (const uint8_t *)buffer +
                         (size_t)i * mnt->block_size, NULL, &to_free);
  }
  ext2_inflight_link_locked(mnt, &iw);
  spinlock_release(&mnt->cache_lock);
  int err = mnt->dev->write_sectors(mnt->dev,
      first * sectors_per_block, (uint32_t)request_sectors, buffer);
  spinlock_acquire(&mnt->cache_lock);
  ext2_inflight_unlink_locked(mnt, &iw);
  for (uint32_t i = 0; i < count; i++) {
    EXT2_SEQ(mnt, first + i)->write_seq++;
    EXT2_SEQ(mnt, first + i)->writes_inflight--;
    if (err)
      ext2_bc_invalidate_locked(mnt, first + i, &to_free);
  }
  spinlock_release(&mnt->cache_lock);
  sched_hold_exit();
  ext2_bc_free_chain(to_free);
  return err;
}
