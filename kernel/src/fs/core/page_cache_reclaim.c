#include "page_cache_internal.h"
#define VFS_PC_TRIM_PERIOD_MS 5000u
static uint64_t vfs_pc_stat_writeback_pages;

// Frees up to `target` clean, unmapped page-cache pages owned by files
// mapped into the CURRENT process, then by dentry-cached files. Bounded and
// allocation-free: node pointers are collected on the stack under a try-locked
// mm->lock (skipped when contended, e.g. OOM inside mmap while holding it),
// each pinned with vfs_node_tryref and released with vfs_close after reclaim.
static size_t mm_file_cache_reclaim_mapped(size_t target) {
  if (!target)
    return 0;

#define MM_RECLAIM_MAX_NODES 32u
  struct thread *t = sched_get_current();
  if (!t || !t->mm)
    return vfs_dentry_reclaim_pages(target);
  if (!spinlock_try_acquire(&t->mm->lock))
    return vfs_dentry_reclaim_pages(target);

  vfs_node_t *nodes[MM_RECLAIM_MAX_NODES];
  uint32_t n = 0;

  // In-order walk of the VMA interval tree, deduped (one file often backs
  // several VMAs: .text/.rodata/.data). Recursion depth is the AVL height
  // (~log N); iterative to avoid stack blowup on a degenerate tree.
  struct vma *stack[64];
  int sp = 0;
  struct vma *cur = t->mm->vmas.root;
  while (cur || sp > 0) {
    while (cur) {
      if (sp >= 64)
        break;
      stack[sp++] = cur;
      cur = cur->left;
    }
    if (sp == 0)
      break;
    if (sp >= 64 && cur) // degenerate: give up rather than overflow
      break;
    cur = stack[--sp];
    struct vma *v = cur;
    cur = cur->right;
    vfs_node_t *node = (vfs_node_t *)v->file_node;
    if (!node || n >= MM_RECLAIM_MAX_NODES)
      continue;
    if (!vfs_node_is_alive(node) || !((node->flags & FS_PAGE_CACHE) || (v->flags & MAP_PAGECACHE)))
      continue;
    bool dup = false;
    for (uint32_t i = 0; i < n; i++) {
      if (nodes[i] == node) {
        dup = true;
        break;
      }
    }
    if (dup)
      continue;
    if (!vfs_node_tryref(node))
      continue;
    nodes[n++] = node;
  }
  spinlock_release(&t->mm->lock);

  size_t reclaimed = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (reclaimed < target)
      reclaimed += vfs_cache_reclaim(nodes[i], target - reclaimed);
    /* Every collected node is pinned, including those beyond the target. */
    vfs_close(nodes[i]);
  }
  if (reclaimed < target)
    reclaimed += vfs_dentry_reclaim_pages(target - reclaimed);
  return reclaimed;
#undef MM_RECLAIM_MAX_NODES
}

/* Pages a scan must free per millisecond to be worth its time. */
#define VFS_PC_GOOD_PAGES_PER_MS 64u
#define VFS_PC_NS_PER_MS 1000000u
#define DIRECT_REST_FACTOR 9u
#define DIRECT_REST_MAX_NS (250ULL * VFS_PC_NS_PER_MS)
static uint64_t direct_rest_until_ns;
static uint32_t direct_scanning;

// Looks at every cached page if it has to, however little the last scan found.
// For callers that fail, or kill a program, when nothing is freed.
size_t mm_file_cache_reclaim_now(size_t target) {
  if (!target)
    return 0;
  uint64_t start = lapic_timer_get_ns();
  size_t reclaimed = vfs_pc_walk(target, VFS_PC_WALK_CLEAN);
  if (reclaimed < target)
    reclaimed += mm_file_cache_reclaim_mapped(target - reclaimed);
  uint64_t end = lapic_timer_get_ns();
  uint64_t took = end > start ? end - start : 0;
  if (reclaimed < target &&
      reclaimed < took * VFS_PC_GOOD_PAGES_PER_MS / VFS_PC_NS_PER_MS) {
    uint64_t rest = took * DIRECT_REST_FACTOR;
    __atomic_store_n(&direct_rest_until_ns,
                     end + (rest < DIRECT_REST_MAX_NS ? rest : DIRECT_REST_MAX_NS),
                     __ATOMIC_RELAXED);
  }
  return reclaimed;
}

