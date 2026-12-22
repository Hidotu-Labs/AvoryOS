#include "ext2_internal.h"
#include "apic/lapic_timer.h"
#include "drivers/timer/rtc.h"
#include <ascension/fs/ext4/ext4_extent.h>
#include "console/klog.h"
#include <ascension/sched/sched.h>

uint32_t ext2_current_time(void) {
  /* Never touch the CMOS RTC here: rtc_get_timestamp() costs ~50us (eight
   * register reads through ports 0x70/0x71 plus the update-in-progress wait)
   * and this runs on every write/create/mkdir for inode timestamps.  The RTC
   * snapshot taken at boot plus monotonic uptime yields the same
   * second-granularity wall time with no port I/O. */
  return (uint32_t)(rtc_get_boot_timestamp() + lapic_timer_get_ms() / 1000);
}

#include <ascension/mm/pmm.h>

#define EXT2_SEQ(mnt, num) (&(mnt)->bc_seq[(num) % EXT2_SEQ_BUCKETS])

static uint32_t ext2_current_tid(void) {
  struct thread *cur = sched_get_current();
  return cur ? cur->tid : 0;
}

static void ext2_inflight_link_locked(ext2_mount_t *mnt,
                                      ext2_inflight_write_t *iw) {
  if (!iw->owner_tid || !iw->count)
    return;
  iw->next = mnt->inflight_writes;
  mnt->inflight_writes = iw;
}