/* Reclaim by a thread that needs memory itself. When most cached pages belong
 * to running programs, a scan looks at all of them and frees next to nothing,
 * and every thread short of memory started its own: Chromium spent more time
 * here than on its work. So one thread scans at a time, and after a poor scan
 * nobody does for nine times as long as it took. */
size_t mm_file_cache_reclaim(size_t target) {
  if (target == (size_t)-1)
    return mm_file_cache_reclaim_now(target);
  if (!target ||
      lapic_timer_get_ns() <
          __atomic_load_n(&direct_rest_until_ns, __ATOMIC_RELAXED) ||
      __atomic_exchange_n(&direct_scanning, 1, __ATOMIC_ACQUIRE))
    return 0;
  size_t reclaimed = mm_file_cache_reclaim_now(target);
  __atomic_store_n(&direct_scanning, 0, __ATOMIC_RELEASE);
  return reclaimed;
}

/* Background idle trim. Runs on its own kernel thread. Each pass releases the
 * clean pages of files nothing has touched for VFS_PC_IDLE_MS, so a file read
 * once does not stay resident until memory runs out. While at least a quarter
 * of memory is free the pass is skipped: the pages cost nothing there, and
 * dropping them only sends the next use of the file back to the disk. */
static void vfs_pc_trim_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    sched_prepare_sleep(self, lapic_timer_get_ticks() + VFS_PC_TRIM_PERIOD_MS);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    sched_update_load(); /* due every 5 s as well */
    extern size_t unix_trim_idle_buffers(void);
    unix_trim_idle_buffers();
    size_t free_pages = pmm_get_free_pages_including_pcp();
    size_t usable = pmm_get_usable_memory() / PAGE_SIZE;
    /* Under an eighth, also unmap what programs left unused, only as much as
     * is missing. This keeps room for a program start without a rush of
     * reclaim. The walk below releases those pages if their file is idle. */
    if (free_pages < usable / 8)
      vmm_unmap_cold_file_pages(usable / 8 - free_pages, VFS_PC_IDLE_MS);
    if (free_pages < usable / 4)
      vfs_pc_walk((size_t)-1, VFS_PC_WALK_IDLE);
  }
}

void vfs_pc_trim_init(void) {
  if (!sched_create_kernel_thread(vfs_pc_trim_worker, NULL, true))
    kprintf("%s", ("[VFS] idle page-cache trim off: no worker thread\n"));
}

/* ── kswapd: pressure-driven background reclaim ──────────────────────────
 *
 * The buddy allocator wakes this thread when free memory drops under the low
 * watermark. A pass releases clean cache from registered files until free
 * memory reaches the high watermark. If the clean cache is exhausted and
 * memory is still low, the pass writes dirty pages back, so the next pass can
 * release them. Slab shrinking runs only under the low mark. A periodic
 * writeback pass keeps dirty data from waiting on memory pressure. Nothing
 * here runs in an allocation path. */
#define KSWAPD_POLL_MS 250u
#define KSWAPD_COLD_MS 3000u /* mapped file pages unused this long may go */
#define KSWAPD_PRESSURE_MS 5u
#define KSWAPD_LOG_INTERVAL_MS 1000u
#define KSWAPD_WRITEBACK_PERIOD_MS 3600000u /* DIAGNOSTIC: pass disabled, revert */

static size_t kswapd_high_pages;
static struct thread *kswapd_thread;
static uint32_t kswapd_wanted;
/* The last pass was not worth its cost: sleep the back-off out. */
static bool kswapd_backing_off;
static uint64_t kswapd_passes;
static uint64_t kswapd_pages_reclaimed;
static uint64_t kswapd_last_log_ms;

static void kswapd_wake(void) {
  struct thread *d = __atomic_load_n(&kswapd_thread, __ATOMIC_ACQUIRE);
  if (!d)
    return;
  if (__atomic_exchange_n(&kswapd_wanted, 1, __ATOMIC_ACQ_REL))
    return;
  /* Below the low mark every allocation comes here. Waking a kswapd that has
   * nothing to reclaim would run one full scan after another ahead of all
   * programs. */
  if (__atomic_load_n(&kswapd_backing_off, __ATOMIC_ACQUIRE))
    return;
  sched_wakeup(d);
}

static void kswapd_log(size_t free_pages, const char *what) {
  uint64_t now = lapic_timer_get_ms();
  if (now - kswapd_last_log_ms < KSWAPD_LOG_INTERVAL_MS)
    return;
  kswapd_last_log_ms = now;
  kprintf("[KSWAPD] %s: free=%llu low=%llu high=%llu passes=%llu reclaimed=%llu\n",
        what, (unsigned long long)free_pages,
        (unsigned long long)kswapd_low_pages,
        (unsigned long long)kswapd_high_pages,
        (unsigned long long)kswapd_passes,
        (unsigned long long)kswapd_pages_reclaimed);
}

/* Set once free memory falls under the low mark; cleared when it reaches the
 * high mark. In between, kswapd keeps reclaiming, so it doesn't stop just
 * above the low mark. */
static bool kswapd_active;

/* Pressure work that is expensive and machine-wide is rate-limited. A pass
 * runs every 5 ms under pressure; doing a full dirty-page writeback (every
 * registered file synced to NVMe) and a shrink of every slab cache on each of
 * those passes turned sustained pressure into back-to-back I/O storms: ~1 s
 * desktop stalls, and vCPUs parked in NVMe doorbell exits long enough to hold
 * TLB shootdowns for hundreds of ms. */
#define KSWAPD_PRESSURE_WRITEBACK_MS 1000u
#define KSWAPD_SHRINK_INTERVAL_MS 100u
/* Unproductive passes back off exponentially up to the idle poll period:
 * anonymous memory is zram's job, and rescanning every file each 5 ms while
 * no clean cache exists only burns CPU and file-list locks. */
#define KSWAPD_BACKOFF_MAX_MS KSWAPD_POLL_MS
/* A pass can look at every cached page, and most belong to running programs. If
 * it frees fewer pages per millisecond than this, the scan costs more than it
 * gives, so kswapd rests for a multiple of the time the pass took. */
#define KSWAPD_GOOD_PAGES_PER_MS 64u
#define KSWAPD_NS_PER_MS 1000000u
#define KSWAPD_REST_FACTOR 9u     /* a tenth of one CPU */
#define KSWAPD_REST_FACTOR_LOW 3u /* below half the low mark */

static uint64_t kswapd_last_pressure_writeback_ms;
static uint64_t kswapd_last_shrink_ms;
static uint64_t kswapd_last_gpu_shrink_ms;
static uint32_t kswapd_backoff_ms = KSWAPD_PRESSURE_MS;