static void ext2_inflight_unlink_locked(ext2_mount_t *mnt,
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
static void ext2_bc_remove_locked(ext2_mount_t *mnt, ext2_bc_entry_t *e,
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
static void ext2_bc_invalidate_locked(ext2_mount_t *mnt, uint64_t num,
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
static void ext2_bc_store_locked(ext2_mount_t *mnt, uint64_t num,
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
static ext2_bc_entry_t *ext2_bc_spare_for(ext2_mount_t *mnt, uint64_t num) {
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
static void ext2_bc_free_chain(ext2_bc_entry_t *e) {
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
  uint8_t *win = kmalloc((size_t)count * bs);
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

  uint8_t *buf = kmalloc((size_t)keep_n * bs);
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
      !first || !count || count > 32 || !mnt->block_size ||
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
  };
  for (uint32_t i = 0; i < count; i++)
    iw.blocks[i] = first + i;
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
  ext2_bc_free_chain(to_free);
  return err;
}

/* Scattered variant of ext2_write_blocks(): every member is an independent
 * full block, staged through one device batch when the driver supports it.
 * The same cache publication/versioning contract applies, per block.  Members
 * must name distinct blocks: batching does not order completions. */
#define EXT2_BLOCK_BATCH_MAX 32u

static int ext2_write_blocks_batch_impl(ext2_mount_t *mnt,
                                        ext2_block_write_t *entries,
                                        uint32_t count, bool cache_new) {
  if (!mnt || mnt->read_only || !entries || !count ||
      count > EXT2_BLOCK_BATCH_MAX ||
      !mnt->dev || !mnt->dev->write_sectors || !mnt->block_size ||
      mnt->block_size % 512)
    return -1;
  uint32_t sectors_per_block = mnt->block_size / 512;

  struct block_io_req reqs[EXT2_BLOCK_BATCH_MAX];
  for (uint32_t i = 0; i < count; i++) {
    entries[i].result = -1;
    if (!entries[i].buffer ||
      entries[i].block_num >= mnt->blocks_count ||
      entries[i].block_num >
          (UINT64_MAX - (sectors_per_block - 1)) / sectors_per_block)
      return -1;
    reqs[i].lba = entries[i].block_num * sectors_per_block;
    reqs[i].count = sectors_per_block;
    reqs[i].buf = (void *)entries[i].buffer;
    reqs[i].result = -1;
  }

  /* Batch members are independent full-block writes. Sort an index, not
   * the caller's entries, and merge adjacent disk blocks even in a mixed
   * batch (including the superblock at block zero). No journal phase is
   * reordered: this only groups writes already submitted as one batch. */
  uint8_t order[EXT2_BLOCK_BATCH_MAX];
  for (uint32_t i = 0; i < count; i++) {
    order[i] = (uint8_t)i;
    uint32_t j = i;
    while (j && entries[order[j - 1]].block_num >
                    entries[order[j]].block_num) {
      uint8_t temp = order[j];
      order[j] = order[j - 1];
      order[j - 1] = temp;
      j--;
    }
  }
  bool mergeable = false;
  for (uint32_t i = 1; i < count; i++)
    if (entries[order[i]].block_num == entries[order[i - 1]].block_num + 1)
      mergeable = true;
  uint8_t *gathered = mergeable && mnt->block_size <= (128u * 1024u) / count
                          ? kmalloc((size_t)count * mnt->block_size) : NULL;
  uint8_t first_member[EXT2_BLOCK_BATCH_MAX], members[EXT2_BLOCK_BATCH_MAX];
  uint32_t request_count = count;
  if (gathered) {
    request_count = 0;
    for (uint32_t i = 0; i < count;) {
      uint32_t end = i + 1;
      while (end < count && entries[order[end]].block_num ==
                               entries[order[end - 1]].block_num + 1)
        end++;
      first_member[request_count] = (uint8_t)i;
      members[request_count] = (uint8_t)(end - i);
      struct block_io_req *req = &reqs[request_count++];
      req->lba = entries[order[i]].block_num * sectors_per_block;
      req->count = (end - i) * sectors_per_block;
      req->buf = (void *)entries[order[i]].buffer;
      req->result = -1;
      if (end - i > 1) {
        for (uint32_t j = i; j < end; j++)
          memcpy(gathered + (size_t)j * mnt->block_size,
                 entries[order[j]].buffer, mnt->block_size);
        req->buf = gathered + (size_t)i * mnt->block_size;
      }
      i = end;
    }
  }
  ext2_bc_entry_t *spares[EXT2_BLOCK_BATCH_MAX];
  ext2_bc_entry_t *to_free = NULL;
  for (uint32_t i = 0; i < count; i++)
    spares[i] = cache_new ? ext2_bc_spare_for(mnt, entries[i].block_num) : NULL;

  ext2_inflight_write_t iw = {
      .owner_tid = ext2_current_tid(),
      .count = count,
  };
  for (uint32_t i = 0; i < count; i++)
    iw.blocks[i] = entries[i].block_num;

  spinlock_acquire(&mnt->cache_lock);
  for (uint32_t i = 0; i < count; i++) {
    EXT2_SEQ(mnt, entries[i].block_num)->write_seq++;
    EXT2_SEQ(mnt, entries[i].block_num)->writes_inflight++;
    ext2_bc_store_locked(mnt, entries[i].block_num, entries[i].buffer,
                         &spares[i], &to_free);
  }
  ext2_inflight_link_locked(mnt, &iw);
  spinlock_release(&mnt->cache_lock);
  for (uint32_t i = 0; i < count; i++)
    if (spares[i])
      spares[i]->hnext = to_free, to_free = spares[i];
  ext2_bc_free_chain(to_free);
  to_free = NULL;

  block_write_batch(mnt->dev, reqs, request_count);
  if (gathered) {
    for (uint32_t i = 0; i < request_count; i++)
      for (uint32_t j = first_member[i]; j < first_member[i] + members[i]; j++)
        entries[order[j]].result = reqs[i].result ? -1 : 0;
  } else {
    for (uint32_t i = 0; i < count; i++)
      entries[i].result = reqs[i].result ? -1 : 0;
  }
  kfree(gathered);

  spinlock_acquire(&mnt->cache_lock);
  ext2_inflight_unlink_locked(mnt, &iw);
  for (uint32_t i = 0; i < count; i++) {
    EXT2_SEQ(mnt, entries[i].block_num)->write_seq++;
    EXT2_SEQ(mnt, entries[i].block_num)->writes_inflight--;
    if (entries[i].result != 0)
      ext2_bc_invalidate_locked(mnt, entries[i].block_num, &to_free);
  }
  spinlock_release(&mnt->cache_lock);
  ext2_bc_free_chain(to_free);

  for (uint32_t i = 0; i < count; i++)
    if (entries[i].result != 0)
      return -1;
  return 0;
}

int ext2_write_blocks_batch(ext2_mount_t *mnt, ext2_block_write_t *entries,
                            uint32_t count) {
  return ext2_write_blocks_batch_impl(mnt, entries, count, true);
}

/* Journal payloads: written once per transaction slot and read back only by
 * replay, so they must not displace metadata in the cache. */
int ext2_write_blocks_batch_nocache(ext2_mount_t *mnt,
                                    ext2_block_write_t *entries,
                                    uint32_t count) {
  return ext2_write_blocks_batch_impl(mnt, entries, count, false);
}

int ext2_write_superblock(ext2_mount_t *mnt) {
  if (!mnt || mnt->read_only)
    return -30;
  if (!mnt->dev || !mnt->dev->read_sectors || mnt->block_size < 1024 ||
      mnt->block_size % 512)
    return -1;
  uint8_t *buf = kmalloc(mnt->block_size);
  if (!buf)
    return -1;
  uint64_t superblock_block = 1024 / mnt->block_size;
  uint32_t superblock_offset = 1024 % mnt->block_size;
  uint32_t sectors_per_block = mnt->block_size / 512;
  int err;
  if (superblock_block == 0) {
    if (ext3_journal_read_staged(mnt, superblock_block, buf)) {
      err = 0;
    } else {
      err = mnt->dev->read_sectors(mnt->dev, 0, sectors_per_block, buf);
    }
  } else {
    err = ext2_read_block(mnt, superblock_block, buf);
  }
  if (err) {
    kfree(buf);
    return -1;
  }
  ext2_sb_set_blocks_count(&mnt->sb, mnt->blocks_count);
  ext2_sb_set_free_blocks_count(&mnt->sb, mnt->free_blocks_count);
  ext2_sb_set_reserved_blocks_count(&mnt->sb, mnt->reserved_blocks_count);
  memcpy(buf + superblock_offset, &mnt->sb, sizeof(ext2_superblock_t));
  err = ext3_journal_block(mnt, superblock_block, buf);
  kfree(buf);
  return err;
}

static int ext2_sync_bgdt_raw(ext2_mount_t *mnt) {
  if (!mnt || !mnt->bgdt || !mnt->bgdt_raw || !mnt->bgdt_desc_size)
    return -1;
  size_t copy_size = mnt->bgdt_desc_size;
  if (copy_size > sizeof(ext2_bgd_t))
    copy_size = sizeof(ext2_bgd_t);
  for (uint32_t i = 0; i < mnt->groups_count; i++)
    memcpy(mnt->bgdt_raw + (size_t)i * mnt->bgdt_desc_size,
           &mnt->bgdt[i], copy_size);
  return 0;
}

int ext2_write_bgdt(ext2_mount_t *mnt) {
  if (!mnt || mnt->read_only)
    return -30;
  if (ext2_sync_bgdt_raw(mnt) != 0)
    return -1;
  uint64_t bgdt_block = (uint64_t)mnt->sb.s_first_data_block + 1;
  uint64_t bgdt_size = (uint64_t)mnt->groups_count * mnt->bgdt_desc_size;
  uint64_t alloc_size = (bgdt_size + mnt->block_size - 1) /
                        mnt->block_size * mnt->block_size;
  if (alloc_size > SIZE_MAX || alloc_size / mnt->block_size > UINT32_MAX)
    return -1;
  uint32_t blocks_needed = (uint32_t)(alloc_size / mnt->block_size);

  uint8_t *tmp = kmalloc((size_t)alloc_size);
  if (!tmp)
    return -1;

  memcpy(tmp, mnt->bgdt_raw, (size_t)alloc_size);

  for (uint32_t i = 0; i < blocks_needed; i++) {
    int err = ext3_journal_block(mnt, bgdt_block + i,
                                 tmp + i * mnt->block_size);
    if (err) {
      kfree(tmp);
      return -1;
    }
  }

  kfree(tmp);
  return 0;
}

/*
 * Lazy bgdt/superblock writeback.
 *
 * A single block allocation used to rewrite the complete group-descriptor
 * table *and* the superblock, each inside its own journal transaction, so
 * creating a 1 MiB file rewrote the same counters hundreds of times.  The
 * allocators now only adjust the in-memory copies and set a dirty flag;
 * ext3_journal_stop() calls ext2_flush_metadata() once per transaction, which
 * keeps the crash-recovery guarantees (the bgdt/superblock blocks are added
 * to the same descriptor as the bitmap change) while collapsing the writes.
 *
 * Snapshot dirty descriptor-block indexes under cache_lock. Marks made during
 * a flush remain pending; only affected blocks are written unless the bounded
 * list overflows or a previous flush failed, which triggers a full-table retry.
 */
void ext2_mark_metadata_dirty(ext2_mount_t *mnt) {
  if (!mnt)
    return;
  spinlock_acquire(&mnt->cache_lock);
  mnt->bgdt_all_dirty = true;
  mnt->metadata_dirty = true;
  spinlock_release(&mnt->cache_lock);
}

void ext2_mark_group_dirty(ext2_mount_t *mnt, uint32_t group) {
  if (!mnt || group >= mnt->groups_count)
    return;
  uint32_t block = (uint32_t)((uint64_t)group * mnt->bgdt_desc_size /
                              mnt->block_size);
  spinlock_acquire(&mnt->cache_lock);
  mnt->metadata_dirty = true;
  if (!mnt->bgdt_all_dirty) {
    uint32_t i;
    for (i = 0; i < mnt->dirty_bgd_count; i++)
      if (mnt->dirty_bgd_blocks[i] == block)
        break;
    if (i == mnt->dirty_bgd_count) {
      if (i < EXT2_DIRTY_BGD_MAX)
        mnt->dirty_bgd_blocks[mnt->dirty_bgd_count++] = block;
      else
        mnt->bgdt_all_dirty = true;
    }
  }
  spinlock_release(&mnt->cache_lock);
}

int ext2_flush_metadata(ext2_mount_t *mnt) {
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return 0;
  uint32_t dirty[EXT2_DIRTY_BGD_MAX];
  spinlock_acquire(&mnt->cache_lock);
  if (!mnt->metadata_dirty) {
    spinlock_release(&mnt->cache_lock);
    return 0;
  }
  bool all = mnt->bgdt_all_dirty;
  uint32_t count = mnt->dirty_bgd_count;
  memcpy(dirty, mnt->dirty_bgd_blocks, count * sizeof(uint32_t));
  mnt->metadata_dirty = false;
  mnt->bgdt_all_dirty = false;
  mnt->dirty_bgd_count = 0;
  spinlock_release(&mnt->cache_lock);

  int result = 0;
  if (all) {
    result = ext2_write_bgdt(mnt);
  } else if (count) {
    uint8_t *buf = kmalloc(mnt->block_size);
    if (!buf) {
      result = -1;
    } else {
      if (ext2_sync_bgdt_raw(mnt) != 0) {
        result = -1;
      }
      uint64_t size = (uint64_t)mnt->groups_count * mnt->bgdt_desc_size;
      uint64_t first = (uint64_t)mnt->sb.s_first_data_block + 1;
      for (uint32_t i = 0; i < count && result == 0; i++) {
        uint64_t offset = (uint64_t)dirty[i] * mnt->block_size;
        uint64_t bytes = size - offset;
        if (bytes > mnt->block_size)
          bytes = mnt->block_size;
        memset(buf, 0, mnt->block_size);
        memcpy(buf, mnt->bgdt_raw + offset, (size_t)bytes);
        result = ext3_journal_block(mnt, first + dirty[i], buf);
      }
      kfree(buf);
    }
  }
  if (result == 0)
    result = ext2_write_superblock(mnt);
  if (result != 0)
    ext2_mark_metadata_dirty(mnt); /* Retain dirty state for retry after error. */
  return result;
}

#define EXT2_INODE_STACK_BUF_MAX 4096

int ext2_read_inode(ext2_mount_t *mnt, uint32_t inode_num,
                    ext2_inode_t *out) {
  if (inode_num == 0)
    return -1;
  /* Mount-time validation should guarantee this; re-check so a bogus
   * superblock can never make the offset memcpy below overrun the
   * block buffer (or divide by zero). */
  if (!mnt || !mnt->block_size || !mnt->inodes_per_group ||
      mnt->inode_size < sizeof(ext2_inode_t) ||
      (mnt->inode_size & (mnt->inode_size - 1)) ||
      mnt->inode_size > mnt->block_size)
    return -1;

  uint32_t slot = inode_num & (EXT2_ICACHE_SLOTS - 1);
  spinlock_acquire(&mnt->icache_lock);
  if (mnt->icache[slot].valid && mnt->icache[slot].inode_num == inode_num) {
    memcpy(out, &mnt->icache[slot].inode, sizeof(ext2_inode_t));
    spinlock_release(&mnt->icache_lock);
    return 0;
  }
  spinlock_release(&mnt->icache_lock);

  uint32_t group  = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index  = (inode_num - 1) % mnt->inodes_per_group;

  if (group >= mnt->groups_count)
    return -1;

  uint64_t inode_table_block    = ext2_bgd_inode_table(&mnt->bgdt[group]);
  uint64_t byte_offset_in_table = (uint64_t)index * mnt->inode_size;
  uint64_t block_offset         = byte_offset_in_table / mnt->block_size;
  uint32_t offset_within_block  = (uint32_t)(byte_offset_in_table % mnt->block_size);

  uint8_t stack_buf[EXT2_INODE_STACK_BUF_MAX];
  bool heap_used = (mnt->block_size > EXT2_INODE_STACK_BUF_MAX);
  uint8_t *block_buf = heap_used ? kmalloc(mnt->block_size) : stack_buf;
  if (!block_buf)
    return -1;

  uint64_t table_blocks =
      ((uint64_t)mnt->inodes_per_group * mnt->inode_size + mnt->block_size - 1) /
      mnt->block_size;
  int err = ext2_read_block_clustered(mnt, inode_table_block + block_offset,
                                      block_buf, inode_table_block,
                                      inode_table_block + table_blocks);
  if (err) {
    if (heap_used) kfree(block_buf);
    return -1;
  }

  memcpy(out, block_buf + offset_within_block, sizeof(ext2_inode_t));
  if (heap_used) kfree(block_buf);

  spinlock_acquire(&mnt->icache_lock);
  mnt->icache[slot].inode_num = inode_num;
  mnt->icache[slot].valid = true;
  memcpy(&mnt->icache[slot].inode, out, sizeof(ext2_inode_t));
  spinlock_release(&mnt->icache_lock);
  return 0;
}

static int ext2_write_inode_in_transaction(ext2_mount_t *mnt, uint32_t inode_num,
                                          const ext2_inode_t *inode) {
  if (inode_num == 0)
    return -1;
  if (!mnt || !mnt->block_size || !mnt->inodes_per_group ||
      mnt->inode_size < sizeof(ext2_inode_t) ||
      (mnt->inode_size & (mnt->inode_size - 1)) ||
      mnt->inode_size > mnt->block_size)
    return -1;

  uint32_t group  = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index  = (inode_num - 1) % mnt->inodes_per_group;

  if (group >= mnt->groups_count)
    return -1;

  uint64_t inode_table_block    = ext2_bgd_inode_table(&mnt->bgdt[group]);
  uint64_t byte_offset_in_table = (uint64_t)index * mnt->inode_size;
  uint64_t block_offset         = byte_offset_in_table / mnt->block_size;
  uint32_t offset_within_block  = (uint32_t)(byte_offset_in_table % mnt->block_size);

  uint8_t stack_buf[EXT2_INODE_STACK_BUF_MAX];
  bool heap_used = (mnt->block_size > EXT2_INODE_STACK_BUF_MAX);
  uint8_t *block_buf = heap_used ? kmalloc(mnt->block_size) : stack_buf;
  if (!block_buf)
    return -1;

  int err = ext2_read_block(mnt, inode_table_block + block_offset, block_buf);
  if (err) {
    if (heap_used) kfree(block_buf);
    return -1;
  }

  memcpy(block_buf + offset_within_block, inode, sizeof(ext2_inode_t));
  err = ext3_journal_block(mnt, inode_table_block + block_offset, block_buf);
  if (heap_used) kfree(block_buf);
  if (err == 0) {
    uint32_t slot = inode_num & (EXT2_ICACHE_SLOTS - 1);
    spinlock_acquire(&mnt->icache_lock);
    mnt->icache[slot].inode_num = inode_num;
    mnt->icache[slot].valid = true;
    memcpy(&mnt->icache[slot].inode, inode, sizeof(ext2_inode_t));
    spinlock_release(&mnt->icache_lock);

    uint32_t eslot = inode_num & (EXT4_ECACHE_SLOTS - 1);
    spinlock_acquire(&mnt->ecache_lock);
    if (mnt->ecache[eslot].valid && mnt->ecache[eslot].inode_num == inode_num)
      mnt->ecache[eslot].valid = false;
    spinlock_release(&mnt->ecache_lock);
  }
  return err;
}

int ext2_write_inode(ext2_mount_t *mnt, uint32_t inode_num,
                     const ext2_inode_t *inode) {
  if (!mnt || !inode || inode_num == 0)
    return -1;
  /* An inode-table block contains several independent files. Every caller,
   * including post-create chown/chmod, must own the transaction before reading
   * that block or it can overwrite a neighbor initialized by another CPU. */
  if (ext3_journal_start(mnt) != 0)
    return -1;
  int result = ext2_write_inode_in_transaction(mnt, inode_num, inode);
  int stop_result = ext3_journal_stop(mnt);
  return result != 0 ? result : stop_result;
}

uint64_t ext2_get_block_num(ext2_mount_t *mnt, ext2_inode_t *inode,
                            uint32_t logical_block) {
  if (inode->i_flags & EXT4_EXTENTS_FL)
    return ext4_get_block_num(mnt, inode, logical_block);
  uint32_t ptrs_per_block = mnt->block_size / 4;

  if (logical_block < EXT2_DIRECT_BLOCKS) {
    uint32_t result = inode->i_block[logical_block];
    if (result != 0 && result >= mnt->blocks_count) {
      union { uint32_t u; char s[4]; } alias = { .u = result };
      struct thread *ct = sched_get_current();
      kprintf("[EXT2] bad direct block: logical=%u result=%u ascii='%c%c%c%c'"
            " i_block0=%u i_block1=%u nblocks=%llu comm='%s' tid=%u\n",
            logical_block, result,
            alias.s[0] >= 32 && alias.s[0] < 127 ? alias.s[0] : '.',
            alias.s[1] >= 32 && alias.s[1] < 127 ? alias.s[1] : '.',
            alias.s[2] >= 32 && alias.s[2] < 127 ? alias.s[2] : '.',
            alias.s[3] >= 32 && alias.s[3] < 127 ? alias.s[3] : '.',
            inode->i_block[0], inode->i_block[1],
            (unsigned long long)mnt->blocks_count,
            (ct && ct->comm[0]) ? ct->comm : "?",
            ct ? ct->tid : 0);
    }
    return result;
  }

  logical_block -= EXT2_DIRECT_BLOCKS;

  if (logical_block < ptrs_per_block) {
    if (inode->i_block[12] == 0)
      return 0;
    uint32_t *indirect = kmalloc(mnt->block_size);
    if (!indirect)
      return 0;
    ext2_read_block(mnt, inode->i_block[12], indirect);
    uint32_t result = indirect[logical_block];
    kfree(indirect);
    return result;
  }

  logical_block -= ptrs_per_block;

  if (logical_block < ptrs_per_block * ptrs_per_block) {
    if (inode->i_block[13] == 0)
      return 0;
    uint32_t *dindirect = kmalloc(mnt->block_size);
    if (!dindirect)
      return 0;
    ext2_read_block(mnt, inode->i_block[13], dindirect);
    uint32_t indirect_block = dindirect[logical_block / ptrs_per_block];
    kfree(dindirect);
    if (indirect_block == 0)
      return 0;
    uint32_t *indirect = kmalloc(mnt->block_size);
    if (!indirect)
      return 0;
    ext2_read_block(mnt, indirect_block, indirect);
    uint32_t result = indirect[logical_block % ptrs_per_block];
    kfree(indirect);
    return result;
  }

  logical_block -= ptrs_per_block * ptrs_per_block;

  if (logical_block <
      (uint64_t)ptrs_per_block * ptrs_per_block * ptrs_per_block) {
    if (inode->i_block[14] == 0)
      return 0;
    uint32_t *tindirect = kmalloc(mnt->block_size);
    if (!tindirect)
      return 0;
    ext2_read_block(mnt, inode->i_block[14], tindirect);

    uint32_t idx1          = logical_block / (ptrs_per_block * ptrs_per_block);
    uint32_t rem           = logical_block % (ptrs_per_block * ptrs_per_block);
    uint32_t dindirect_blk = tindirect[idx1];
    kfree(tindirect);
    if (dindirect_blk == 0)
      return 0;

    uint32_t *dindirect = kmalloc(mnt->block_size);
    if (!dindirect)
      return 0;
    ext2_read_block(mnt, dindirect_blk, dindirect);

    uint32_t idx2           = rem / ptrs_per_block;
    uint32_t indirect_block = dindirect[idx2];
    kfree(dindirect);
    if (indirect_block == 0)
      return 0;

    uint32_t *indirect = kmalloc(mnt->block_size);
    if (!indirect)
      return 0;
    ext2_read_block(mnt, indirect_block, indirect);
    uint32_t result = indirect[rem % ptrs_per_block];
    kfree(indirect);
    return result;
  }

  return 0;
}

/* Decode a plain-inode pointer path. At most three pointer blocks are
 * needed; keep arithmetic wide for the triple-indirect capacity. */
static int ext2_pointer_path(ext2_mount_t *mnt, uint32_t logical,
                              uint32_t *root, uint32_t indices[3]) {
  uint64_t ptrs = mnt->block_size / sizeof(uint32_t);
  if (!ptrs)
    return -1;
  if (logical < EXT2_DIRECT_BLOCKS) {
    *root = logical;
    return 0;
  }
  uint64_t offset = logical - EXT2_DIRECT_BLOCKS;
  for (uint32_t depth = 1; depth <= 3; depth++) {
    uint64_t capacity = ptrs;
    for (uint32_t n = 1; n < depth; n++) capacity *= ptrs;
    if (offset < capacity) {
      *root = 11 + depth;
      for (uint32_t n = 0; n < depth; n++) {
        capacity /= ptrs;
        indices[n] = (uint32_t)(offset / capacity);
        offset %= capacity;
      }
      return (int)depth;
    }
    offset -= capacity;
  }
  return -1;
}

/* Unlike the legacy hole-or-error lookup, writes must not allocate a new
 * data block when an existing indirect block could not be read. */
int ext2_get_block_num_checked(ext2_mount_t *mnt, ext2_inode_t *inode,
                                uint32_t logical, uint64_t *out) {
  if (!mnt || !inode || !out || (inode->i_flags & EXT4_EXTENTS_FL))
    return -1;
  *out = 0;
  uint32_t root, indices[3];
  int depth = ext2_pointer_path(mnt, logical, &root, indices);
  if (depth < 0)
    return -1;
  uint32_t block = inode->i_block[root];
  uint32_t *buf = depth ? kmalloc(mnt->block_size) : NULL;
  if (depth && !buf)
    return -1;
  int result = 0;
  for (int level = 0; level < depth && block; level++) {
    if (block >= mnt->blocks_count || ext2_read_block(mnt, block, buf) != 0) {
      result = -1;
      break;
    }
    block = buf[indices[level]];
  }
  if (block >= mnt->blocks_count && block)
    result = -1;
  if (!result)
    *out = block;
  kfree(buf);
  return result;
}

int ext2_set_block_num(ext2_mount_t *mnt, ext2_inode_t *inode,
                       uint32_t logical, uint64_t disk_block) {
  if (!mnt || !inode || (inode->i_flags & EXT4_EXTENTS_FL) ||
      disk_block > UINT32_MAX ||
      (disk_block && disk_block >= mnt->blocks_count))
    return -1;
  uint32_t root, indices[3];
  int depth = ext2_pointer_path(mnt, logical, &root, indices);
  if (depth < 0)
    return -1;
  if (!depth) {
    inode->i_block[root] = disk_block;
    return 0;
  }
  uint32_t *buf = kmalloc(mnt->block_size);
  if (!buf)
    return -1;
  uint32_t block = inode->i_block[root];
  int result = -1;
  if (!block) {
    block = ext2_alloc_block(mnt);
    if (!block)
      goto done;
    memset(buf, 0, mnt->block_size);
    if (ext2_write_block(mnt, block, buf) != 0)
      goto done;
    inode->i_block[root] = block;
  }
  for (int level = 0; level < depth; level++) {
    if (block >= mnt->blocks_count || ext2_read_block(mnt, block, buf) != 0)
      goto done;
    uint32_t index = indices[level];
    if (level == depth - 1) {
      buf[index] = disk_block;
      result = ext3_journal_block(mnt, block, buf);
      goto done;
    }
    uint32_t child = buf[index];
    if (!child) {
      child = ext2_alloc_block(mnt);
      if (!child)
        goto done;
      /* Publish a pointer only after its new block has been initialized. */
      uint32_t *zero = kmalloc(mnt->block_size);
      if (!zero)
        goto done;
      memset(zero, 0, mnt->block_size);
      int error = ext2_write_block(mnt, child, zero);
      kfree(zero);
      if (error)
        goto done;
      buf[index] = child;
      if (ext3_journal_block(mnt, block, buf) != 0)
        goto done;
    }
    block = child;
  }
done:
  kfree(buf);
  return result;
}

/* Scan one group's bitmap for a free block, journal it as used and return its
 * block number (0 when the group is full).  The bitmap buffer is provided by
 * the caller and reused across groups.  start_bit is only meaningful for the
 * group containing the allocation goal: it makes the scan wrap within that
 * group so the search still starts near the goal. */
static uint64_t ext2_alloc_in_group(ext2_mount_t *mnt, uint32_t g,
                                    uint32_t start_bit, uint8_t *bitmap,
                                    uint32_t max_blocks, uint32_t *run_count,
                                    bool allow_large_blocks) {
  if (ext2_read_block(mnt, ext2_bgd_block_bitmap(&mnt->bgdt[g]), bitmap) != 0)
    return 0;

  uint32_t blocks_in_group = mnt->sb.s_blocks_per_group;
  if (blocks_in_group > mnt->block_size * 8u)
    return 0;
  uint64_t alloc_limit = mnt->blocks_count;
  if (allow_large_blocks &&
      (mnt->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)) {
    if (alloc_limit > (1ULL << 48))
      alloc_limit = 1ULL << 48;
  } else if (alloc_limit > (1ULL << 32)) {
    /* Legacy inode block maps store each physical block in 32 bits. */
    alloc_limit = 1ULL << 32;
  }
  uint64_t group_start = (uint64_t)mnt->sb.s_first_data_block +
                         (uint64_t)g * mnt->sb.s_blocks_per_group;
  if (group_start >= alloc_limit)
    return 0;
  uint64_t remaining = alloc_limit - group_start;
  if (remaining < blocks_in_group)
    blocks_in_group = (uint32_t)remaining;

  /* Two windows: [start_bit, end) then [0, start_bit).  With start_bit == 0
   * the second pass is empty. */
  for (int pass = 0; pass < 2; pass++) {
    uint32_t b0 = (pass == 0) ? start_bit : 0;
    uint32_t b1 = (pass == 0) ? blocks_in_group : start_bit;
    if (b1 > blocks_in_group)
      b1 = blocks_in_group;

    for (uint32_t b = b0; b < b1; b++) {
      uint32_t byte_idx = b / 8;
      uint8_t bit_mask = (uint8_t)(1u << (b % 8));
      if (bitmap[byte_idx] & bit_mask)
        continue;

      /* Reserve a contiguous run in one bitmap image. Never join across
       * the group boundary, wrap window, or an already allocated bit. */
      uint32_t count = 1;
      while (count < max_blocks && b + count < b1 &&
             !(bitmap[(b + count) / 8] & (1u << ((b + count) % 8))))
        count++;
      for (uint32_t n = 0; n < count; n++)
        bitmap[(b + n) / 8] |= (uint8_t)(1u << ((b + n) % 8));
      uint64_t bitmap_block = ext2_bgd_block_bitmap(&mnt->bgdt[g]);
      if (ext3_journal_block(mnt, bitmap_block, bitmap) != 0)
        return 0;

      uint32_t group_free = ext2_bgd_free_blocks(&mnt->bgdt[g]);
      ext2_bgd_set_free_blocks(&mnt->bgdt[g],
          group_free > count ? group_free - count : 0);
      mnt->free_blocks_count = mnt->free_blocks_count > count
                                   ? mnt->free_blocks_count - count : 0;
      ext2_mark_group_dirty(mnt, g);

      uint64_t allocated_block = (uint64_t)mnt->sb.s_first_data_block +
                                 (uint64_t)g * mnt->sb.s_blocks_per_group + b;
      ext2_bc_entry_t *stale = NULL;
      spinlock_acquire(&mnt->cache_lock);
      for (uint32_t n = 0; n < count; n++) {
        EXT2_SEQ(mnt, allocated_block + n)->write_seq++;
        ext2_bc_invalidate_locked(mnt, allocated_block + n, &stale);
      }
      spinlock_release(&mnt->cache_lock);
      ext2_bc_free_chain(stale);
      *run_count = count;
      return allocated_block;
    }
  }

  return 0;
}

static uint64_t ext2_alloc_run_hint_limit(ext2_mount_t *mnt, uint64_t goal,
                                           uint32_t max_blocks,
                                           uint32_t *run_count,
                                           bool allow_large_blocks) {
  if (!mnt || !run_count || !max_blocks || !mnt->groups_count)
    return 0;
  *run_count = 0;
  if (ext3_journal_start(mnt) != 0)
    return 0;
  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap) {
    ext3_journal_stop(mnt);
    return 0;
  }

  uint32_t start_group = 0;
  uint32_t start_bit = 0;

  if (goal >= mnt->sb.s_first_data_block && goal < mnt->blocks_count) {
    uint64_t rel = goal - mnt->sb.s_first_data_block;
    uint64_t goal_group = rel / mnt->sb.s_blocks_per_group;
    start_bit = (uint32_t)(rel % mnt->sb.s_blocks_per_group);
    if (goal_group >= mnt->groups_count) {
      start_group = 0;
      start_bit = 0;
    } else {
      start_group = (uint32_t)goal_group;
    }
  }

  uint64_t allocated = 0;

  /* Fast path: trust the in-memory group counters and start at the goal's
   * group. */
  for (uint32_t i = 0; i < mnt->groups_count && !allocated; i++) {
    uint32_t g = (start_group + i) % mnt->groups_count;
    if (ext2_bgd_free_blocks(&mnt->bgdt[g]) == 0)
      continue;
    allocated = ext2_alloc_in_group(mnt, g, i == 0 ? start_bit : 0, bitmap,
                                     max_blocks, run_count,
                                     allow_large_blocks);
  }

  /* Slow path: an interrupted write or journal replay can leave a group's
   * free counter stale at 0 while its bitmap still has free blocks.  Ignore
   * the counters for those groups and make one full pass so a filesystem with
   * free space can still allocate. */
  for (uint32_t g = 0; g < mnt->groups_count && !allocated; g++) {
    if (ext2_bgd_free_blocks(&mnt->bgdt[g]) != 0)
      continue; /* already covered by the fast path */
    allocated = ext2_alloc_in_group(mnt, g, 0, bitmap, max_blocks, run_count,
                                     allow_large_blocks);
  }

  if (ext3_journal_stop(mnt) != 0) {
    allocated = 0;
    *run_count = 0;
  }
  kfree(bitmap);
  return allocated;
}

uint64_t ext2_alloc_run_hint(ext2_mount_t *mnt, uint64_t goal,
                              uint32_t max_blocks, uint32_t *run_count) {
  return ext2_alloc_run_hint_limit(mnt, goal, max_blocks, run_count, true);
}

uint64_t ext2_alloc_run_hint_low(ext2_mount_t *mnt, uint64_t goal,
                                  uint32_t max_blocks, uint32_t *run_count) {
  return ext2_alloc_run_hint_limit(mnt, goal, max_blocks, run_count, false);
}

uint64_t ext2_alloc_block_hint(ext2_mount_t *mnt, uint64_t goal) {
  uint32_t count;
  return ext2_alloc_run_hint_low(mnt, goal, 1, &count);
}

uint64_t ext2_alloc_block(ext2_mount_t *mnt) {
  return ext2_alloc_block_hint(mnt, 0);
}

uint64_t ext2_alloc_block_extent_hint(ext2_mount_t *mnt, uint64_t goal) {
  uint32_t count;
  return ext2_alloc_run_hint(mnt, goal, 1, &count);
}

uint64_t ext2_alloc_block_extent(ext2_mount_t *mnt) {
  return ext2_alloc_block_extent_hint(mnt, 0);
}

uint32_t ext2_alloc_inode(ext2_mount_t *mnt) {
  if (!mnt || mnt->read_only)
    return 0;
  ext3_journal_start(mnt);
  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap) {
    ext3_journal_stop(mnt);
    return 0;
  }

  for (uint32_t g = 0; g < mnt->groups_count; g++) {
    if (ext2_bgd_free_inodes(&mnt->bgdt[g]) == 0)
      continue;

    uint64_t inode_bitmap = ext2_bgd_inode_bitmap(&mnt->bgdt[g]);
    ext2_read_block(mnt, inode_bitmap, bitmap);

    for (uint32_t i = 0; i < mnt->inodes_per_group; i++) {
      uint32_t byte_idx = i / 8;
      uint8_t  bit_mask = 1 << (i % 8);
      if (!(bitmap[byte_idx] & bit_mask)) {
        bitmap[byte_idx] |= bit_mask;
        ext3_journal_block(mnt, inode_bitmap, bitmap);

        ext2_bgd_set_free_inodes(&mnt->bgdt[g],
            ext2_bgd_free_inodes(&mnt->bgdt[g]) - 1);
        mnt->sb.s_free_inodes_count--;
        ext2_mark_group_dirty(mnt, g);

        ext3_journal_stop(mnt);
        kfree(bitmap);
        return g * mnt->inodes_per_group + i + 1;
      }
    }
  }

  ext3_journal_stop(mnt);
  kfree(bitmap);
  return 0;
}

int ext2_free_block(ext2_mount_t *mnt, uint64_t block_num) {
  if (!mnt || mnt->read_only)
    return -30;
  if (block_num == 0)
    return -1;

  if (block_num < mnt->sb.s_first_data_block || block_num >= mnt->blocks_count)
    return -1;
  uint64_t adjusted = block_num - mnt->sb.s_first_data_block;
  uint64_t group64  = adjusted / mnt->sb.s_blocks_per_group;
  if (group64 >= mnt->groups_count)
    return -1;
  uint32_t group    = (uint32_t)group64;
  uint32_t index    = (uint32_t)(adjusted % mnt->sb.s_blocks_per_group);

  if (group >= mnt->groups_count)
    return -1;

  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap)
    return -1;

  /* The bitmap read-modify-write and counter update must be serialized with
   * the allocator; journal ownership does that (it nests for callers that
   * already hold it). */
  if (ext3_journal_start(mnt) != 0) {
    kfree(bitmap);
    return -1;
  }
  uint64_t bitmap_block = ext2_bgd_block_bitmap(&mnt->bgdt[group]);
  if (ext2_read_block(mnt, bitmap_block, bitmap) != 0) {
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -5;
  }

  uint32_t byte_idx = index / 8;
  uint8_t  bit_mask = 1 << (index % 8);
  if (!(bitmap[byte_idx] & bit_mask)) {
    /* Double free.  Counting it anyway inflated the group's free counter
     * past the group size; 32-byte descriptors keep only its low 16 bits on
     * disk, so e2fsck then saw groups "with 65473 free" and full bitmaps. */
    static uint32_t double_frees;
    if (__atomic_add_fetch(&double_frees, 1, __ATOMIC_RELAXED) <= 16)
      kprintf("[EXT2] double free of block %llu (group %u) caller=%p\n",
            (unsigned long long)block_num, group,
            __builtin_return_address(0));
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -1;
  }
  bitmap[byte_idx] &= ~bit_mask;

  ext3_journal_block(mnt, bitmap_block, bitmap);
  kfree(bitmap);
  /* Its staged metadata image (extent/index/directory/indirect block) must
   * not outlive the free: the block may be file data from the next alloc. */
  ext3_journal_forget(mnt, block_num);

  ext2_bc_entry_t *stale = NULL;
  spinlock_acquire(&mnt->cache_lock);
  EXT2_SEQ(mnt, block_num)->write_seq++;
  ext2_bc_invalidate_locked(mnt, block_num, &stale);
  spinlock_release(&mnt->cache_lock);
  ext2_bc_free_chain(stale);

  ext2_bgd_set_free_blocks(&mnt->bgdt[group],
      ext2_bgd_free_blocks(&mnt->bgdt[group]) + 1);
  mnt->free_blocks_count++;
  ext2_mark_group_dirty(mnt, group);
  ext3_journal_stop(mnt);
  return 0;
}

int ext2_free_inode(ext2_mount_t *mnt, uint32_t inode_num) {
  if (!mnt || mnt->read_only)
    return -30;
  if (inode_num == 0)
    return -1;

  uint32_t group = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index = (inode_num - 1) % mnt->inodes_per_group;

  if (group >= mnt->groups_count)
    return -1;

  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap)
    return -1;

  if (ext3_journal_start(mnt) != 0) {
    kfree(bitmap);
    return -1;
  }
  uint64_t inode_bitmap = ext2_bgd_inode_bitmap(&mnt->bgdt[group]);
  if (ext2_read_block(mnt, inode_bitmap, bitmap) != 0) {
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -5;
  }

  uint32_t byte_idx = index / 8;
  uint8_t  bit_mask = 1 << (index % 8);
  if (!(bitmap[byte_idx] & bit_mask)) {
    /* Same counter-inflation hazard as a double block free. */
    static uint32_t double_frees;
    if (__atomic_add_fetch(&double_frees, 1, __ATOMIC_RELAXED) <= 16)
      kprintf("[EXT2] double free of inode %u caller=%p\n", inode_num,
            __builtin_return_address(0));
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -1;
  }
  bitmap[byte_idx] &= ~bit_mask;

  ext3_journal_block(mnt, inode_bitmap, bitmap);
  kfree(bitmap);

  ext2_bgd_set_free_inodes(&mnt->bgdt[group],
      ext2_bgd_free_inodes(&mnt->bgdt[group]) + 1);
  mnt->sb.s_free_inodes_count++;
  ext2_mark_group_dirty(mnt, group);
  ext3_journal_stop(mnt);
  return 0;
}