/* Returns the pages this pass released. */
static size_t kswapd_pass(void) {
  size_t free_pages = pmm_get_free_pages_including_pcp();
  if (free_pages >= kswapd_high_pages) {
    kswapd_active = false;
    return 0;
  }
  kswapd_passes++;

  /* GPU buffers that programs marked as purgeable, and the drivers' pools of
   * free pages. Nothing has to be read back for them, so they go before files.
   * The drivers walk all their buffers, hence the interval. */
  uint64_t gpu_now = lapic_timer_get_ms();
  if (linuxkpi_shrink_background &&
      gpu_now - kswapd_last_gpu_shrink_ms >= KSWAPD_SHRINK_INTERVAL_MS) {
    kswapd_last_gpu_shrink_ms = gpu_now;
    linuxkpi_shrink_background(kswapd_high_pages - free_pages);
    /* Count what came back, not what the drivers say. */
    size_t now_free = pmm_get_free_pages_including_pcp();
    if (now_free > free_pages)
      kswapd_pages_reclaimed += now_free - free_pages;
    free_pages = now_free;
  }

  size_t reclaimed = 0;
  if (free_pages < kswapd_high_pages)
    reclaimed = vfs_pc_walk(kswapd_high_pages - free_pages, VFS_PC_WALK_QUICK);
  free_pages = pmm_get_free_pages_including_pcp();
  if (!reclaimed && free_pages < kswapd_low_pages) {
    reclaimed = vfs_pc_walk(kswapd_high_pages - free_pages, VFS_PC_WALK_CLEAN);
    free_pages = pmm_get_free_pages_including_pcp();
  }
  /* The unmapped cache was not enough: unmap file pages that programs stopped
   * using, then release those. */
  if (free_pages < kswapd_high_pages &&
      vmm_unmap_cold_file_pages(kswapd_high_pages - free_pages,
                                KSWAPD_COLD_MS)) {
    reclaimed += vfs_pc_walk(kswapd_high_pages - free_pages, VFS_PC_WALK_CLEAN);
    free_pages = pmm_get_free_pages_including_pcp();
  }
  if (free_pages < kswapd_high_pages && ramdisk_reclaim_pages)
    reclaimed += ramdisk_reclaim_pages(kswapd_high_pages - free_pages);
  kswapd_pages_reclaimed += reclaimed;

  free_pages = pmm_get_free_pages_including_pcp();
  if (free_pages < kswapd_low_pages) {
    uint64_t now = lapic_timer_get_ms();
    if (now - kswapd_last_shrink_ms >= KSWAPD_SHRINK_INTERVAL_MS) {
      kswapd_last_shrink_ms = now;
      if (kmem_cache_shrink_all)
        kmem_cache_shrink_all();
      if (heap_shrink_empty)
        heap_shrink_empty();
      vfs_dentry_reclaim_pages(64);
    }
    /* No clean cache left to release. Write dirty pages back so a later pass
     * can release them - at most once per interval. */
    if (!reclaimed &&
        now - kswapd_last_pressure_writeback_ms >=
            KSWAPD_PRESSURE_WRITEBACK_MS) {
      kswapd_last_pressure_writeback_ms = now;
      vfs_pc_walk((size_t)-1, VFS_PC_WALK_WRITEBACK);
    }
    kswapd_log(free_pages, "pressure");
  }
  return reclaimed;
}

static void kswapd_worker(void) {
  struct thread *self = sched_get_current();
  uint64_t last_writeback = lapic_timer_get_ms();
  for (;;) {
    bool wanted = __atomic_exchange_n(&kswapd_wanted, 0, __ATOMIC_ACQUIRE);
    if (pmm_get_free_pages_including_pcp() < kswapd_low_pages)
      kswapd_active = true;
    bool pressure = kswapd_active;
    size_t got = 0;
    uint64_t pass_start = lapic_timer_get_ns();
    if (wanted || pressure)
      got = kswapd_pass();
    uint64_t pass_ns = lapic_timer_get_ns() - pass_start;
    bool poor = got < pass_ns * KSWAPD_GOOD_PAGES_PER_MS / KSWAPD_NS_PER_MS;

    uint64_t now = lapic_timer_get_ms();
    if (now - last_writeback >= KSWAPD_WRITEBACK_PERIOD_MS) {
      vfs_pc_walk((size_t)-1, VFS_PC_WALK_WRITEBACK);
      last_writeback = now;
    }

    uint32_t sleep_ms = KSWAPD_POLL_MS;
    if (pressure && kswapd_active) {
      if (got)
        kswapd_backoff_ms = KSWAPD_PRESSURE_MS;
      else if (kswapd_backoff_ms < KSWAPD_BACKOFF_MAX_MS)
        kswapd_backoff_ms = kswapd_backoff_ms * 2 > KSWAPD_BACKOFF_MAX_MS
                                ? KSWAPD_BACKOFF_MAX_MS
                                : kswapd_backoff_ms * 2;
      sleep_ms = kswapd_backoff_ms;
      if (poor) {
        uint64_t rest =
            pass_ns * (pmm_get_free_pages_including_pcp() < kswapd_low_pages / 2
                           ? KSWAPD_REST_FACTOR_LOW : KSWAPD_REST_FACTOR) /
            KSWAPD_NS_PER_MS;
        if (rest > KSWAPD_BACKOFF_MAX_MS)
          rest = KSWAPD_BACKOFF_MAX_MS;
        if (rest > sleep_ms)
          sleep_ms = (uint32_t)rest;
      }
    } else {
      kswapd_backoff_ms = KSWAPD_PRESSURE_MS;
    }
    __atomic_store_n(&kswapd_backing_off, (wanted || pressure) && (!got || poor),
                     __ATOMIC_RELEASE);

    sched_prepare_sleep(self, lapic_timer_get_ticks() + sleep_ms);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
  }
}

void vfs_pc_kswapd_init(void) {
  size_t usable_pages = pmm_get_usable_memory() / PAGE_SIZE;
  /* Memory between these marks is kept idle, and refilling it costs swapping
   * and disk reads, so they are close to Linux's: 64 and 100 MB of 4 GB. */
  kswapd_low_pages = usable_pages / 64;
  if (kswapd_low_pages < 4096)
    kswapd_low_pages = 4096;
  kswapd_high_pages = usable_pages / 40;
  if (kswapd_high_pages < 8192)
    kswapd_high_pages = 8192;
  struct thread *t = sched_create_kernel_thread(kswapd_worker, NULL, true);
  if (!t) {
    kprintf("%s", ("[KSWAPD] off: no worker thread\n"));
    return;
  }
  strcpy(t->comm, "kswapd");
  sched_set_priority(t, SCHED_PRIORITY_DEFAULT, -5);
  __atomic_store_n(&kswapd_thread, t, __ATOMIC_RELEASE);
  pmm_set_low_watermark(kswapd_low_pages, kswapd_wake);
  kprintf("[KSWAPD] watermarks low=%llu high=%llu pages\n",
        (unsigned long long)kswapd_low_pages,
        (unsigned long long)kswapd_high_pages);
}

void vfs_pc_stats_read(struct vfs_pc_stats *out) {
  out->kswapd_passes = kswapd_passes;
  out->kswapd_reclaimed = kswapd_pages_reclaimed;
  out->idle_reclaimed = vfs_pc_stat_idle_reclaimed;
  out->writeback_nodes = vfs_pc_stat_writeback_nodes;
  out->writeback_pages = vfs_pc_stat_writeback_pages;
}

void vfs_cache_mark_dirty(vfs_node_t *node, uint32_t offset) {
  if (!node)
    return;
  spinlock_acquire(&node->pages_lock);
  vfs_page_t *page = vfs_pc_tree_lookup(&node->pages, cache_key(offset));
  if (page && !page_value_valid(page)) {
    cache_drop_invalid_locked(node, offset, page);
    page = NULL;
  }
  if (page && page->uptodate && !vfs_page_is_evicted(page)) {
    page->dirty = true;
    page->dirty_seq++;
  }
  spinlock_release(&node->pages_lock);
}

/* One collected batch of dirty pages.  Sync walks the tree once per batch
 * instead of once per page; see the block comment above reclaim_batch. */
struct dirty_batch {
  vfs_page_t *pages[CACHE_BATCH];
  uint64_t seqs[CACHE_BATCH];
  uint32_t count;
  uint64_t invalid_keys[CACHE_BATCH];
  uint32_t invalid_count;
  uint64_t last_key;
  bool visited;
};