void ext2_free_indirect(ext2_mount_t *mnt, uint64_t indirect_block) {
  if (indirect_block == 0)
    return;
  uint32_t *ptrs = kmalloc(mnt->block_size);
  if (!ptrs)
    return;
  ext2_read_block(mnt, indirect_block, ptrs);
  uint32_t ptrs_per_block = mnt->block_size / 4;
  for (uint32_t i = 0; i < ptrs_per_block; i++) {
    if (ptrs[i])
      ext2_free_block(mnt, ptrs[i]);
  }
  kfree(ptrs);
  ext2_free_block(mnt, indirect_block);
}

void ext2_free_dindirect(ext2_mount_t *mnt, uint64_t dindirect_block) {
  if (dindirect_block == 0)
    return;
  uint32_t *ptrs = kmalloc(mnt->block_size);
  if (!ptrs)
    return;
  ext2_read_block(mnt, dindirect_block, ptrs);
  uint32_t ptrs_per_block = mnt->block_size / 4;
  for (uint32_t i = 0; i < ptrs_per_block; i++) {
    if (ptrs[i])
      ext2_free_indirect(mnt, ptrs[i]);
  }
  kfree(ptrs);
  ext2_free_block(mnt, dindirect_block);
}

void ext2_free_tindirect(ext2_mount_t *mnt, uint64_t tindirect_block) {
  if (tindirect_block == 0)
    return;
  uint32_t *ptrs = kmalloc(mnt->block_size);
  if (!ptrs)
    return;
  ext2_read_block(mnt, tindirect_block, ptrs);
  uint32_t ptrs_per_block = mnt->block_size / 4;
  for (uint32_t i = 0; i < ptrs_per_block; i++) {
    if (ptrs[i])
      ext2_free_dindirect(mnt, ptrs[i]);
  }
  kfree(ptrs);
  ext2_free_block(mnt, tindirect_block);
}