/* Write-call size for one coalesced run.  ext2/ext4 close one journal
 * transaction per 32 data blocks, so a 32-page call is exactly that at 4 KiB
 * blocks; readahead stages at the same bound, keeping the contiguous
 * allocation at 128 KiB. */
#define CACHE_SYNC_RUN_PAGES 32u

static bool collect_dirty(uint64_t key, void *value, void *opaque) {
  struct dirty_batch *batch = opaque;
  batch->last_key = key;
  batch->visited = true;
  vfs_page_t *page = value;
  if (!page_value_valid(page)) {
    cache_report_invalid_value(value);
    batch->invalid_keys[batch->invalid_count++] = key;
    return batch->count + batch->invalid_count < CACHE_BATCH;
  }
  if (!page->dirty || page->loading || page->writeback)
    return true;
  /* Pinned and flagged until the flush clears them, so a concurrent sync
   * skips this page instead of writing the same frame twice.  dirty_seq
   * lets the flush leave the page dirty when a mapping modified it while
   * the write was in flight. */
  page->writeback = true;
  vfs_page_get(page);
  batch->pages[batch->count] = page;
  batch->seqs[batch->count] = page->dirty_seq;
  batch->count++;
  return batch->count + batch->invalid_count < CACHE_BATCH;
}

/* Bytes of `page` a write may cover; zero for a page wholly past EOF. */
static uint32_t cache_page_writable(const vfs_node_t *node,
                                    const vfs_page_t *page) {
  if (node->length <= page->offset)
    return 0;
  uint32_t available = node->length - page->offset;
  return available > PAGE_SIZE ? PAGE_SIZE : available;
}

/* Retire one written chunk of the batch.  `written_end` is the byte offset
 * one past the data the filesystem reports on disk (0 on a failed call); a
 * page wholly at or below it is clean, and a page past EOF needs no write.
 * A page a mapping marked dirty again while the call was in flight stays
 * dirty for the next sync. */
static void cache_sync_run_finish(vfs_node_t *node, struct dirty_batch *batch,
                                  uint32_t first, uint32_t count,
                                  uint64_t written_end) {
  spinlock_acquire(&node->pages_lock);
  for (uint32_t j = 0; j < count; j++) {
    vfs_page_t *page = batch->pages[first + j];
    uint32_t amount = cache_page_writable(node, page);
    bool done = amount == 0 ||
                (uint64_t)page->offset + amount <= written_end;
    if (done && page->dirty_seq == batch->seqs[first + j])
      page->dirty = false;
    page->writeback = false;
  }
  spinlock_release(&node->pages_lock);
}

/* Flush a collected batch, coalescing runs of adjacent pages into single
 * node->write calls.  Stops at the first call the filesystem does not fully
 * accept: pages that call did not cover stay dirty for a later sync, pages
 * after it stay dirty and untouched.  Returns true when the whole batch was
 * retired. */
static bool cache_sync_batch(vfs_node_t *node, struct dirty_batch *batch) {
  uint32_t i = 0;       /* first page of the current run */
  uint32_t flushed = 0; /* pages [0, flushed) no longer hold writeback */
  bool ok = true;
  while (i < batch->count) {
    uint32_t run_offset = batch->pages[i]->offset;
    uint32_t run = 1;
    while (i + run < batch->count &&
           batch->pages[i + run]->offset == run_offset + run * PAGE_SIZE)
      run++;
    uint64_t run_end = (uint64_t)run_offset + (uint64_t)run * PAGE_SIZE;
    if (run_end > node->length)
      run_end = node->length;

    uint32_t chunk = 0;
    bool failed = false;
    while (chunk < run) {
      /* One write call stages at most CACHE_SYNC_RUN_PAGES adjacent pages. */
      uint32_t n = run - chunk;
      if (n > CACHE_SYNC_RUN_PAGES)
        n = CACHE_SYNC_RUN_PAGES;
      uint32_t first_off = run_offset + chunk * PAGE_SIZE;
      uint32_t want = run_end > first_off ? (uint32_t)(run_end - first_off) : 0;
      if (want > n * PAGE_SIZE)
        want = n * PAGE_SIZE;

      /* A multi-page chunk bounces through one contiguous allocation: the
       * filesystem callback takes a linear buffer, and the gather copy is
       * far cheaper than the extra journal transactions per page. */
      void *staging = (want && n > 1) ? pmm_alloc_pages(n) : NULL;
      bool complete;
      if (staging) {
        uint8_t *stage = PHYS_TO_VIRT((uint64_t)staging);
        uint32_t done = 0;
        while (done < want) {
          uint32_t part = want - done;
          if (part > PAGE_SIZE)
            part = PAGE_SIZE;
          memcpy(stage + done,
                 PHYS_TO_VIRT(batch->pages[i + chunk + done / PAGE_SIZE]
                                  ->frame_phys),
                 part);
          done += part;
        }
        uint32_t written = node->write(node, first_off, want, stage);
        pmm_free_pages(staging, n);
        complete = written == want;
        cache_sync_run_finish(node, batch, i + chunk, n,
                              complete
                                  ? (uint64_t)first_off + want
                                  : (uint64_t)first_off +
                                        (written < want ? written : 0));
      } else {
        /* One page, or no contiguous staging: write each page from its own
         * frame, never worse than the pre-batching behavior. */
        uint64_t written_end = first_off;
        uint32_t j = 0;
        for (; j < n; j++) {
          vfs_page_t *page = batch->pages[i + chunk + j];
          uint32_t amount = cache_page_writable(node, page);
          uint32_t written =
              amount ? node->write(node, page->offset, amount,
                                   PHYS_TO_VIRT(page->frame_phys))
                     : 0;
          if (written != amount) {
            if (written < amount)
              written_end = (uint64_t)page->offset + written;
            break;
          }
          written_end = (uint64_t)page->offset + amount;
        }
        complete = j == n;
        cache_sync_run_finish(node, batch, i + chunk, n, written_end);
      }
      flushed = i + chunk + n;
      chunk += n;
      if (!complete) {
        failed = true;
        ok = false;
        break;
      }
    }
    if (failed)
      break;
    i += run;
  }
  if (flushed < batch->count) {
    /* Pages after the failed chunk were never retired: leave them dirty but
     * out of writeback so a later sync can pick them up. */
    spinlock_acquire(&node->pages_lock);
    for (uint32_t j = flushed; j < batch->count; j++)
      batch->pages[j]->writeback = false;
    spinlock_release(&node->pages_lock);
  }
  for (uint32_t j = 0; j < batch->count; j++)
    vfs_cache_put(node, batch->pages[j]);
  return ok;
}

void vfs_cache_sync(vfs_node_t *node) {
  if (!node || !node->write)
    return;
  uint64_t cursor = 0;
  while (1) {
    struct dirty_batch batch; /* large: only the counts need clearing */
    batch.count = 0;
    batch.invalid_count = 0;
    batch.last_key = 0;
    batch.visited = false;
    spinlock_acquire(&node->pages_lock);
    if (!node->pages.entries) {
      spinlock_release(&node->pages_lock);
      break;
    }
    vfs_pc_tree_for_each_range(&node->pages, cursor, UINT64_MAX, collect_dirty,
                               &batch);
    /* Invalid leaves are unlinked under the same hold, as in reclaim; they
     * cannot be passed to node->write or vfs_cache_put. */
    uint32_t invalid_deleted = 0;
    for (uint32_t i = 0; i < batch.invalid_count; i++) {
      if (vfs_pc_tree_delete(&node->pages, batch.invalid_keys[i])) {
        __atomic_sub_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
        invalid_deleted++;
      }
    }
    spinlock_release(&node->pages_lock);

    if (batch.count) {
      if (!cache_sync_batch(node, &batch))
        break;
      vfs_pc_stat_writeback_pages += batch.count;
      if (!batch.visited || batch.last_key == UINT64_MAX)
        break;
      cursor = batch.last_key + 1;
      continue;
    }
    if (!invalid_deleted || !batch.visited || batch.last_key == UINT64_MAX)
      break;
    cursor = batch.last_key + 1;
  }
}