void ext2_free_all_blocks(ext2_mount_t *mnt, ext2_inode_t *inode) {
  if (ext4_inode_has_extents(inode)) {
    ext4_extent_free_all(mnt, inode);
    return;
  }
  if ((inode->i_mode & 0xF000) == EXT2_S_IFLNK && inode->i_blocks == 0) {
    memset(inode->i_block, 0, sizeof(inode->i_block));
    inode->i_size = 0;
    return;
  }
  for (int i = 0; i < EXT2_DIRECT_BLOCKS; i++) {
    if (inode->i_block[i]) {
      ext2_free_block(mnt, inode->i_block[i]);
      inode->i_block[i] = 0;
    }
  }
  if (inode->i_block[12]) {
    ext2_free_indirect(mnt, inode->i_block[12]);
    inode->i_block[12] = 0;
  }
  if (inode->i_block[13]) {
    ext2_free_dindirect(mnt, inode->i_block[13]);
    inode->i_block[13] = 0;
  }
  if (inode->i_block[14]) {
    ext2_free_tindirect(mnt, inode->i_block[14]);
    inode->i_block[14] = 0;
  }
  inode->i_blocks = 0;
  inode->i_size   = 0;
}

extern ext2_mount_t *ext2_active_mounts;
extern spinlock_t ext2_mounts_lock;