bool vfs_cache_phase3_stress_test(void) {
  vfs_node_t node;
  vfs_node_init(&node);
  size_t cached_before = vfs_cache_page_count();
  uint64_t frames[128] = {0};
  bool pass = true;

  for (uint32_t i = 0; i < 128; i++) {
    void *frame = pmm_alloc_page();
    if (!frame) {
      pass = false;
      break;
    }
    uint32_t offset = i * 17u * PAGE_SIZE;
    frames[i] = (uint64_t)frame;
    vfs_page_t *page = vfs_cache_insert(&node, offset, (uint64_t)frame);
    if (!page || page->offset != offset) {
      if (!page)
        pmm_free_page(frame);
      pass = false;
      break;
    }
    vfs_cache_put(&node, page);
  }

  for (uint32_t operation = 0; pass && operation < 100000; operation++) {
    uint32_t slot = (operation * 73u) & 127u;
    uint32_t offset = slot * 17u * PAGE_SIZE;
    vfs_page_t *page = vfs_cache_lookup(&node, offset);
    if (!page || page->offset != offset)
      pass = false;
    if (page)
      vfs_cache_put(&node, page);
  }

  /* A duplicate insertion must preserve the existing page and consume the
   * caller's redundant frame, matching the cache insertion contract. */
  void *duplicate_frame = pmm_alloc_page();
  vfs_page_t *original = vfs_cache_lookup(&node, 126u * 17u * PAGE_SIZE);
  vfs_page_t *duplicate = duplicate_frame
      ? vfs_cache_insert(&node, 126u * 17u * PAGE_SIZE,
                         (uint64_t)duplicate_frame)
      : NULL;
  if (!original || duplicate != original ||
      pmm_get_ref(duplicate_frame) != 0)
    pass = false;
  if (duplicate)
    vfs_cache_put(&node, duplicate);
  if (original)
    vfs_cache_put(&node, original);

  /* Invalidation removes lookup visibility immediately, but a held cache
   * value and its frame remain valid until the final put. */
  vfs_page_t *held = vfs_cache_lookup(&node, 127u * 17u * PAGE_SIZE);
  if (!held) {
    pass = false;
  } else {
    uint64_t held_frame = held->frame_phys;
    vfs_cache_invalidate(&node, held->offset);
    vfs_page_t *gone = vfs_cache_lookup(&node, held->offset);
    if (gone || !vfs_page_is_evicted(held) ||
        pmm_get_ref((void *)held_frame) != 1)
      pass = false;
    if (gone)
      vfs_cache_put(&node, gone);
    vfs_cache_put(&node, held);
    if (pmm_get_ref((void *)held_frame) != 0)
      pass = false;
  }

  vfs_cache_invalidate_range(&node, 0, 64u * 17u * PAGE_SIZE);
  for (uint32_t i = 0; pass && i < 128; i++) {
    uint32_t offset = i * 17u * PAGE_SIZE;
    vfs_page_t *page = vfs_cache_lookup(&node, offset);
    bool should_exist = i >= 64 && i != 127;
    if (!!page != should_exist)
      pass = false;
    if (page)
      vfs_cache_put(&node, page);
  }

  vfs_cache_clear(&node);
  for (uint32_t i = 0; i < 128; i++) {
    if (frames[i] && pmm_get_ref((void *)frames[i]) != 0)
      pass = false;
  }
  return pass && vfs_pc_tree_validate(&node.pages) &&
         vfs_cache_page_count() == cached_before;
}