size_t ext2_buffer_cache_total_kb(void) {
  size_t total_kb = 0;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m; m = m->next) {
    spinlock_acquire(&m->cache_lock);
    uint32_t count = m->bc_count;
    spinlock_release(&m->cache_lock);
    total_kb += (size_t)count * (m->block_size / 1024);
  }
  spinlock_release(&ext2_mounts_lock);
  return total_kb;
}

/* Cumulative metadata-cache statistics over every mounted ext2/3/4. */
void ext2_buffer_cache_stats(uint64_t *hits, uint64_t *misses,
                             uint64_t *evictions, uint64_t *entries) {
  *hits = *misses = *evictions = *entries = 0;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m; m = m->next) {
    spinlock_acquire(&m->cache_lock);
    *hits += m->bc_hits;
    *misses += m->bc_misses;
    *evictions += m->bc_evictions;
    *entries += m->bc_count;
    spinlock_release(&m->cache_lock);
  }
  spinlock_release(&ext2_mounts_lock);
}

/* Release up to max_buffers least recently used images.  Write ordering is
 * tracked in bc_seq, so any entry may go, including one with a write in
 * flight: a later miss then simply waits for that write. */
size_t ext2_buffer_cache_shrink(size_t max_buffers) {
  if (max_buffers == 0)
    max_buffers = 64;

  size_t total_freed = 0;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m && total_freed < max_buffers; m = m->next) {
    /* Lock-held batches of 32 keep IRQ-masked sections short. */
    for (;;) {
      ext2_bc_entry_t *to_free = NULL;
      uint32_t batch = 0;
      spinlock_acquire(&m->cache_lock);
      while (m->bc_lru_tail && batch < 32 && total_freed + batch < max_buffers) {
        ext2_bc_remove_locked(m, m->bc_lru_tail, &to_free);
        batch++;
      }
      spinlock_release(&m->cache_lock);
      ext2_bc_free_chain(to_free);
      total_freed += batch;
      if (batch < 32 || total_freed >= max_buffers)
        break;
    }
  }
  spinlock_release(&ext2_mounts_lock);

  return total_freed;
}

/* Release any in-flight write markers left behind by a thread killed mid-I/O
 * so readers hashing to the same bc_seq bucket do not spin forever. */
void ext2_release_inflight_writes(uint32_t tid) {
  if (!tid)
    return;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m; m = m->next) {
    ext2_bc_entry_t *to_free = NULL;
    spinlock_acquire(&m->cache_lock);
    ext2_inflight_write_t **pp = &m->inflight_writes;
    while (*pp) {
      ext2_inflight_write_t *iw = *pp;
      if (iw->owner_tid != tid) {
        pp = &iw->next;
        continue;
      }
      *pp = iw->next;
      iw->next = NULL;
      for (uint32_t i = 0; i < iw->count; i++) {
        uint64_t b = iw->blocks[i];
        EXT2_SEQ(m, b)->write_seq++;
        if (EXT2_SEQ(m, b)->writes_inflight > 0)
          EXT2_SEQ(m, b)->writes_inflight--;
        ext2_bc_invalidate_locked(m, b, &to_free);
      }
    }
    spinlock_release(&m->cache_lock);
    ext2_bc_free_chain(to_free);
  }
  spinlock_release(&ext2_mounts_lock);
}
