#include <ascension/fs/vfs.h>
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/cpu/tsc.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/page_ops.h>
#include <ascension/mm/pmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"
#include "arch/uaccess.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))
#define CACHE_BATCH 64u
#define CACHE_NODE_LIMIT 256u

/* How long a demand fault waits for another owner to finish filling a page
 * before declaring the fill abandoned and refilling it.  Without a bound, a
 * loader killed mid-read (or a tree leaf whose slab chunk was recycled) turns
 * the wait inside vfs_cache_get_or_create() into a permanent spin. */
#define VFS_PAGE_LOAD_TIMEOUT_MS 2000
#define VFS_PAGE_LOAD_RECHECK_MS 50
/* A timeout above lets us recover from a single abandoned fill, but retries
 * must share a deadline: a succession of new stuck fills must not keep a
 * demand read spinning forever. */
#define VFS_PAGE_LOAD_MAX_WAIT_MS 10000

/* Keep early failures visible and continue reporting recurring failures at
 * exponentially wider intervals. A first-eight-only cap hides regressions
 * after the initial boot noise. */
static bool vfs_should_log_failure(uint32_t count) {
  return count <= 8 || (count && (count & (count - 1)) == 0);
}

/* Bench-only: force the scatter staging path even when the frames are one
 * contiguous run, so vfs_bench=1 can measure the bounce copy this change
 * removed.  Never set outside the benchmark. */
static bool vfs_readahead_force_scratch;

static uint64_t vfs_cached_pages;

static uint64_t cache_key(uint32_t offset) { return (uint64_t)(offset >> 12); }

/* Every leaf of a vfs_node page-cache tree must point at a live vfs_page_t.
 * The trees have been observed holding wild values after a kernel-heap
 * use-after-free, and the old test (`value >= 0xFFFF800000000000`) accepted
 * any high address, including unmapped ones.  Check the address really is a
 * managed-RAM page (so dereferencing it cannot page-fault) and carries the
 * live marker before touching any of its fields. */
static bool page_value_valid(const void *value) {
  const vfs_page_t *page = (const vfs_page_t *)value;
  if (!page || (uint64_t)page & 7 || !pmm_kernel_ptr_is_managed(page))
    return false;
  if (page->magic != VFS_PAGE_MAGIC)
    return false;
  /* The four flags are C bools: anything above 1 in their bytes means this
   * 64-byte slab chunk was reused after the page was released (or overflowed
   * from a neighbour).  A tree entry in that state used to make the
   * loading-wait loop below spin forever, so reject it here and let the
   * caller drop the leaf and refill.  Single 32-bit test instead of four
   * byte loads: _Bool is always 0/1, so any 0xFE bit means reuse. Layout is
   * asserted below (dirty..writeback must stay consecutive). */
  _Static_assert(__builtin_offsetof(vfs_page_t, writeback) ==
                     __builtin_offsetof(vfs_page_t, dirty) + 3,
                 "vfs_page flag bytes must stay consecutive");
  uint32_t flags_word;
  __builtin_memcpy(&flags_word, &page->dirty, sizeof(flags_word));
  if (flags_word & 0xFEFEFEFEu)
    return false;
  if (page->frame_phys & (PAGE_SIZE - 1))
    return false;
  return true;
}

/* Hot-path precheck for vfs_cache_lookup(): aligned + managed + live marker
 * only, no flag-bytes/frame-alignment loads. A recycled slab chunk that keeps
 * a valid magic but corrupts the flag bytes can pass here; it is still caught
 * by the full page_value_valid() in insert/reclaim/sync and by the loading
 * wait timeout in vfs_cache_get_or_create()/vfs_cache_read(), which drop and
 * refill the leaf. Lookup stays fault-safe: the managed-RAM window is checked
 * before magic is read. */
static inline bool page_value_fast(const void *value) {
  const vfs_page_t *page = (const vfs_page_t *)value;
  if (!page || ((uint64_t)page & 7) || !pmm_kernel_ptr_is_managed(page))
    return false;
  return page->magic == VFS_PAGE_MAGIC;
}

static uint64_t cache_invalid_values;

static void cache_report_invalid_value(const void *value) {
  uint64_t count =
      __atomic_add_fetch(&cache_invalid_values, 1, __ATOMIC_RELAXED);
  if (count > 8)
    return;

  kprintf("%s", (KLOG_CLR_YELLOW
            "[VFS] WARNING: page cache tree holds an invalid entry "
            KLOG_CLR_RESET));
  kprintf("0x%016llX", (unsigned long long)((uint64_t)value));

  uint64_t free_caller = 0;
  if (heap_last_free_caller(value, &free_caller)) {
    kprintf("%s", (" freed-from="));
    kprintf("0x%016llX", (unsigned long long)(free_caller));
  }

  /* Only dereference a pointer that is aligned and inside managed RAM: a
   * wild leaf must not turn the report itself into a fault. Reading the raw
   * fields tells apart "freed and recycled" (magic overwritten or flags
   * outside 0/1) from a genuinely wild pointer. */
  if (value && ((uint64_t)value & 7) == 0 &&
      pmm_kernel_ptr_is_managed(value)) {
    const uint32_t *raw = (const uint32_t *)value;
    kprintf("%s", (" magic="));
    kprintf("0x%016llX", (unsigned long long)(raw[1]));
    kprintf("%s", (" flags="));
    kprintf("0x%016llX", (unsigned long long)(((const uint8_t *)value)[0x10] |
               ((uint64_t)((const uint8_t *)value)[0x11] << 8) |
               ((uint64_t)((const uint8_t *)value)[0x12] << 16) |
               ((uint64_t)((const uint8_t *)value)[0x13] << 24)));
  }
  kprintf("%s", ("\n"));
}

size_t vfs_cache_page_count(void) {
  return (size_t)__atomic_load_n(&vfs_cached_pages, __ATOMIC_RELAXED);
}

/* ── Registry of nodes that hold cached pages ─────────────────────────────
 *
 * The reclaim walks above reach only files that the dentry cache or the
 * caller's own mappings keep reachable. A file held just by another process's
 * open descriptor, or evicted from the dentry cache while still open, kept its
 * clean pages through drop_caches and OOM. A node is linked here when its
 * first page is inserted and unlinked when its tree is cleared or found empty.
 * The registry takes no reference. A linked node is only touched under
 * vfs_pc_nodes_lock, and vfs_cache_clear() unlinks it before the final close
 * frees it.
 *
 * Lock order: node->pages_lock, then vfs_pc_nodes_lock. */
static struct list_head vfs_pc_nodes = {&vfs_pc_nodes, &vfs_pc_nodes};
static uint32_t vfs_pc_node_count;
static spinlock_t vfs_pc_nodes_lock = SPINLOCK_INIT;

/* Reclaim and writeback counters, shown in /proc/vmstat. Diagnostics only, so
 * they are updated without atomics: a lost increment costs nothing. */
static uint64_t vfs_pc_stat_idle_reclaimed;
static uint64_t vfs_pc_stat_writeback_nodes;
static uint64_t vfs_pc_stat_writeback_pages;

/* Idle trim: a node none of whose pages was touched for this long gives back
 * its clean, unmapped pages. Dirty and mapped pages are never released. The
 * worker runs every VFS_PC_TRIM_PERIOD_MS. */
#define VFS_PC_IDLE_MS 30000u
#define VFS_PC_TRIM_PERIOD_MS 5000u

static inline void cache_touch(vfs_node_t *node) {
  uint64_t now = lapic_timer_get_ms();
  if (node->pc_last_ms != now)
    node->pc_last_ms = now;
}

/* Caller holds node->pages_lock. */
static void cache_register_locked(vfs_node_t *node) {
  if (node->pc_registered)
    return;
  spinlock_acquire(&vfs_pc_nodes_lock);
  list_add_tail(&node->pc_link, &vfs_pc_nodes);
  vfs_pc_node_count++;
  spinlock_release(&vfs_pc_nodes_lock);
  node->pc_registered = true;
  cache_touch(node);
}

/* Caller holds node->pages_lock. */
static void cache_unregister_locked(vfs_node_t *node) {
  if (!node->pc_registered)
    return;
  spinlock_acquire(&vfs_pc_nodes_lock);
  list_del(&node->pc_link);
  vfs_pc_node_count--;
  spinlock_release(&vfs_pc_nodes_lock);
  node->pc_registered = false;
}

/* In-place mount swap: unlink `node` so its image can be overwritten while a
 * reclaim walk runs. Returns whether it was linked, for the attach call. */
bool vfs_cache_registry_detach(vfs_node_t *node) {
  spinlock_acquire(&node->pages_lock);
  bool linked = node->pc_registered;
  cache_unregister_locked(node);
  spinlock_release(&node->pages_lock);
  return linked;
}

void vfs_cache_registry_attach(vfs_node_t *node, bool linked) {
  if (!linked)
    return;
  spinlock_acquire(&node->pages_lock);
  cache_register_locked(node);
  spinlock_release(&node->pages_lock);
}

static void cache_page_reclaim(struct vfs_rcu_head *head) {
  vfs_page_t *page =
      (vfs_page_t *)((uint8_t *)head - __builtin_offsetof(vfs_page_t, rcu));
  pmm_free_page((void *)page->frame_phys);
  kfree(page);
}

static void cache_page_release(vfs_page_t *page) {
  /* A page can only be released once.  The live marker catches a second
   * release before the heap sees a double free, which would let two owners
   * hand out the same chunk. */
  if (page->magic != VFS_PAGE_MAGIC) {
    cache_report_invalid_value(page);
    return;
  }
  /* The marker goes away now, so a stale pointer handed to vfs_cache_put()
   * is still caught; the frame and the object itself wait for a grace
   * period, because a lockless vfs_cache_lookup() may still be about to
   * tryref this page (the cleared marker plus the eviction bit then reject
   * it).  This is the only path that recycles either allocation. */
  page->magic = 0;
  vfs_rcu_defer(&page->rcu, cache_page_reclaim);
}

/* Deferred-free hook for node->pages: collapsing a branch unlinks a rave
 * node and then frees it, but a lockless lookup may still be walking it.
 * Departing nodes are queued through the node's rave_defer_slot (its
 * first three words) and freed on the drainer thread after a grace period.
 * node->pages always uses the default kmalloc allocator (rave_init
 * in vfs_node_init), so the reclaim is a plain kfree. */
static void vfs_pc_tree_node_reclaim(struct vfs_rcu_head *head) {
  kfree(head);
}

static void vfs_pc_tree_node_defer(void *node, void *context) {
  (void)context;
  vfs_rcu_defer((struct vfs_rcu_head *)node, vfs_pc_tree_node_reclaim);
}

void vfs_page_cache_tree_init(vfs_pc_tree_t *tree) {
  vfs_pc_tree_set_defer(tree, vfs_pc_tree_node_defer, NULL);
}

bool vfs_cache_page_valid(const vfs_page_t *page) {
  return page_value_valid(page);
}

/* Drop a leaf that failed validation.  Caller holds node->pages_lock and owns
 * the tree lock via the asc_* call.  The leaf value is opaque, so it is just
 * discarded: a wild value has no page to release. */
static void cache_drop_invalid_locked(vfs_node_t *node, uint32_t offset,
                                      const void *value) {
  cache_report_invalid_value(value);
  vfs_pc_tree_delete(&node->pages, cache_key(offset));
  __atomic_sub_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
}

static vfs_page_t *vfs_cache_lookup_locked(vfs_node_t *node, uint32_t offset) {
  spinlock_acquire(&node->pages_lock);
  /* No per-node leaf shortcut: its three fields are shared by every reader
   * and cannot be updated atomically, so a torn chunk/leaf pair returned the
   * page of a different 256 KiB chunk (wrong file data under concurrency). */
  vfs_page_t *page = vfs_pc_tree_lookup(&node->pages, cache_key(offset));
  if (page && !page_value_fast(page)) {
    cache_drop_invalid_locked(node, offset, page);
    page = NULL;
  }
  if (page) {
    vfs_page_get(page);
  }
  spinlock_release(&node->pages_lock);
  return page;
}

/* Bench-only switch: force the old locked form so vfs_bench=1 can measure the
 * lockless path against it back to back.  Never set outside the benchmark. */
static bool vfs_cache_lookup_force_locked;

/* Attempts before a lockless lookup gives up and takes the lock.  A writer
 * keeps the tree sequence unstable for the span of one mutation, so a second
 * try almost always wins; the bound keeps a pathological writer from holding
 * interrupts off here indefinitely. */
#define VFS_CACHE_LOOKUP_LOCKLESS_TRIES 3

vfs_page_t *vfs_cache_lookup(vfs_node_t *node, uint32_t offset) {
  if (!node)
    return NULL;
  cache_touch(node);
  if (vfs_cache_lookup_force_locked || !vfs_rcu_ready())
    return vfs_cache_lookup_locked(node, offset);

  /* Lockless read of the radix tree using direct level-1 leaf cache.
   * On sequential file reads and demand faults, consecutive pages share the
   * same 256KB chunk (64 slots), bypassing the 4-level radix traversal. */
  uint64_t key = cache_key(offset);
  for (uint32_t attempt = 0; attempt < VFS_CACHE_LOOKUP_LOCKLESS_TRIES;
       attempt++) {
    hal_irq_state_t flags = hal_irq_save();

    bool stable = false;
    /* Uncached walk: concurrent lockless readers used to rewrite the shared
     * pc_cache_{chunk,leaf,seq} triple without synchronization; a torn
     * triple (chunk A, leaf B, current seq) passed the fast-path check and
     * returned the page at the same slot of another chunk.  Multithreaded
     * pread of large files (git index-pack) read wrong data. */
    vfs_page_t *page = vfs_pc_tree_lookup_lockless(&node->pages, key, &stable);
    bool live = stable && page &&
                page_value_fast(page) && vfs_page_tryref(page);
    hal_irq_restore(flags);

    if (!stable) {
      asm volatile("pause");
      continue; /* writer crossed the traversal: retry, then serialize */
    }
    if (!page)
      return NULL; /* stable miss */
    if (!live)
      return vfs_cache_lookup_locked(node, offset); /* invalid or evicted */
    return page;
  }
  return vfs_cache_lookup_locked(node, offset);
}

static uint32_t vfs_cache_lookup_batch(vfs_node_t *node, uint32_t offset,
                                       vfs_page_t **out, uint32_t max_pages) {
  if (!node || !out || max_pages == 0 ||
      vfs_cache_lookup_force_locked || !vfs_rcu_ready())
    return 0;

  uint64_t key = cache_key(offset);
  for (uint32_t attempt = 0; attempt < VFS_CACHE_LOOKUP_LOCKLESS_TRIES;
       attempt++) {
    hal_irq_state_t flags = hal_irq_save();
    bool stable = false;
    uint32_t raw_count = rave_lookup_contig_lockless(
        &node->pages, key, (void **)out, max_pages, &stable);
    uint32_t pinned = 0;
    if (stable && raw_count > 0) {
      for (uint32_t i = 0; i < raw_count; i++) {
        vfs_page_t *p = out[i];
        if (!page_value_fast(p) || !vfs_page_tryref(p))
          break;
        pinned++;
      }
    }
    hal_irq_restore(flags);

    if (!stable) {
      asm volatile("pause");
      continue;
    }
    return pinned;
  }
  return 0;
}

void vfs_cache_put(vfs_node_t *node, vfs_page_t *page) {
  if (!node || !page)
    return;
  /* Never touch the packed reference word of an object that is already
   * released: a put can race a stale pointer left in a page-cache tree by an
   * earlier heap use-after-free, and decrementing a reused chunk corrupts its
   * new owner. */
  if (page->magic != VFS_PAGE_MAGIC) {
    cache_report_invalid_value(page);
    return;
  }
  /* No pages_lock: the packed reference word arbitrates the release, so a put
   * never has to disable interrupts just to drop a reference.  See the
   * vfs_page_t comment in vfs.h. */
  if (vfs_page_put(page))
    cache_page_release(page);
}

vfs_page_t *vfs_cache_insert(vfs_node_t *node, uint32_t offset,
                             uint64_t frame) {
  if (!node)
    return NULL;
  offset &= ~(PAGE_SIZE - 1);
  vfs_page_t *new_page = kmalloc(sizeof(*new_page));
  if (!new_page)
    return NULL;
  memset(new_page, 0, sizeof(*new_page));
  new_page->magic = VFS_PAGE_MAGIC;
  new_page->offset = offset;
  new_page->frame_phys = frame;
  new_page->uptodate = true;
  new_page->refs = 1;

  spinlock_acquire(&node->pages_lock);
  vfs_page_t *page = vfs_pc_tree_lookup(&node->pages, cache_key(offset));
  if (page && !page_value_valid(page)) {
    cache_drop_invalid_locked(node, offset, page);
    page = NULL;
  }
  if (page) {
    vfs_page_get(page);
    spinlock_release(&node->pages_lock);
    kfree(new_page);
    pmm_free_page((void *)frame);
    return page;
  }
  if (vfs_pc_tree_insert(&node->pages, cache_key(offset), new_page)) {
    spinlock_release(&node->pages_lock);
    kfree(new_page);
    return NULL;
  }
  __atomic_add_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
  cache_register_locked(node);
  spinlock_release(&node->pages_lock);
  return new_page;
}

#define VFS_PAGE_LOAD_WQ_BUCKETS 64
static wait_queue_t vfs_page_load_wq[VFS_PAGE_LOAD_WQ_BUCKETS];

static inline wait_queue_t *vfs_page_load_wq_for(const vfs_page_t *page) {
  return &vfs_page_load_wq[((uintptr_t)page >> 6) &
                           (VFS_PAGE_LOAD_WQ_BUCKETS - 1)];
}

static inline void vfs_page_load_wake(const vfs_page_t *page) {
  wait_queue_wake_all(vfs_page_load_wq_for(page));
}

static void vfs_cache_invalidate_fill(vfs_node_t *node, vfs_page_t *page,
                                      uint32_t offset);

/* Wait for another thread's in-flight fill of `page` to finish.
 * Returns 0 when `page` is uptodate, 1 to retry lookup, -1 on hard timeout. */
static int vfs_wait_page_load(vfs_node_t *node, vfs_page_t *page,
                              uint32_t offset, uint64_t request_wait_start) {
  uint64_t wait_start = lapic_timer_get_ms();
  uint64_t next_owner_check_ms = 0;
  wait_queue_t *wq = vfs_page_load_wq_for(page);
  for (;;) {
    spinlock_acquire(&node->pages_lock);
    bool loading = page->loading;
    bool uptodate = page->uptodate;
    bool evicted = vfs_page_is_evicted(page);
    spinlock_release(&node->pages_lock);
    if (evicted) {
      vfs_cache_put(node, page);
      return 1;
    }
    if (!loading) {
      if (uptodate)
        return 0;
      /* A page whose fill failed can sit in the tree until its owner
       * invalidates it.  Drop it and refill instead of reporting a
       * short read to the caller. */
      vfs_cache_invalidate_fill(node, page, offset);
      vfs_cache_put(node, page);
      return 1;
    }
    uint64_t now = lapic_timer_get_ms();
    uint64_t elapsed = now - wait_start;
    /* The owner may have already exited before the first lookup. Check
     * before parking and rate-limit later checks if a bucket wake is shared
     * with unrelated fills. Keep the loader's I/O reference on retirement. */
    if (elapsed >= next_owner_check_ms && page->fill_tid && hal_irq_enabled()) {
      next_owner_check_ms = elapsed + VFS_PAGE_LOAD_RECHECK_MS;
      if (!sched_get_thread_by_tid(page->fill_tid)) {
        vfs_cache_invalidate_fill(node, page, offset);
        vfs_cache_put(node, page);
        return 1;
      }
    }
    if (elapsed >= VFS_PAGE_LOAD_TIMEOUT_MS) {
      uint64_t total_wait = now - request_wait_start;
      if (total_wait >= VFS_PAGE_LOAD_MAX_WAIT_MS) {
        static uint32_t wait_timeouts;
        uint32_t count = __atomic_add_fetch(&wait_timeouts, 1,
                                            __ATOMIC_RELAXED);
        if (vfs_should_log_failure(count)) {
          struct thread *current = sched_get_current();
          kprintf("[VFS] page fill wait timed out node='%s' inode=%u "
                "page_off=%u waited_ms=%llu loading=%u refs=%u "
                "comm='%s' tid=%u\n",
                node->name, node->inode, offset,
                (unsigned long long)total_wait, 1u,
                vfs_page_ref_count(page),
                (current && current->comm[0]) ? current->comm : "?",
                current ? current->tid : 0);
        }
        vfs_cache_invalidate_fill(node, page, offset);
        vfs_cache_put(node, page);
        return -1;
      }
      /* The owner never finished: a thread killed mid-fill, a blocked
       * reader that will never be woken, or a recycled tree leaf.  Retire
       * the entry so a fresh fill can make progress. */
      vfs_cache_invalidate_fill(node, page, offset);
      vfs_cache_put(node, page);
      return 1;
    }

    struct thread *self = sched_get_current();
    hal_irq_state_t flags = hal_irq_save();
    hal_irq_restore(flags);
    if (!self || self->is_idle || !(flags & SPINLOCK_RFLAGS_IF)) {
      sched_yield();
      continue;
    }

    wait_queue_entry_t wqe = {.thread = self};
    flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + VFS_PAGE_LOAD_RECHECK_MS;
    self->state = THREAD_BLOCKED;
    wait_queue_add_tail(wq, &wqe);
    spinlock_acquire(&node->pages_lock);
    bool still_loading = page->loading && !vfs_page_is_evicted(page);
    spinlock_release(&node->pages_lock);
    if (!still_loading) {
      self->state = THREAD_RUNNING;
      self->wakeup_ticks = 0;
      hal_irq_restore(flags);
      wait_queue_remove(wq, &wqe);
      continue;
    }
    hal_irq_restore(flags);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(wq, &wqe);
  }
}

vfs_page_t *vfs_cache_get_or_create(vfs_node_t *node, uint32_t offset) {
  vfs_page_t *page;
  uint64_t request_wait_start = lapic_timer_get_ms();
retry:
  if (lapic_timer_get_ms() - request_wait_start >=
      VFS_PAGE_LOAD_MAX_WAIT_MS) {
    static uint32_t retry_deadlines;
    uint32_t count =
        __atomic_add_fetch(&retry_deadlines, 1, __ATOMIC_RELAXED);
    if (vfs_should_log_failure(count)) {
      struct thread *current = sched_get_current();
      kprintf("[VFS] page fill retry deadline exceeded node='%s' inode=%u "
            "page_off=%u waited_ms=%u comm='%s' tid=%u\n",
            node->name, node->inode, offset, VFS_PAGE_LOAD_MAX_WAIT_MS,
            (current && current->comm[0]) ? current->comm : "?",
            current ? current->tid : 0);
    }
    return NULL;
  }
  page = vfs_cache_lookup(node, offset);
  if (page) {
    int rc = vfs_wait_page_load(node, page, offset, request_wait_start);
    if (rc == 0)
      return page;
    if (rc > 0)
      goto retry;
    return NULL;
  }
  void *frame = pmm_alloc_page();
  if (!frame) {
    pmm_pcp_drain_all();
    frame = pmm_alloc_page();
  }
  if (!frame) {
    static uint32_t frame_oom_failures;
    uint32_t count =
        __atomic_add_fetch(&frame_oom_failures, 1, __ATOMIC_RELAXED);
    if (vfs_should_log_failure(count)) {
      kprintf("[VFS] page fill OOM (frame) node='%s' off=%u free=%llu pcp=%llu\n",
            node->name, offset,
            (unsigned long long)pmm_get_free_pages(),
            (unsigned long long)pmm_get_free_pages_including_pcp());
    }
    return NULL;
  }

  offset &= ~(PAGE_SIZE - 1);
  vfs_page_t *candidate = kmalloc(sizeof(*candidate));
  if (!candidate) {
    static uint32_t meta_oom_failures;
    uint32_t count =
        __atomic_add_fetch(&meta_oom_failures, 1, __ATOMIC_RELAXED);
    if (vfs_should_log_failure(count)) {
      kprintf("[VFS] page fill OOM (meta) node='%s' off=%u free=%llu pcp=%llu\n",
            node->name, offset,
            (unsigned long long)pmm_get_free_pages(),
            (unsigned long long)pmm_get_free_pages_including_pcp());
    }
    pmm_free_page(frame);
    return NULL;
  }
  memset(candidate, 0, sizeof(*candidate));
  candidate->magic = VFS_PAGE_MAGIC;
  candidate->offset = offset;
  candidate->frame_phys = (uint64_t)frame;
  candidate->loading = true;
  candidate->refs = 1;
  const struct thread *loader = sched_get_current();
  candidate->fill_tid = loader ? loader->tid : 0;

  bool creator = false;
  spinlock_acquire(&node->pages_lock);
  page = vfs_pc_tree_lookup(&node->pages, cache_key(offset));
  if (page && !page_value_valid(page)) {
    cache_drop_invalid_locked(node, offset, page);
    page = NULL;
  }
  if (page) {
    vfs_page_get(page);
  } else if (!vfs_pc_tree_insert(&node->pages, cache_key(offset), candidate)) {
    page = candidate;
    creator = true;
    __atomic_add_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
    cache_register_locked(node);
  }
  spinlock_release(&node->pages_lock);

  if (!creator) {
    kfree(candidate);
    pmm_free_page(frame);
    if (!page) {
      static uint32_t tree_oom_failures;
      uint32_t count =
          __atomic_add_fetch(&tree_oom_failures, 1, __ATOMIC_RELAXED);
      if (vfs_should_log_failure(count)) {
        kprintf("[VFS] page fill OOM (radix) node='%s' off=%u free=%llu pcp=%llu\n",
              node->name, offset,
              (unsigned long long)pmm_get_free_pages(),
              (unsigned long long)pmm_get_free_pages_including_pcp());
      }
      return NULL;
    }
    int rc = vfs_wait_page_load(node, page, offset, request_wait_start);
    if (rc == 0)
      return page;
    if (rc > 0)
      goto retry;
    return NULL;
  }

  uint32_t available = node->length > offset ? node->length - offset : 0;
  uint32_t to_read = available > PAGE_SIZE ? PAGE_SIZE : available;
  uint32_t read = 0;
  if (to_read && node->read)
    read = node->read(node, offset, to_read, PHYS_TO_VIRT((uint64_t)frame));
  if (read < PAGE_SIZE)
    memset((uint8_t *)PHYS_TO_VIRT((uint64_t)frame) + read, 0,
           PAGE_SIZE - read);

  spinlock_acquire(&node->pages_lock);
  bool evicted = vfs_page_is_evicted(page);
  page->uptodate = read == to_read && !evicted;
  page->loading = false;
  bool ok = page->uptodate;
  spinlock_release(&node->pages_lock);
  vfs_page_load_wake(page);
  if (!ok && read == to_read && evicted) {
    /* The read succeeded but reclaim evicted the page while it loaded. That
     * is a race, not an I/O error: drop it and look the offset up again.
     * Failing here SIGBUSed whoever faulted (winedevice.exe on libgcc_s),
     * killing Wine's mountmgr mid-registry-save. */
    vfs_cache_put(node, page);
    goto retry;
  }
  if (!ok) {
    static uint32_t page_fill_failures;
    uint32_t failure_count =
        __atomic_add_fetch(&page_fill_failures, 1, __ATOMIC_RELAXED);
    if (vfs_should_log_failure(failure_count)) {
      struct thread *current = sched_get_current();
      kprintf("[VFS] page fill failed node='%s' inode=%u type=0x%x flags=0x%x "
            "page_off=%u node_size=%u requested=%u got=%u read_cb=%u "
            "comm='%s' tid=%u\n",
            node->name, node->inode, node->flags & FS_TYPE_MASK, node->flags,
            offset, node->length, to_read, read,
            node->read != NULL,
            (current && current->comm[0]) ? current->comm : "?",
            current ? current->tid : 0);
    }
    vfs_cache_invalidate_fill(node, page, offset);
    vfs_cache_put(node, page);
    return NULL;
  }
  return page;
}

#define MAX_READAHEAD_PAGES 128u
#define READAHEAD_SCRATCH_CHUNK 128u

/*
 * Fill `count` consecutive cache frames starting at file offset `offset`.
 *
 * The fast path reads the whole run through one physically contiguous scratch
 * block so the filesystem/block layer issues a single large transfer.  When
 * the PMM cannot supply that block (fragmentation), fall back to smaller
 * scratch chunks before resorting to one page per call; a huge window must
 * never degrade into hundreds of tiny commands.
 *
 * The VFS read ABI carries negative errno values in uint32_t. Require an
 * exact byte count: an unsigned error is greater than the request and must
 * never be clamped to a successful count or published as an uptodate page.
 * Returns the number of pages that were completely filled.  On a short read
 * the caller must drop the remaining pages: caching zeros for a failed
 * transfer would let a process execute garbage.
 */
static void vfs_readahead_warn_short(uint32_t off, uint32_t got,
                                     uint32_t want) {
  static uint32_t warned;
  if (__atomic_add_fetch(&warned, 1, __ATOMIC_RELAXED) <= 4)
    kprintf("[VFS] readahead short read: off=%u got=%u want=%u (pages dropped)\n",
          off, got, want);
}

/* Retry a failed clustered transfer page by page before dropping the cache
 * entries. Some filesystem/device paths reject large requests but can read
 * the same bytes through smaller requests. */
static uint32_t vfs_cache_fill_pages_individually(vfs_node_t *node,
                                                   uint32_t offset,
                                                   vfs_page_t **pages,
                                                   uint32_t first,
                                                   uint32_t count) {
  uint32_t done = 0;
  while (done < count) {
    uint32_t page_off = offset + (first + done) * PAGE_SIZE;
    uint32_t available = node->length > page_off ? node->length - page_off : 0;
    uint32_t to_read = available > PAGE_SIZE ? PAGE_SIZE : available;
    void *frame_virt = PHYS_TO_VIRT(pages[first + done]->frame_phys);
    uint32_t got = to_read ? node->read(node, page_off, to_read, frame_virt) : 0;
    if (got != to_read) {
      vfs_readahead_warn_short(page_off, got, to_read);
      return done;
    }
    if (got < PAGE_SIZE)
      memset((uint8_t *)frame_virt + got, 0, PAGE_SIZE - got);
    done++;
  }
  return done;
}

/* True when pages[first..first+count-1] name one physically contiguous run.
 * Readahead takes frames as contiguous PMM blocks whenever it can, so this is
 * the common case and lets the device fill the cache pages directly. */
static bool vfs_cache_frames_contiguous(vfs_page_t **pages, uint32_t first,
                                        uint32_t count) {
  uint64_t base = pages[first]->frame_phys;
  for (uint32_t i = 1; i < count; i++) {
    if (pages[first + i]->frame_phys != base + (uint64_t)i * PAGE_SIZE)
      return false;
  }
  return true;
}

static uint32_t vfs_cache_fill_pages(vfs_node_t *node, uint32_t offset,
                                     vfs_page_t **pages, uint32_t count) {
  if (!node || !node->read || !count)
    return 0;

  uint32_t done = 0;
  while (done < count) {
    uint32_t chunk = count - done;
    if (chunk > READAHEAD_SCRATCH_CHUNK)
      chunk = READAHEAD_SCRATCH_CHUNK;

    uint32_t chunk_off = offset + done * PAGE_SIZE;
    uint32_t want = chunk * PAGE_SIZE;
    uint32_t valid = node->length > chunk_off ? node->length - chunk_off : 0;
    uint32_t ask = want < valid ? want : valid;

    /* Preferred: the frames are one contiguous run, so the device reads
     * straight into the page-cache memory - one transfer, no bounce copy.
     * The benchmark can force the staging path to price the old form. */
    if (!vfs_readahead_force_scratch && chunk > 1 &&
        vfs_cache_frames_contiguous(pages, done, chunk)) {
      uint8_t *dest = (uint8_t *)PHYS_TO_VIRT(pages[done]->frame_phys);
      uint32_t got = ask ? node->read(node, chunk_off, ask, dest) : 0;
      if (got != ask) {
        vfs_readahead_warn_short(chunk_off, got, ask);
        return done + vfs_cache_fill_pages_individually(
                          node, offset, pages, done, chunk);
      }
      if (got < want)
        memset(dest + got, 0, want - got);
      done += chunk;
      continue;
    }

    /* Scattered frames: stage the run through a contiguous scratch block so
     * the filesystem/block layer still issues one transfer. */
    uint8_t *scratch = chunk > 1 ? pmm_alloc_pages(chunk) : NULL;

    if (scratch) {
      uint8_t *scratch_virt = (uint8_t *)PHYS_TO_VIRT((uint64_t)scratch);
      uint32_t got = ask ? node->read(node, chunk_off, ask, scratch_virt) : 0;
      if (got != ask) {
        vfs_readahead_warn_short(chunk_off, got, ask);
        pmm_free_pages(scratch, chunk);
        return done + vfs_cache_fill_pages_individually(
                          node, offset, pages, done, chunk);
      }
      if (got < want)
        memset(scratch_virt + got, 0, want - got);

      for (uint32_t i = 0; i < chunk; i++) {
        page_copy(PHYS_TO_VIRT(pages[done + i]->frame_phys),
                  scratch_virt + (size_t)i * PAGE_SIZE);
      }
      pmm_free_pages(scratch, chunk);
      done += chunk;
      continue;
    }

    /* One page (or an exhausted PMM): read directly into the frame. */
    uint32_t page_off = offset + done * PAGE_SIZE;
    uint32_t avail = node->length > page_off ? node->length - page_off : 0;
    uint32_t to_read = avail > PAGE_SIZE ? PAGE_SIZE : avail;
    void *frame_virt = PHYS_TO_VIRT(pages[done]->frame_phys);
    uint32_t read = to_read ? node->read(node, page_off, to_read, frame_virt) : 0;
    if (read != to_read) {
      vfs_readahead_warn_short(page_off, read, to_read);
      return done;
    }
    if (read < PAGE_SIZE)
      memset((uint8_t *)frame_virt + read, 0, PAGE_SIZE - read);
    done++;
  }
  return done;
}

uint32_t vfs_cache_readahead(vfs_node_t *node, uint32_t offset, uint32_t max_bytes) {
  if (!node || !node->read || !max_bytes || offset >= node->length)
    return 0;
  /* Leave the last 8 MiB in the buddy allocator for demand reads, page tables
   * and writeback (ignore pages pinned in remote CPUs' PCPs). */
  if (pmm_get_free_pages() < 2048)
    return 0;
  cache_touch(node);

  offset &= ~(PAGE_SIZE - 1);
  if (offset >= node->length)
    return 0;

  uint32_t available = node->length - offset;
  if (max_bytes > available)
    max_bytes = available;

  uint32_t max_pages = max_bytes / PAGE_SIZE;
  if (max_bytes % PAGE_SIZE)
    max_pages++;
  if (max_pages > MAX_READAHEAD_PAGES)
    max_pages = MAX_READAHEAD_PAGES;
  if (max_pages == 0)
    return 0;

  /* Skip any already-cached leading pages, then prefetch the first run of
   * missing pages.  This matters for the async exec worker: the ELF header
   * read leaves page 0 cached, and bailing on that alone would make the whole
   * first window a no-op. */
  uint32_t start_index = 0;
  uint32_t missing_count = 0;
  spinlock_acquire(&node->pages_lock);
  for (uint32_t i = 0; i < max_pages; i++) {
    uint32_t page_off = offset + i * PAGE_SIZE;
    if (page_off >= node->length)
      break;
    vfs_page_t *existing = vfs_pc_tree_lookup(&node->pages, cache_key(page_off));
    if (existing && !page_value_valid(existing)) {
      cache_drop_invalid_locked(node, page_off, existing);
      existing = NULL;
    }
    if (existing) {
      if (missing_count == 0) {
        start_index = i + 1; /* leading present page: keep looking */
        continue;
      }
      break; /* end of the first missing run */
    }
    missing_count++;
  }
  spinlock_release(&node->pages_lock);

  if (missing_count == 0)
    return 0;

  uint32_t first_off = offset + start_index * PAGE_SIZE;

  void *frames[MAX_READAHEAD_PAGES] = {0};
  vfs_page_t *candidates[MAX_READAHEAD_PAGES] = {0};
  uint32_t allocated = 0;
  const struct thread *loader = sched_get_current();
  uint32_t fill_tid = loader ? loader->tid : 0;

  /* Take frames as contiguous PMM runs whenever possible so the fill below
   * can DMA/read straight into them; fall back to single pages when the
   * buddy allocator cannot supply a block. */
  while (allocated < missing_count) {
    uint32_t chunk = missing_count - allocated;
    if (chunk > READAHEAD_SCRATCH_CHUNK)
      chunk = READAHEAD_SCRATCH_CHUNK;

    void *run = chunk > 1 ? pmm_alloc_pages(chunk) : NULL;
    if (run) {
      /* pmm_alloc_pages rounds up to a power of two; hand the unused tail
       * pages straight back so only the frames stay allocated. */
      uint32_t run_pages = 1;
      while (run_pages < chunk)
        run_pages <<= 1;
      for (uint32_t k = chunk; k < run_pages; k++)
        pmm_free_page((void *)((uint64_t)run + (uint64_t)k * PAGE_SIZE));
    }

    uint32_t got = 0;
    for (uint32_t j = 0; j < chunk; j++) {
      void *frame = run ? (void *)((uint64_t)run + (uint64_t)j * PAGE_SIZE)
                        : pmm_alloc_page();
      if (!frame)
        break;
      vfs_page_t *candidate = kmalloc(sizeof(vfs_page_t));
      if (!candidate) {
        if (run) {
          for (uint32_t k = j; k < chunk; k++)
            pmm_free_page((void *)((uint64_t)run + (uint64_t)k * PAGE_SIZE));
        } else {
          pmm_free_page(frame);
        }
        break;
      }
      memset(candidate, 0, sizeof(vfs_page_t));
      candidate->magic = VFS_PAGE_MAGIC;
      candidate->offset = first_off + (allocated + j) * PAGE_SIZE;
      candidate->frame_phys = (uint64_t)frame;
      candidate->loading = true;
      candidate->refs = 1;
      candidate->fill_tid = fill_tid;
      frames[allocated + j] = frame;
      candidates[allocated + j] = candidate;
      got++;
    }
    allocated += got;
    if (got < chunk)
      break;
  }

  if (allocated == 0)
    return 0;

  uint32_t inserted = 0;
  spinlock_acquire(&node->pages_lock);
  for (uint32_t i = 0; i < allocated; i++) {
    uint32_t page_off = first_off + i * PAGE_SIZE;
    vfs_page_t *existing = vfs_pc_tree_lookup(&node->pages, cache_key(page_off));
    if (existing && !page_value_valid(existing)) {
      cache_drop_invalid_locked(node, page_off, existing);
      existing = NULL;
    }
    if (existing || vfs_pc_tree_insert(&node->pages, cache_key(page_off), candidates[i])) {
      break;
    }
    __atomic_add_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
    cache_register_locked(node);
    inserted++;
  }
  spinlock_release(&node->pages_lock);

  for (uint32_t i = inserted; i < allocated; i++) {
    pmm_free_page(frames[i]);
    kfree(candidates[i]);
  }

  if (inserted == 0)
    return 0;

  /* Bulk-read the missing window into the candidate frames. */
  uint32_t filled = vfs_cache_fill_pages(node, first_off, candidates, inserted);

  spinlock_acquire(&node->pages_lock);
  for (uint32_t i = 0; i < inserted; i++) {
    candidates[i]->uptodate = (i < filled);
    candidates[i]->loading = false;
  }
  spinlock_release(&node->pages_lock);
  for (uint32_t i = 0; i < inserted; i++)
    vfs_page_load_wake(candidates[i]);

  /* Pages that could not be read must not stay in the tree as valid zeros;
   * drop them so a later attempt can retry instead of poisoning the file. */
  for (uint32_t i = filled; i < inserted; i++) {
    vfs_cache_invalidate_fill(node, candidates[i], candidates[i]->offset);
  }

  for (uint32_t i = 0; i < inserted; i++) {
    vfs_cache_put(node, candidates[i]);
  }

  return filled * PAGE_SIZE;
}

/* ── Asynchronous prefetch queue ──────────────────────────────────────────
 * execve() queues the file-backed parts of a new program here instead of
 * blocking until every window has been read.  A kernel thread runs the
 * existing synchronous vfs_cache_readahead() while the process is already
 * starting: pages are inserted with loading=true, so a demand fault on a page
 * the worker is filling waits for it instead of issuing a second read.
 */
#define VFS_PREFETCH_QUEUE_MAX 64u

struct vfs_prefetch_job {
  vfs_node_t *node;
  uint32_t offset;
  uint32_t length;
  struct vfs_prefetch_job *next;
};

static spinlock_t vfs_prefetch_lock = SPINLOCK_INIT;
static struct vfs_prefetch_job *vfs_prefetch_head;
static struct vfs_prefetch_job *vfs_prefetch_tail;
static uint32_t vfs_prefetch_depth;
static wait_queue_t vfs_prefetch_wait;
static volatile int vfs_prefetch_up;
static volatile int vfs_prefetch_starting;

static void vfs_prefetch_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    struct vfs_prefetch_job *job = NULL;

    spinlock_acquire(&vfs_prefetch_lock);
    if (vfs_prefetch_head) {
      job = vfs_prefetch_head;
      vfs_prefetch_head = job->next;
      if (!vfs_prefetch_head)
        vfs_prefetch_tail = NULL;
      vfs_prefetch_depth--;
    }
    spinlock_release(&vfs_prefetch_lock);

    if (!job) {
      if (!self)
        return;
      wait_queue_entry_t entry = { .thread = self, .next = NULL };

      /* Mask local ticks while publishing the wait entry, then recheck the
       * queue. That closes both the timer-before-registration and
       * enqueue-before-park races without periodic idle wakeups. */
      hal_irq_state_t flags = hal_irq_save();
      self->wakeup_ticks = 0;
      self->state = THREAD_BLOCKED;
      wait_queue_add(&vfs_prefetch_wait, &entry);

      spinlock_acquire(&vfs_prefetch_lock);
      bool have_work = vfs_prefetch_head != NULL;
      spinlock_release(&vfs_prefetch_lock);
      if (have_work) {
        self->state = THREAD_RUNNING;
        wait_queue_remove(&vfs_prefetch_wait, &entry);
        hal_irq_restore(flags);
        continue;
      }

      hal_irq_restore(flags);
      sched_yield();
      flags = hal_irq_save();
      self->wakeup_ticks = 0;
      if (self->state == THREAD_BLOCKED)
        self->state = THREAD_RUNNING;
      wait_queue_remove(&vfs_prefetch_wait, &entry);
      hal_irq_restore(flags);
      continue;
    }

    /* vfs_cache_readahead() stops after one MAX_READAHEAD_PAGES run, so walk
     * a large job in chunks; each chunk skips pages that are already cached. */
    for (uint32_t done = 0; done < job->length;) {
      uint32_t chunk = job->length - done;
      if (chunk > MAX_READAHEAD_PAGES * PAGE_SIZE)
        chunk = MAX_READAHEAD_PAGES * PAGE_SIZE;
      if (job->offset + done >= job->node->length)
        break;
      vfs_cache_readahead(job->node, job->offset + done, chunk);
      done += chunk;
    }
    vfs_close(job->node);
    kfree(job);
  }
}

static void vfs_prefetch_start(void) {
  if (__atomic_load_n(&vfs_prefetch_up, __ATOMIC_ACQUIRE))
    return;

  int expected = 0;
  if (!__atomic_compare_exchange_n(&vfs_prefetch_starting, &expected, 1, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;

  wait_queue_init(&vfs_prefetch_wait);
  /* One worker kept the device at queue depth one: every async window
   * waited behind the previous one while demand faults queued behind both.
   * A second worker overlaps two windows; pages are inserted as loading, so
   * workers and demand readers never fill the same page twice. */
  struct thread *worker =
      sched_create_kernel_thread(vfs_prefetch_worker, NULL, true);
  if (worker) {
    strcpy(worker->comm, "vfs-prefetch");
    struct thread *second =
        sched_create_kernel_thread(vfs_prefetch_worker, NULL, true);
    if (second)
      strcpy(second->comm, "vfs-prefetch");
    __atomic_store_n(&vfs_prefetch_up, 1, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&vfs_prefetch_starting, 0, __ATOMIC_RELEASE);
  }
}

void vfs_cache_prefetch_async(vfs_node_t *node, uint32_t offset,
                              uint32_t length) {
  if (!node || !length)
    return;

  vfs_prefetch_start();
  if (!__atomic_load_n(&vfs_prefetch_up, __ATOMIC_ACQUIRE)) {
    /* No worker (early boot or OOM): keep the caller synchronous. */
    vfs_cache_readahead(node, offset, length);
    return;
  }

  struct vfs_prefetch_job *job = kmalloc(sizeof(*job));
  if (!job) {
    vfs_cache_readahead(node, offset, length);
    return;
  }

  vfs_open(node);
  job->node = node;
  job->offset = offset;
  job->length = length;
  job->next = NULL;

  bool queued = false;
  bool merged = false;
  uint32_t new_end = offset + length;
  if (new_end < offset)
    new_end = UINT32_MAX;
  spinlock_acquire(&vfs_prefetch_lock);
  for (struct vfs_prefetch_job *it = vfs_prefetch_head; it; it = it->next) {
    if (it->node != node)
      continue;
    uint32_t it_end = it->offset + it->length;
    if (it_end < it->offset)
      it_end = UINT32_MAX;
    if (offset >= it->offset && new_end <= it_end) {
      merged = true;
      break;
    }
    if (offset <= it_end && new_end >= it->offset) {
      uint32_t lo = offset < it->offset ? offset : it->offset;
      uint32_t hi = new_end > it_end ? new_end : it_end;
      if (hi - lo <= 1024u * 1024u) {
        it->offset = lo;
        it->length = hi - lo;
        merged = true;
        break;
      }
    }
  }
  if (!merged && vfs_prefetch_depth < VFS_PREFETCH_QUEUE_MAX) {
    if (vfs_prefetch_tail)
      vfs_prefetch_tail->next = job;
    else
      vfs_prefetch_head = job;
    vfs_prefetch_tail = job;
    vfs_prefetch_depth++;
    queued = true;
  }
  spinlock_release(&vfs_prefetch_lock);

  if (!queued) {
    /* Merged into an existing job, or queue full: release our extra ref. */
    vfs_close(node);
    kfree(job);
    return;
  }

  wait_queue_wake_one(&vfs_prefetch_wait);
}

/*
 * Readahead for a cold page fault on a file mapping (ELF text/data, mmap).
 * The faulting process waits only for a 128 KB synchronous window; the next
 * window goes to the vfs-prefetch worker so the disk stays busy while the
 * process runs.  Each further cold fault on the same file doubles that async
 * window (256 KB .. 1 MB), so a large library is read
 * in a handful of big requests instead of one blocking 128 KB read per fault.
 */
#define FAULT_RA_SYNC_BYTES (128u * 1024u)
#define FAULT_RA_ASYNC_MIN (256u * 1024u)
/* Bound one speculative job to four 256 KiB runs so sparse library
 * faults do not monopolize the prefetch worker. */
#define FAULT_RA_ASYNC_MAX (1024u * 1024u)
#define FAULT_RA_ASYNC_FILE_MAX (256u * 1024u * 1024u)

void vfs_cache_fault_readahead(vfs_node_t *node, uint32_t offset) {
  if (!node || !node->read || (node->flags & FS_TYPE_MASK) != FS_FILE)
    return;
  offset &= ~(PAGE_SIZE - 1);
  uint32_t win_off = offset & ~(FAULT_RA_SYNC_BYTES - 1);
  (void)vfs_cache_readahead(node, win_off, FAULT_RA_SYNC_BYTES);
  if (win_off < offset) {
    vfs_page_t *p = vfs_cache_lookup(node, offset);
    if (p)
      vfs_cache_put(node, p);
    else
      (void)vfs_cache_readahead(node, offset, FAULT_RA_SYNC_BYTES);
  }

  /* Huge mappings (databases, VM images) are usually accessed randomly; a
   * 1 MB read per fault there would waste I/O and memory.  Binaries and
   * shared libraries are well below this. */
  if (node->length > FAULT_RA_ASYNC_FILE_MAX)
    return;
  uint32_t async_off = win_off + FAULT_RA_SYNC_BYTES;
  if (async_off <= offset)
    async_off = offset + FAULT_RA_SYNC_BYTES;
  if (async_off <= offset || async_off >= node->length)
    return;

  spinlock_acquire(&node->pages_lock);
  uint32_t win = node->fault_ra_window;
  win = win ? win * 2 : FAULT_RA_ASYNC_MIN;
  if (win > FAULT_RA_ASYNC_MAX)
    win = FAULT_RA_ASYNC_MAX;
  node->fault_ra_window = win;
  spinlock_release(&node->pages_lock);

  vfs_cache_prefetch_async(node, async_off, win);
}

/* ── Demand-based exec prefetch ──────────────────────────────────────────────
 * The first EXEC_PROFILE_WINDOW cold file-backed faults of a process are
 * recorded against its executable (current->exe_path), one 128 KB window per
 * fault.  The next exec of that executable queues the same windows as
 * background readahead, so a repeat launch finds its startup pages cached.
 * Profiles last for the current boot.  Each recorded node holds a reference,
 * so it stays valid while its profile exists.  Nothing is evicted: once the
 * table is full, new executables are not recorded. */
#define EXEC_PROFILE_SLOTS 64
#define EXEC_PROFILE_ENTRIES 32
#define EXEC_PROFILE_WINDOW 64
#define EXEC_PROFILE_RA_BYTES FAULT_RA_SYNC_BYTES

struct exec_profile_entry {
  vfs_node_t *node;
  uint32_t offset;
};

struct exec_profile {
  bool used;
  uint32_t count;
  char exe[256];
  struct exec_profile_entry ent[EXEC_PROFILE_ENTRIES];
};

static struct exec_profile exec_profiles[EXEC_PROFILE_SLOTS];
static spinlock_t exec_profile_lock = SPINLOCK_INIT;

void vfs_exec_profile_note_cold(vfs_node_t *node, uint32_t offset,
                                const char *exe, uint64_t cold_index) {
  if (!node || !exe || !exe[0] || cold_index > EXEC_PROFILE_WINDOW)
    return;
  offset &= ~(uint32_t)(EXEC_PROFILE_RA_BYTES - 1);

  spinlock_acquire(&exec_profile_lock);
  struct exec_profile *prof = NULL;
  struct exec_profile *spare = NULL;
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    struct exec_profile *p = &exec_profiles[i];
    if (!p->used) {
      if (!spare)
        spare = p;
    } else if (strcmp(p->exe, exe) == 0) {
      prof = p;
      break;
    }
  }
  if (!prof && spare) {
    prof = spare;
    prof->used = true;
    prof->count = 0;
    strncpy(prof->exe, exe, sizeof(prof->exe) - 1);
    prof->exe[sizeof(prof->exe) - 1] = '\0';
  }
  if (prof && prof->count < EXEC_PROFILE_ENTRIES) {
    bool seen = false;
    for (uint32_t j = 0; j < prof->count && !seen; j++)
      seen = prof->ent[j].node == node && prof->ent[j].offset == offset;
    if (!seen) {
      vfs_node_ref(node);
      prof->ent[prof->count].node = node;
      prof->ent[prof->count].offset = offset;
      prof->count++;
    }
  }
  spinlock_release(&exec_profile_lock);
}

void vfs_exec_profile_prefetch(const char *exe) {
  struct exec_profile_entry todo[EXEC_PROFILE_ENTRIES];
  uint32_t n = 0;
  if (!exe || !exe[0])
    return;

  spinlock_acquire(&exec_profile_lock);
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    struct exec_profile *p = &exec_profiles[i];
    if (p->used && strcmp(p->exe, exe) == 0) {
      n = p->count;
      for (uint32_t j = 0; j < n; j++) {
        todo[j] = p->ent[j];
        vfs_node_ref(todo[j].node); /* keeps the node alive after unlock */
      }
      break;
    }
  }
  spinlock_release(&exec_profile_lock);

  for (uint32_t j = 0; j < n; j++) {
    /* The async queue takes its own reference.  If the queue is full the
     * window is left to demand paging rather than blocking the exec. */
    vfs_cache_prefetch_async(todo[j].node, todo[j].offset,
                             EXEC_PROFILE_RA_BYTES);
    vfs_close(todo[j].node);
  }
}

void vfs_exec_profile_invalidate(void) {
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    vfs_node_t *nodes[EXEC_PROFILE_ENTRIES];
    uint32_t n = 0;
    spinlock_acquire(&exec_profile_lock);
    struct exec_profile *p = &exec_profiles[i];
    if (p->used) {
      n = p->count;
      for (uint32_t j = 0; j < n; j++)
        nodes[j] = p->ent[j].node;
      p->count = 0;
      p->used = false;
      p->exe[0] = '\0';
    }
    spinlock_release(&exec_profile_lock);

    for (uint32_t j = 0; j < n; j++)
      vfs_close(nodes[j]);
  }
}

void vfs_exec_profile_drop_node(vfs_node_t *node) {
  if (!node)
    return;
  uint32_t dropped = 0;
  spinlock_acquire(&exec_profile_lock);
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    struct exec_profile *p = &exec_profiles[i];
    if (!p->used)
      continue;
    for (uint32_t j = 0; j < p->count;) {
      if (p->ent[j].node == node) {
        p->ent[j] = p->ent[--p->count];
        dropped++;
      } else {
        j++;
      }
    }
  }
  spinlock_release(&exec_profile_lock);

  for (uint32_t i = 0; i < dropped; i++)
    vfs_close(node);
}

uint32_t vfs_cache_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer) {
  if (!node || !buffer || !size || offset >= node->length)
    return 0;
  uint32_t requested_size = size;
  if (size > node->length - offset)
    size = node->length - offset;

  cache_touch(node);
  bool user_dst = is_user_ptr((uint64_t)buffer);

  /* Adaptive on-demand readahead window evaluation: deferred until a cache
   * miss so warm-cache reads never contend on node->pages_lock. */
  bool ra_evaluated = false;
  uint32_t ra_window = 0;

  uint32_t done = 0;
  while (done < size) {
    uint32_t current = offset + done;
    uint32_t page_offset = current & ~(PAGE_SIZE - 1);
    uint32_t in_page = current & (PAGE_SIZE - 1);
    uint32_t remaining = size - done;

    if (in_page + remaining > PAGE_SIZE) {
      uint32_t want_pages = (in_page + remaining + PAGE_SIZE - 1) >> 12;
      if (want_pages > 16)
        want_pages = 16;
      vfs_page_t *batch[16];
      uint32_t got =
          vfs_cache_lookup_batch(node, page_offset, batch, want_pages);
      if (got > 0) {
        bool batch_ok = true;
        uint32_t idx = 0;
        for (; idx < got; idx++) {
          vfs_page_t *bp = batch[idx];
          if (__atomic_load_n(&bp->loading, __ATOMIC_ACQUIRE) ||
              !bp->uptodate || !bp->frame_phys) {
            batch_ok = false;
            break;
          }
          uint32_t cur_in_page = (offset + done) & (PAGE_SIZE - 1);
          uint32_t bcount = PAGE_SIZE - cur_in_page;
          if (bcount > size - done)
            bcount = size - done;
          if (user_dst) {
            unsigned long uncopied = copy_to_user(
                buffer + done,
                (uint8_t *)PHYS_TO_VIRT(bp->frame_phys) + cur_in_page,
                bcount);
            uint32_t copied = bcount - (uint32_t)uncopied;
            done += copied;
            vfs_cache_put(node, bp);
            if (uncopied > 0) {
              for (uint32_t j = idx + 1; j < got; j++)
                vfs_cache_put(node, batch[j]);
              return done;
            }
          } else {
            memcpy(buffer + done,
                   (uint8_t *)PHYS_TO_VIRT(bp->frame_phys) + cur_in_page,
                   bcount);
            vfs_cache_put(node, bp);
            done += bcount;
          }
        }
        if (!batch_ok) {
          for (uint32_t j = idx; j < got; j++)
            vfs_cache_put(node, batch[j]);
        } else {
          continue;
        }
      }
      current = offset + done;
      page_offset = current & ~(PAGE_SIZE - 1);
      in_page = current & (PAGE_SIZE - 1);
    }

    uint32_t count = PAGE_SIZE - in_page;
    if (count > size - done)
      count = size - done;

    vfs_page_t *page = vfs_cache_lookup(node, page_offset);
    if (!page && !ra_evaluated && (node->flags & FS_TYPE_MASK) == FS_FILE &&
        node->read) {
      ra_evaluated = true;
      spinlock_acquire(&node->pages_lock);
      if (offset == node->ra_prev_offset ||
          (offset == 0 && node->length > PAGE_SIZE)) {
        node->ra_seq_hits++;
        if (node->ra_window == 0) {
          if (node->length <= 256 * 1024) {
            uint32_t aligned = (node->length + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            node->ra_window = aligned ? aligned : PAGE_SIZE;
          } else {
            node->ra_window = 64 * 1024;
          }
        } else if (node->ra_seq_hits >= 2 && node->ra_window < 256 * 1024) {
          node->ra_window *= 2;
          if (node->ra_window > 256 * 1024)
            node->ra_window = 256 * 1024;
        }
      } else {
        node->ra_seq_hits = 0;
        node->ra_window = 0;
      }
      node->ra_prev_offset = offset + size;
      ra_window = node->ra_window;
      spinlock_release(&node->pages_lock);
    }
    if (!page && ra_window > 0) {
      uint32_t ra_bytes = ra_window;
      if (ra_bytes < size - done)
        ra_bytes = size - done;
      (void)vfs_cache_readahead(node, page_offset, ra_bytes);
      page = vfs_cache_lookup(node, page_offset);

      /* When sequential access is sustained, queue background prefetch
       * for the upcoming window to overlap CPU processing with disk I/O. */
      if (node->ra_seq_hits >= 3 && page_offset + ra_bytes < node->length) {
        vfs_cache_prefetch_async(node, page_offset + ra_bytes, ra_window);
      }
    }
    if (page) {
      /* Readahead and the exec-time prefetcher publish a page before its
       * frame is filled (loading=true), and a failed fill can leave a page
       * parked until its owner invalidates it.  Copying the frame here would
       * hand the caller zeros or stale bytes and turn a transient fill
       * failure into a silent short read.  Confirm readiness the same way
       * the fault path does and let get_or_create() wait/retry instead. */
      bool ready = (!__atomic_load_n(&page->loading, __ATOMIC_ACQUIRE) &&
                    page->uptodate && page->frame_phys);
      if (__builtin_expect(!ready, 0)) {
        spinlock_acquire(&node->pages_lock);
        ready = (!page->loading && page->uptodate && page->frame_phys);
        spinlock_release(&node->pages_lock);
      }
      if (!ready) {
        vfs_cache_put(node, page);
        page = NULL;
      }
    }
    if (!page) {
      page = vfs_cache_get_or_create(node, page_offset);
    }
    if (!page) {
      /* offset < node->length here, so this is an I/O or allocation
       * failure, not EOF.  Make it visible instead of returning a silent
       * zero-length read (musl then reports "No error information"). */
      static uint32_t cache_read_failures;
      uint32_t failure_count =
          __atomic_add_fetch(&cache_read_failures, 1, __ATOMIC_RELAXED);
      if (vfs_should_log_failure(failure_count)) {
        struct thread *current = sched_get_current();
        uint64_t request_end = (uint64_t)offset + requested_size;
        uint64_t cached_pages =
            __atomic_load_n(&vfs_cached_pages, __ATOMIC_RELAXED);
        kprintf("[VFS] page-cache read failed node='%s' inode=%u "
              "type=0x%x flags=0x%x node_size=%u "
              "request=[%u,%llu) effective_size=%u failed_page=%u "
              "in_page=%u done=%u remaining=%u read_cb=%u "
              "cached_pages=%llu comm='%s' tid=%u\n",
              node->name, node->inode, node->flags & FS_TYPE_MASK,
              node->flags, node->length, offset,
              (unsigned long long)request_end, size, page_offset, in_page,
              done, size - done, node->read != NULL,
              (unsigned long long)cached_pages,
              (current && current->comm[0]) ? current->comm : "?",
              current ? current->tid : 0);
      }
      break;
    }
    if (user_dst) {
      unsigned long uncopied = copy_to_user(
          buffer + done,
          (uint8_t *)PHYS_TO_VIRT(page->frame_phys) + in_page, count);
      uint32_t copied = count - (uint32_t)uncopied;
      done += copied;
      vfs_cache_put(node, page);
      if (uncopied > 0)
        break;
    } else {
      memcpy(buffer + done,
             (uint8_t *)PHYS_TO_VIRT(page->frame_phys) + in_page, count);
      vfs_cache_put(node, page);
      done += count;
    }
  }
  return done;
}

/* Remove `key` from the tree and mark the page evicted.  Returns the page, or
 * NULL when it was not cached.  `releasable` is set when the caller must free
 * it: no transient reference existed and no racing put can own the final
 * release (see the packed-refcount note in vfs.h). */
static vfs_page_t *cache_delete_locked(vfs_node_t *node, uint64_t key,
                                       bool *releasable) {
  vfs_page_t *page = vfs_pc_tree_delete(&node->pages, key);
  if (!page)
    return NULL;
  *releasable = vfs_page_evict(page);
  __atomic_sub_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
  return page;
}

/* The waiter holds a page reference. It may retire only that fill, since an
 * earlier waiter could have replaced it before this one regained the CPU. */
static void vfs_cache_invalidate_fill(vfs_node_t *node, vfs_page_t *page,
                                      uint32_t offset) {
  uint64_t key = cache_key(offset);
  bool removed = false;
  bool releasable = false;
  spinlock_acquire(&node->pages_lock);
  if (vfs_pc_tree_lookup(&node->pages, key) == page &&
      (page->loading || !page->uptodate)) {
    removed = cache_delete_locked(node, key, &releasable) != NULL;
  }
  spinlock_release(&node->pages_lock);
  if (removed)
    vfs_page_load_wake(page);
}

void vfs_cache_invalidate(vfs_node_t *node, uint32_t offset) {
  if (!node)
    return;
  bool releasable = false;
  spinlock_acquire(&node->pages_lock);
  vfs_page_t *page = cache_delete_locked(node, cache_key(offset), &releasable);
  spinlock_release(&node->pages_lock);
  if (page && releasable)
    cache_page_release(page);
}

struct key_batch {
  uint64_t keys[CACHE_BATCH];
  uint32_t count;
  uint64_t invalid_keys[CACHE_BATCH];
  uint32_t invalid_count;
  uint64_t first;
  uint64_t last;
  bool unused_only;
};

static bool collect_keys(uint64_t key, void *value, void *opaque) {
  struct key_batch *batch = opaque;
  if (key < batch->first || key > batch->last)
    return true;
  vfs_page_t *page = value;
  if (!page_value_valid(page)) {
    cache_report_invalid_value(value);
    batch->invalid_keys[batch->invalid_count++] = key;
    return batch->count + batch->invalid_count < CACHE_BATCH;
  }
  if (batch->unused_only &&
      (vfs_page_ref_count(page) || page->dirty || page->loading ||
       page->writeback || pmm_get_ref((void *)page->frame_phys) != 1))
    return true;
  batch->keys[batch->count++] = key;
  return batch->count + batch->invalid_count < CACHE_BATCH;
}

static void cache_remove_range(vfs_node_t *node, uint64_t first, uint64_t last,
                               bool unused_only) {
  while (1) {
    struct key_batch batch = {
        .first = first, .last = last, .unused_only = unused_only};
    bool complete = vfs_pc_tree_for_each_range(&node->pages, first, last,
                                               collect_keys, &batch);
    if (!batch.count && !batch.invalid_count)
      break;
    /* Invalid leaves are opaque garbage: unlink them, but never pass them to
     * vfs_page_evict() or free. Keeping them in the tree makes every reclaim
     * and sync scan report the same corruption indefinitely. */
    for (uint32_t i = 0; i < batch.invalid_count; i++) {
      if (vfs_pc_tree_delete(&node->pages, batch.invalid_keys[i]))
        __atomic_sub_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
    }
    for (uint32_t i = 0; i < batch.count; i++) {
      bool releasable = false;
      vfs_page_t *page =
          cache_delete_locked(node, batch.keys[i], &releasable);
      if (page && releasable)
        cache_page_release(page);
    }
    if (complete)
      break;
  }
}

void vfs_cache_invalidate_range(vfs_node_t *node, uint32_t offset,
                                uint32_t length) {
  if (!node || !length)
    return;
  uint64_t first = cache_key(offset);
  uint64_t end = (uint64_t)offset + length - 1;
  uint64_t last = end >> 12;
  spinlock_acquire(&node->pages_lock);
  cache_remove_range(node, first, last, false);
  spinlock_release(&node->pages_lock);
}

void vfs_cache_update_or_invalidate(vfs_node_t *node, uint32_t offset,
                                    uint32_t length, const uint8_t *buffer) {
  if (!node || !length)
    return;

  bool user = buffer && is_user_ptr((uint64_t)buffer);
  uint8_t *staged = user ? kmalloc(PAGE_SIZE) : NULL;
  if (user && !staged) {
    vfs_cache_invalidate_range(node, offset, length);
    return;
  }
  uint32_t written = 0;
  while (written < length) {
    uint32_t cur_offset = offset + written;
    uint32_t page_offset = cur_offset & (PAGE_SIZE - 1);
    uint32_t to_copy = PAGE_SIZE - page_offset;
    if (to_copy > length - written)
      to_copy = length - written;

    /* A user fault can reclaim this very node's cache. Fault before taking
     * pages_lock, otherwise reclaim recursively waits on our own lock. */
    if (user && copy_from_user(staged, buffer + written, to_copy)) {
      vfs_cache_invalidate_range(node, cur_offset, to_copy);
      written += to_copy;
      continue;
    }
    const uint8_t *source = user ? staged : (buffer ? buffer + written : NULL);
    spinlock_acquire(&node->pages_lock);
    vfs_page_t *page = vfs_pc_tree_lookup(&node->pages, cache_key(cur_offset));
    if (page && !page_value_valid(page)) {
      cache_drop_invalid_locked(node, cur_offset, page);
      page = NULL;
    }
    if (page && page->loading) {
      /* A disk fill that started before this write may still contain stale
       * bytes (or observe the old on-disk inode size). Retire it so the fill
       * cannot publish that snapshot as an uptodate page after the write. */
      bool releasable = false;
      vfs_page_t *evicted =
          cache_delete_locked(node, cache_key(cur_offset), &releasable);
      if (evicted && releasable)
        cache_page_release(evicted);
    } else if (page && page->frame_phys && !vfs_page_is_evicted(page)) {
      if (page->uptodate) {
        void *page_virt = PHYS_TO_VIRT(page->frame_phys);
        if (source)
          memcpy((uint8_t *)page_virt + page_offset, source, to_copy);
      } else {
        cache_remove_range(node, cache_key(cur_offset), cache_key(cur_offset), false);
      }
    }
    spinlock_release(&node->pages_lock);

    written += to_copy;
  }
  kfree(staged);
}

static void cache_destroy_value(void *value) {
  vfs_page_t *page = value;
  if (!page_value_valid(page)) {
    cache_report_invalid_value(value);
    return;
  }
  __atomic_sub_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
  if (vfs_page_evict(page))
    cache_page_release(page);
}

void vfs_cache_clear(vfs_node_t *node) {
  if (!vfs_node_is_alive(node))
    return;
  spinlock_acquire(&node->pages_lock);
  /* Unlink before the tree goes: the final close frees the node right after
   * this, and the registry must not reach it again. */
  cache_unregister_locked(node);
  vfs_pc_tree_destroy(&node->pages, cache_destroy_value);
  spinlock_release(&node->pages_lock);
}

void vfs_cache_clear_unused(vfs_node_t *node) {
  if (!vfs_node_is_alive(node) || !(node->flags & FS_PAGE_CACHE))
    return;
  spinlock_acquire(&node->pages_lock);
  cache_remove_range(node, 0, UINT64_MAX, true);
  spinlock_release(&node->pages_lock);
}

/* Reclaim and sync used to restart the radix-tree walk from the root for
 * every page they handled: a file with D dirty (or cold) pages paid O(D^2)
 * leaf visits, and sync called node->write once per 4 KiB page, so ext2/ext4
 * committed one journal transaction per page - their internal batching only
 * pays off for a longer call.  Both now collect up to CACHE_BATCH candidates
 * per walk and process the batch as a unit: sync coalesces runs of adjacent
 * dirty pages into single node->write calls (the gather copy is noise next
 * to the journalled transaction it saves), reclaim drops the whole batch
 * under the one lock hold.  Each walk stays bounded, so no pages_lock hold
 * (with interrupts masked) grows with the file size. */

struct reclaim_batch {
  uint64_t keys[CACHE_BATCH];
  uint32_t count;
  uint64_t invalid_keys[CACHE_BATCH];
  uint32_t invalid_count;
};

static bool collect_reclaimable(uint64_t key, void *value, void *opaque) {
  struct reclaim_batch *batch = opaque;
  vfs_page_t *page = value;
  if (!page_value_valid(page)) {
    cache_report_invalid_value(value);
    batch->invalid_keys[batch->invalid_count++] = key;
    return batch->count + batch->invalid_count < CACHE_BATCH;
  }
  /* Ineligible pages do not end the walk: the batch passes over mapped,
   * dirty and in-flight pages looking for clean ones.  The old per-walk
   * least-recently-used pick is dropped for the bounded walk; reclaim only
   * needs clean unmapped pages, and their content is on disk. */
  if (vfs_page_ref_count(page) || page->dirty || page->loading ||
      page->writeback || pmm_get_ref((void *)page->frame_phys) != 1)
    return true;
  batch->keys[batch->count++] = key;
  return batch->count + batch->invalid_count < CACHE_BATCH;
}

size_t vfs_cache_reclaim(vfs_node_t *node, size_t target) {
  if (!node || !target)
    return 0;
  size_t reclaimed = 0;
  if (!spinlock_try_acquire(&node->pages_lock))
    return 0;
  while (reclaimed < target) {
    struct reclaim_batch batch = {0};
    vfs_pc_tree_for_each(&node->pages, collect_reclaimable, &batch);
    /* Invalid leaves are opaque garbage: unlink them, but never pass them to
     * vfs_page_evict() or free.  Leaving them in the tree makes every later
     * scan report the same corruption indefinitely. */
    uint32_t invalid_deleted = 0;
    for (uint32_t i = 0; i < batch.invalid_count; i++) {
      if (vfs_pc_tree_delete(&node->pages, batch.invalid_keys[i])) {
        __atomic_sub_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
        invalid_deleted++;
      }
    }
    uint32_t deleted = 0;
    for (uint32_t i = 0; i < batch.count && reclaimed < target; i++) {
      bool releasable = false;
      vfs_page_t *page = cache_delete_locked(node, batch.keys[i], &releasable);
      if (!page)
        continue;
      if (releasable)
        cache_page_release(page);
      reclaimed++;
      deleted++;
    }
    /* A walk that removed nothing - no candidate deleted, no invalid leaf
     * unlinked - has exhausted what this tree can give, so stop. */
    if (!deleted && !invalid_deleted)
      break;
  }
  spinlock_release(&node->pages_lock);
  return reclaimed;
}

/* Unlink a node whose tree is empty, so later walks skip it. try-lock: the
 * walk must not wait on a node whose pages_lock the caller may already hold
 * (OOM can run inside an insert). A miss just leaves the node for next time. */
static void vfs_pc_prune(vfs_node_t *node) {
  if (!spinlock_try_acquire(&node->pages_lock))
    return;
  if (node->pages.entries == 0)
    cache_unregister_locked(node);
  spinlock_release(&node->pages_lock);
}

/* What a registry walk does to each node it visits. */
enum vfs_pc_walk_mode {
  VFS_PC_WALK_CLEAN,     /* release clean pages, any age (pressure, OOM) */
  VFS_PC_WALK_IDLE,      /* release clean pages of nodes idle for VFS_PC_IDLE_MS */
  VFS_PC_WALK_WRITEBACK, /* write back dirty pages; nothing is released */
};

/* Visit up to `target` pages' worth of registered files, each node once.
 * Visited nodes rotate to the tail, so repeated calls spread the work.
 * Bounded: the visit count is fixed on entry, and nothing allocates. */
static size_t vfs_pc_walk(size_t target, enum vfs_pc_walk_mode mode) {
  size_t reclaimed = 0;
  spinlock_acquire(&vfs_pc_nodes_lock);
  uint32_t budget = vfs_pc_node_count;
  spinlock_release(&vfs_pc_nodes_lock);

  while (reclaimed < target && budget--) {
    vfs_node_t *node = NULL;
    spinlock_acquire(&vfs_pc_nodes_lock);
    if (!list_empty(&vfs_pc_nodes)) {
      node = list_first_entry(&vfs_pc_nodes, vfs_node_t, pc_link);
      list_del(&node->pc_link);
      list_add_tail(&node->pc_link, &vfs_pc_nodes);
      if (mode == VFS_PC_WALK_IDLE &&
          lapic_timer_get_ms() - node->pc_last_ms < VFS_PC_IDLE_MS)
        node = NULL;
      /* A zero refcount means the node is on its way out; its last close
       * unlinks it, so skip it rather than revive it. */
      else if (!vfs_node_tryref(node))
        node = NULL;
    }
    spinlock_release(&vfs_pc_nodes_lock);
    if (!node)
      continue;
    /* Directories and other non-file nodes keep their pages, as the dentry
     * path has always done. Only file pages are reclaimed or written here. */
    if ((node->flags & FS_TYPE_MASK) == FS_FILE) {
      if (mode == VFS_PC_WALK_WRITEBACK) {
        vfs_pc_stat_writeback_nodes++;
        vfs_cache_sync(node);
      } else {
        size_t got = vfs_cache_reclaim(node, target - reclaimed);
        reclaimed += got;
        if (mode == VFS_PC_WALK_IDLE)
          vfs_pc_stat_idle_reclaimed += got;
      }
    }
    vfs_pc_prune(node);
    vfs_close(node);
  }
  return reclaimed;
}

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

// OOM and drop_caches hook (heap_oom_reclaim, procfs drop_caches). Serves the
// caller's own mappings and the dentry cache first, then every other file that
// still holds cached pages.
size_t mm_file_cache_reclaim(size_t target) {
  if (!target)
    return 0;
  size_t reclaimed = mm_file_cache_reclaim_mapped(target);
  if (reclaimed < target)
    reclaimed += vfs_pc_walk(target - reclaimed, VFS_PC_WALK_CLEAN);
  return reclaimed;
}

/* Background idle trim. Runs on its own kernel thread. Each pass releases the
 * clean pages of files nothing has touched for VFS_PC_IDLE_MS, so a file read
 * once does not stay resident until memory runs out. */
static void vfs_pc_trim_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    self->state = THREAD_SLEEPING;
    self->wakeup_ticks = lapic_timer_get_ticks() + VFS_PC_TRIM_PERIOD_MS;
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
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
#define KSWAPD_PRESSURE_MS 5u
#define KSWAPD_LOG_INTERVAL_MS 1000u
#define KSWAPD_WRITEBACK_PERIOD_MS 3600000u /* DIAGNOSTIC: pass disabled, revert */

extern void kmem_cache_shrink_all(void) __attribute__((weak));
extern size_t heap_shrink_empty(void) __attribute__((weak));
extern size_t ramdisk_reclaim_pages(size_t target_pages) __attribute__((weak));

static size_t kswapd_low_pages;
static size_t kswapd_high_pages;
static uint32_t kswapd_wanted;
static uint64_t kswapd_passes;
static uint64_t kswapd_pages_reclaimed;
static uint64_t kswapd_last_log_ms;

static void kswapd_wake(void) {
  __atomic_store_n(&kswapd_wanted, 1, __ATOMIC_RELEASE);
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

static uint64_t kswapd_last_pressure_writeback_ms;
static uint64_t kswapd_last_shrink_ms;
static uint32_t kswapd_backoff_ms = KSWAPD_PRESSURE_MS;

/* Returns the pages this pass released. */
static size_t kswapd_pass(void) {
  size_t free_pages = pmm_get_free_pages_including_pcp();
  if (free_pages >= kswapd_high_pages) {
    kswapd_active = false;
    return 0;
  }
  kswapd_passes++;

  size_t reclaimed =
      vfs_pc_walk(kswapd_high_pages - free_pages, VFS_PC_WALK_CLEAN);
  free_pages = pmm_get_free_pages_including_pcp();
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
    if (wanted || pressure)
      got = kswapd_pass();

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
    } else {
      kswapd_backoff_ms = KSWAPD_PRESSURE_MS;
    }

    self->state = THREAD_SLEEPING;
    self->wakeup_ticks = lapic_timer_get_ticks() + sleep_ms;
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
  }
}

void vfs_pc_kswapd_init(void) {
  size_t usable_pages = pmm_get_usable_memory() / PAGE_SIZE;
  kswapd_low_pages = usable_pages / 32;
  if (kswapd_low_pages < 4096)
    kswapd_low_pages = 4096;
  kswapd_high_pages = usable_pages / 16;
  if (kswapd_high_pages < 8192)
    kswapd_high_pages = 8192;
  if (!sched_create_kernel_thread(kswapd_worker, NULL, true)) {
    kprintf("%s", ("[KSWAPD] off: no worker thread\n"));
    return;
  }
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
};

/* Write-call size for one coalesced run.  ext2/ext4 close one journal
 * transaction per 32 data blocks, so a 32-page call is exactly that at 4 KiB
 * blocks; readahead stages at the same bound, keeping the contiguous
 * allocation at 128 KiB. */
#define CACHE_SYNC_RUN_PAGES 32u

static bool collect_dirty(uint64_t key, void *value, void *opaque) {
  struct dirty_batch *batch = opaque;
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
  while (1) {
    struct dirty_batch batch = {0};
    spinlock_acquire(&node->pages_lock);
    vfs_pc_tree_for_each(&node->pages, collect_dirty, &batch);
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
      continue;
    }
    if (!invalid_deleted)
      break;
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

struct phase4_file {
  uint8_t *data;
  uint32_t length;
  uint32_t read_calls;
  uint32_t write_calls;
};

static uint32_t phase4_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
  struct phase4_file *file = node->device;
  file->read_calls++;
  if (offset >= file->length)
    return 0;
  if (size > file->length - offset)
    size = file->length - offset;
  memcpy(buffer, file->data + offset, size);
  return size;
}

static uint32_t phase4_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  struct phase4_file *file = node->device;
  file->write_calls++;
  if (offset >= file->length)
    return 0;
  if (size > file->length - offset)
    size = file->length - offset;
  memcpy(file->data + offset, buffer, size);
  return size;
}

bool vfs_cache_phase4_stress_test(void) {
  const uint32_t file_size = 3u * PAGE_SIZE + 123u;
  const uint32_t read_offset = PAGE_SIZE - 37u;
  const uint32_t read_size = PAGE_SIZE + 211u;
  size_t cached_before = vfs_cache_page_count();
  struct phase4_file file = {0};
  vfs_node_t node;
  bool pass = true;

  file.data = kmalloc(file_size);
  uint8_t *buffer = kmalloc(read_size);
  uint8_t *second = kmalloc(read_size);
  if (!file.data || !buffer || !second) {
    if (file.data)
      kfree(file.data);
    if (buffer)
      kfree(buffer);
    if (second)
      kfree(second);
    return false;
  }
  file.length = file_size;
  for (uint32_t i = 0; i < file_size; i++)
    file.data[i] = (uint8_t)((i * 29u + (i >> 5) + 17u) & 0xffu);

  vfs_node_init(&node);
  node.flags = FS_FILE | FS_PAGE_CACHE;
  node.length = file_size;
  node.device = &file;
  node.read = phase4_read;
  node.write = phase4_write;

  if (vfs_read(&node, read_offset, read_size, buffer) != read_size ||
      memcmp(buffer, file.data + read_offset, read_size))
    pass = false;
  uint32_t reads_after_fill = file.read_calls;
  for (uint32_t i = 0; pass && i < 100000u; i++) {
    if (vfs_read(&node, read_offset, read_size, second) != read_size ||
        memcmp(second, buffer, read_size))
      pass = false;
  }
  if (file.read_calls != reads_after_fill || reads_after_fill != 3u)
    pass = false;

  vfs_page_t *mapped = vfs_cache_get_or_create(&node, PAGE_SIZE);
  vfs_page_t *shared = vfs_cache_lookup(&node, PAGE_SIZE);
  if (!mapped || !shared || mapped->frame_phys != shared->frame_phys)
    pass = false;
  if (shared)
    vfs_cache_put(&node, shared);
  if (mapped)
    vfs_cache_put(&node, mapped);

  if (vfs_read(&node, file_size - 19u, 64u, second) != 19u ||
      memcmp(second, file.data + file_size - 19u, 19u))
    pass = false;
  vfs_page_t *past_eof = vfs_cache_lookup(&node, file_size + PAGE_SIZE);
  if (past_eof)
    pass = false;
  if (past_eof)
    vfs_cache_put(&node, past_eof);

  uint8_t replacement[73];
  memset(replacement, 0xa5, sizeof(replacement));
  uint32_t reads_before_write = file.read_calls;
  if (vfs_write(&node, PAGE_SIZE + 9u, sizeof(replacement), replacement) !=
          sizeof(replacement) ||
      file.write_calls != 1u ||
      vfs_read(&node, PAGE_SIZE + 9u, sizeof(replacement), second) !=
          sizeof(replacement) ||
      memcmp(second, replacement, sizeof(replacement)) ||
      file.read_calls != reads_before_write + 1u)
    pass = false;

  vfs_cache_clear(&node);
  pass = pass && vfs_pc_tree_validate(&node.pages) &&
         vfs_cache_page_count() == cached_before;
  kfree(second);
  kfree(buffer);
  kfree(file.data);
  return pass;
}

struct phase5_file {
  uint32_t writes;
  uint32_t last_offset;
  uint8_t first_bytes[64];
  bool fail_writes;
};

static uint32_t phase5_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
  (void)node;
  for (uint32_t i = 0; i < size; i++)
    buffer[i] = (uint8_t)(((offset + i) * 13u + 41u) & 0xffu);
  return size;
}

static uint32_t phase5_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  struct phase5_file *file = node->device;
  file->writes++;
  file->last_offset = offset;
  uint32_t copy = size < sizeof(file->first_bytes) ? size
                                                   : sizeof(file->first_bytes);
  memcpy(file->first_bytes, buffer, copy);
  return file->fail_writes ? 0 : size;
}

bool vfs_cache_phase5_stress_test(void) {
  const uint32_t pages = CACHE_NODE_LIMIT + 64u;
  size_t cached_before = vfs_cache_page_count();
  struct phase5_file file = {0};
  vfs_node_t node;
  bool pass = true;

  vfs_node_init(&node);
  node.flags = FS_FILE | FS_PAGE_CACHE;
  node.length = pages * PAGE_SIZE;
  node.device = &file;
  node.read = phase5_read;
  node.write = phase5_write;

  vfs_page_t *held = vfs_cache_get_or_create(&node, 0);
  if (!held)
    pass = false;
  for (uint32_t i = 1; pass && i < pages; i++) {
    vfs_page_t *page = vfs_cache_get_or_create(&node, i * PAGE_SIZE);
    if (!page)
      pass = false;
    if (page)
      vfs_cache_put(&node, page);
    spinlock_acquire(&node.pages_lock);
    size_t excess = node.pages.entries > CACHE_NODE_LIMIT
                        ? (size_t)(node.pages.entries - CACHE_NODE_LIMIT)
                        : 0;
    spinlock_release(&node.pages_lock);
    if (excess && vfs_cache_reclaim(&node, excess) != excess)
      pass = false;
  }
  spinlock_acquire(&node.pages_lock);
  uint64_t bounded_entries = node.pages.entries;
  spinlock_release(&node.pages_lock);
  vfs_page_t *held_lookup = vfs_cache_lookup(&node, 0);
  if (bounded_entries > CACHE_NODE_LIMIT || !held_lookup)
    pass = false;
  if (held_lookup)
    vfs_cache_put(&node, held_lookup);
  if (held)
    vfs_cache_put(&node, held);

  uint32_t dirty_offset = (pages - 1u) * PAGE_SIZE;
  vfs_page_t *dirty = vfs_cache_get_or_create(&node, dirty_offset);
  uint8_t expected[64];
  memset(expected, 0x6d, sizeof(expected));
  if (!dirty) {
    pass = false;
  } else {
    memcpy(PHYS_TO_VIRT(dirty->frame_phys), expected, sizeof(expected));
    vfs_cache_mark_dirty(&node, dirty_offset);
    vfs_cache_put(&node, dirty);
  }

  file.fail_writes = true;
  vfs_cache_sync(&node);
  dirty = vfs_cache_lookup(&node, dirty_offset);
  if (!dirty || !dirty->dirty || file.writes != 1u)
    pass = false;
  if (dirty)
    vfs_cache_put(&node, dirty);

  file.fail_writes = false;
  vfs_cache_sync(&node);
  dirty = vfs_cache_lookup(&node, dirty_offset);
  if (!dirty || dirty->dirty || file.writes != 2u ||
      file.last_offset != dirty_offset ||
      memcmp(file.first_bytes, expected, sizeof(expected)))
    pass = false;
  if (dirty)
    vfs_cache_put(&node, dirty);

  spinlock_acquire(&node.pages_lock);
  size_t remaining = (size_t)node.pages.entries;
  spinlock_release(&node.pages_lock);
  if (vfs_cache_reclaim(&node, remaining) != remaining)
    pass = false;
  vfs_cache_clear(&node);
  return pass && vfs_pc_tree_validate(&node.pages) &&
         vfs_cache_page_count() == cached_before;
}

/* ── `vfs_selftest=1` / `vfs_bench=1` page-cache pieces ─────────────────────
 *
 * The selftest pins the packed-reference arbitration: a held reference keeps an
 * evicted page alive until its final put, eviction with no users frees right
 * away, and a failed load leaves nothing behind.  The benchmark contrasts the
 * lock-free put against the old lock+IRQ-mask form.
 * Entry points and gating live in vfs.c. */

static uint32_t vfs_ref_selftest_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  (void)node;
  for (uint32_t i = 0; i < size; i++)
    buffer[i] = (uint8_t)(offset + i + 1);
  return size;
}

/* Model a replacement becoming ready while the original I/O is in flight. */
static uint32_t vfs_ref_selftest_replace(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  node->read = vfs_ref_selftest_read;
  void *frame = pmm_alloc_page();
  if (!frame)
    return 0;

  vfs_cache_invalidate(node, offset);
  memset(PHYS_TO_VIRT((uint64_t)frame), 0xa5, PAGE_SIZE);
  vfs_page_t *replacement = vfs_cache_insert(node, offset, (uint64_t)frame);
  if (!replacement) {
    pmm_free_page(frame);
    return 0;
  }
  vfs_cache_put(node, replacement);
  return vfs_ref_selftest_read(node, offset, size, buffer);
}

bool vfs_cache_ref_selftest(void) {
  bool pass = true;
  size_t cached_before = vfs_cache_page_count();
  vfs_node_t node;
  vfs_node_init(&node);
  node.flags = FS_FILE | FS_PAGE_CACHE;
  node.length = 4 * PAGE_SIZE;

  /* 1. A held reference outlives eviction; the last put frees the page. */
  void *frame = pmm_alloc_page();
  if (!frame) {
    vfs_cache_clear(&node);
    return false;
  }
  vfs_page_t *page = vfs_cache_insert(&node, 0, (uint64_t)frame);
  if (!page) {
    pmm_free_page(frame);
    vfs_cache_clear(&node);
    return false;
  }
  vfs_cache_put(&node, page); /* cached, no transient users now */

  vfs_page_t *held = vfs_cache_lookup(&node, 0);
  if (!held || vfs_page_ref_count(held) != 1)
    pass = false;
  if (held) {
    uint64_t held_frame = held->frame_phys;
    vfs_cache_invalidate(&node, 0);
    if (!vfs_page_is_evicted(held) || pmm_get_ref((void *)held_frame) != 1)
      pass = false;
    vfs_page_t *gone = vfs_cache_lookup(&node, 0);
    if (gone) {
      pass = false;
      vfs_cache_put(&node, gone);
    }
    vfs_cache_put(&node, held);
  }

  /* 2. Eviction with no transient users frees immediately. */
  void *frame2 = pmm_alloc_page();
  if (!frame2) {
    pass = false;
  } else {
    vfs_page_t *page2 = vfs_cache_insert(&node, PAGE_SIZE, (uint64_t)frame2);
    if (!page2) {
      pmm_free_page(frame2);
      pass = false;
    } else {
      vfs_cache_put(&node, page2);
      vfs_cache_invalidate(&node, PAGE_SIZE);
    }
  }

  /* 3. A failed load (no read callback) must not stay cached as valid. */
  vfs_page_t *failed = vfs_cache_get_or_create(&node, 2 * PAGE_SIZE);
  if (failed) {
    pass = false;
    vfs_cache_put(&node, failed);
  }
  vfs_page_t *lingering = vfs_cache_lookup(&node, 2 * PAGE_SIZE);
  if (lingering) {
    pass = false;
    vfs_cache_put(&node, lingering);
  }

  /* 4. A parked page whose fill failed must be dropped and refilled instead
   *    of being handed back as a short read. */
  void *frame3 = pmm_alloc_page();
  if (!frame3) {
    pass = false;
  } else {
    vfs_page_t *parked = vfs_cache_insert(&node, 3 * PAGE_SIZE, (uint64_t)frame3);
    if (!parked) {
      pmm_free_page(frame3);
      pass = false;
    } else {
      vfs_cache_put(&node, parked); /* cached, no transient users */
      spinlock_acquire(&node.pages_lock);
      parked->uptodate = false; /* as if the fill had failed */
      spinlock_release(&node.pages_lock);

      node.read = vfs_ref_selftest_read;
      vfs_page_t *refilled = vfs_cache_get_or_create(&node, 3 * PAGE_SIZE);
      if (!refilled) {
        pass = false;
      } else {
        const uint8_t *data =
            (const uint8_t *)PHYS_TO_VIRT(refilled->frame_phys);
        for (uint32_t i = 0; i < PAGE_SIZE; i++) {
          if (data[i] != (uint8_t)(3 * PAGE_SIZE + i + 1))
            pass = false;
        }
        vfs_cache_put(&node, refilled);
      }
      node.read = NULL;
    }
  }

  /* 5. A late fill must leave the replacement in the cache. */
  node.read = vfs_ref_selftest_replace;
  vfs_page_t *replacement = vfs_cache_get_or_create(&node, 0);
  if (!replacement) {
    pass = false;
  } else {
    const uint8_t *data = PHYS_TO_VIRT(replacement->frame_phys);
    if (data[0] != 0xa5)
      pass = false;
    vfs_cache_put(&node, replacement);
  }

  vfs_cache_clear(&node);
  return pass && vfs_pc_tree_validate(&node.pages) &&
         vfs_cache_page_count() == cached_before;
}

/* `vfs_selftest=1`: the lockless page lookup, the tryref protocol that keeps
 * an eviction racing the lookup from reviving a released page, and the
 * deferred reclamation of both pages and radix nodes.  Deterministic: the
 * race window is simulated by invalidating a page while holding the only
 * transient reference. */
bool vfs_cache_lockless_selftest(void) {
  bool pass = true;
  size_t cached_before = vfs_cache_page_count();
  vfs_node_t node;
  vfs_node_init(&node);
  node.flags = FS_FILE | FS_PAGE_CACHE;
  node.length = 128 * PAGE_SIZE;

  /* 1. Both forms agree on a cached page; each hit owns one reference. */
  void *frame = pmm_alloc_page();
  if (!frame) {
    vfs_cache_clear(&node);
    return false;
  }
  vfs_page_t *page = vfs_cache_insert(&node, 0, (uint64_t)frame);
  if (!page) {
    pmm_free_page(frame);
    vfs_cache_clear(&node);
    return false;
  }
  vfs_cache_put(&node, page);

  vfs_page_t *lockless_hit = vfs_cache_lookup(&node, 0);
  vfs_cache_lookup_force_locked = true;
  vfs_page_t *locked_hit = vfs_cache_lookup(&node, 0);
  vfs_cache_lookup_force_locked = false;
  if (!lockless_hit || lockless_hit != locked_hit ||
      vfs_page_ref_count(lockless_hit) != 2)
    pass = false;
  if (locked_hit)
    vfs_cache_put(&node, locked_hit);
  if (lockless_hit)
    vfs_cache_put(&node, lockless_hit);

  /* 2. A stable miss on an empty region returns NULL. */
  vfs_page_t *miss = vfs_cache_lookup(&node, 64 * PAGE_SIZE);
  if (miss) {
    pass = false;
    vfs_cache_put(&node, miss);
  }

  /* 3. A deep leaf (multi-level tree) is found locklessly too. */
  uint32_t sparse_offset = 100 * PAGE_SIZE;
  void *sparse_frame = pmm_alloc_page();
  if (!sparse_frame) {
    pass = false;
  } else {
    vfs_page_t *sparse = vfs_cache_insert(&node, sparse_offset,
                                          (uint64_t)sparse_frame);
    if (!sparse) {
      pmm_free_page(sparse_frame);
      pass = false;
    } else {
      vfs_cache_put(&node, sparse);
      vfs_page_t *sparse_hit = vfs_cache_lookup(&node, sparse_offset);
      if (sparse_hit != sparse)
        pass = false;
      if (sparse_hit)
        vfs_cache_put(&node, sparse_hit);
    }
  }

  /* 4. tryref protocol: an evicted page with a live reference must refuse
   *    new references - that is what stops a lockless reader from reviving a
   *    release the eviction already granted. */
  vfs_page_t *held = vfs_cache_lookup(&node, 0);
  if (!held) {
    pass = false;
  } else {
    vfs_cache_invalidate(&node, 0);
    uint32_t refs_before = held->refs;
    if (vfs_page_tryref(held) || held->refs != refs_before ||
        !vfs_page_is_evicted(held) || vfs_page_ref_count(held) != 1)
      pass = false;
    /* The final put enqueues the release; the page is gone from the tree
     * either way, and the eviction above collapsed its branch node. */
    vfs_cache_put(&node, held);
  }

  /* 5. Reclaim: the deferred release from step 4 (and every radix node the
   *    eviction unlinked) must run on synchronize(), leaving the tree valid. */
  uint64_t freed_before = vfs_rcu_freed_count();
  vfs_rcu_synchronize();
  if (vfs_rcu_freed_count() <= freed_before || vfs_rcu_queued_count() != 0 ||
      !vfs_pc_tree_validate(&node.pages))
    pass = false;

  vfs_cache_clear(&node);
  vfs_rcu_synchronize();
  return pass && vfs_pc_tree_validate(&node.pages) &&
         vfs_cache_page_count() == cached_before;
}

static void vfs_cache_bench_report(const char *name, uint64_t ops,
                                   uint64_t cycles) {
  uint64_t ns = tsc_cycles_to_ns(cycles);
  kprintf("%s", ("[VFS-BENCH] "));
  kprintf("%s", (name));
  kprintf("%s", (": "));
  kprintf("%llu", (unsigned long long)(ops));
  kprintf("%s", (" ops, "));
  kprintf("%llu", (unsigned long long)(ops ? cycles / ops : 0));
  kprintf("%s", (" cycles/op"));
  if (ns) {
    kprintf("%s", (", "));
    kprintf("%llu", (unsigned long long)(ops ? ns / ops : 0));
    kprintf("%s", (" ns/op"));
  }
  kprintf("%c", ('\n'));
}

/* ── Multi-CPU lookup+put scaling ───────────────────────────────────────────
 * The single-CPU pair above cannot attribute contention: several CPUs on the
 * same file can serialize on pages_lock, on the page's refcount line, or not
 * at all.  Run the same fan-out in three shapes and compare each with the
 * single-CPU cycles/op reported above:
 *
 *   same page   - all workers on one page: worst case for both lines
 *   spread page - one page per worker on one node: isolates pages_lock
 *   per node    - one node per worker: the no-sharing baseline
 *
 * `sched_create_kernel_thread` takes no argument, so each worker reads its
 * context from the shared array. */
#define VFS_PC_BENCH_THREADS 3
#define VFS_PC_BENCH_CPUS (VFS_PC_BENCH_THREADS + 1)
#define VFS_PC_BENCH_ITERS 200000

struct vfs_pc_bench_ctx {
  vfs_node_t *node;
  uint32_t offset;
  uint64_t iters;
};

static struct vfs_pc_bench_ctx vfs_pc_bench_ctxs[VFS_PC_BENCH_THREADS];
static volatile uint32_t vfs_pc_bench_go;
static volatile uint32_t vfs_pc_bench_done;

static void vfs_pc_bench_worker(struct vfs_pc_bench_ctx *ctx) {
  while (!__atomic_load_n(&vfs_pc_bench_go, __ATOMIC_ACQUIRE))
    sched_yield();
  for (uint64_t i = 0; i < ctx->iters; i++) {
    vfs_page_t *page = vfs_cache_lookup(ctx->node, ctx->offset);
    if (page)
      vfs_cache_put(ctx->node, page);
  }
  __atomic_add_fetch(&vfs_pc_bench_done, 1, __ATOMIC_ACQ_REL);
}

static void vfs_pc_bench_worker0(void) {
  vfs_pc_bench_worker(&vfs_pc_bench_ctxs[0]);
}
static void vfs_pc_bench_worker1(void) {
  vfs_pc_bench_worker(&vfs_pc_bench_ctxs[1]);
}
static void vfs_pc_bench_worker2(void) {
  vfs_pc_bench_worker(&vfs_pc_bench_ctxs[2]);
}

static uint32_t vfs_readahead_bench_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  (void)node;
  (void)offset;
  memset(buffer, 0x5a, size);
  return size;
}

/* Readahead pair: a 256 KiB window (the 64-page cap) read from a synthetic
 * node, once with the frames taken as PMM runs and filled directly, once with
 * the staging path forced.  The difference is the per-page bounce copy the
 * direct path removed. */
static void vfs_cache_readahead_bench(void) {
  const uint32_t file_bytes = 256u * 1024u;
  const uint32_t rounds = 32;

  kprintf("%s", ("[VFS-BENCH] readahead "));
  kprintf("%llu", (unsigned long long)(file_bytes / 1024));
  kprintf("%s", (" KiB x "));
  kprintf("%llu", (unsigned long long)(rounds));
  kprintf("%s", (" rounds\n"));

  for (uint32_t mode = 0; mode < 2; mode++) {
    vfs_readahead_force_scratch = (mode == 1);

    vfs_node_t node;
    vfs_node_init(&node);
    node.flags = FS_FILE | FS_PAGE_CACHE;
    node.length = file_bytes;
    node.read = vfs_readahead_bench_read;

    uint64_t t0 = rdtsc_fence();
    for (uint32_t round = 0; round < rounds; round++) {
      vfs_cache_readahead(&node, 0, file_bytes);
      vfs_cache_clear(&node);
    }
    uint64_t cycles = rdtsc_fence() - t0;
    vfs_cache_bench_report(mode ? "readahead staged" : "readahead direct",
                           rounds, cycles);
    vfs_cache_clear(&node);
  }

  vfs_readahead_force_scratch = false;
}

static void vfs_pc_bench_print_x100(uint64_t x100) {
  kprintf("%llu", (unsigned long long)(x100 / 100));
  kprintf("%c", ('.'));
  uint64_t frac = x100 % 100;
  if (frac < 10)
    kprintf("%c", ('0'));
  kprintf("%llu", (unsigned long long)(frac));
}

static void vfs_pc_bench_run_phase(const char *name, bool force_locked,
                                   vfs_node_t *const nodes[VFS_PC_BENCH_CPUS],
                                   const uint32_t offsets[VFS_PC_BENCH_CPUS],
                                   uint64_t single_cycles) {
  static void (*const entries[VFS_PC_BENCH_THREADS])(void) = {
      vfs_pc_bench_worker0, vfs_pc_bench_worker1, vfs_pc_bench_worker2};
  uint32_t started = 0;

  vfs_cache_lookup_force_locked = force_locked;
  __atomic_store_n(&vfs_pc_bench_go, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&vfs_pc_bench_done, 0, __ATOMIC_RELEASE);

  for (uint32_t i = 0; i < VFS_PC_BENCH_THREADS; i++) {
    /* Pin one worker per AP: a NULL explicit CPU would put them all on the
     * BSP, which is exactly the serialization the test exists to expose. */
    struct cpu_info *target = cpu_get_info(i + 1);
    if (!target || target->status == CPU_STATUS_OFFLINE)
      break;
    vfs_pc_bench_ctxs[i].node = nodes[i + 1];
    vfs_pc_bench_ctxs[i].offset = offsets[i + 1];
    vfs_pc_bench_ctxs[i].iters = VFS_PC_BENCH_ITERS;
    if (!sched_create_kernel_thread(entries[i], target, true))
      break;
    started++;
  }
  if (!started) {
    vfs_cache_lookup_force_locked = false;
    return;
  }

  __atomic_store_n(&vfs_pc_bench_go, 1, __ATOMIC_RELEASE);

  uint64_t ops = 0;
  uint64_t t0 = rdtsc_fence();
  for (uint64_t i = 0; i < VFS_PC_BENCH_ITERS; i++) {
    vfs_page_t *page = vfs_cache_lookup(nodes[0], offsets[0]);
    if (!page)
      break;
    vfs_cache_put(nodes[0], page);
    ops++;
  }

  /* Bounded wait: a worker that never gets scheduled must not wedge boot. */
  uint64_t deadline = tsc_get_freq_khz() * 500;
  while (__atomic_load_n(&vfs_pc_bench_done, __ATOMIC_ACQUIRE) < started) {
    if (deadline && rdtsc_fence() - t0 > deadline)
      break;
    sched_yield();
  }
  uint64_t cycles = rdtsc_fence() - t0;

  ops += (uint64_t)started * VFS_PC_BENCH_ITERS;
  uint64_t per_op = ops ? cycles / ops : 0;
  vfs_cache_lookup_force_locked = false;
  kprintf("%s", ("[VFS-BENCH] "));
  kprintf("%s", (force_locked ? "locked   " : "lockless "));
  kprintf("%s", (name));
  kprintf("%s", (": "));
  kprintf("%llu", (unsigned long long)(ops));
  kprintf("%s", (" ops, "));
  kprintf("%llu", (unsigned long long)(per_op));
  kprintf("%s", (" cycles/op, "));
  if (per_op) {
    vfs_pc_bench_print_x100(single_cycles * 100 / per_op);
    kprintf("%s", ("x 1cpu\n"));
  } else {
    kprintf("%s", ("n/a\n"));
  }
}

static void vfs_pc_bench_scaling(uint64_t single_cycles,
                                 uint64_t single_locked_cycles) {
  if (cpu_get_count() < 2) {
    kprintf("%s", ("[VFS-BENCH] multi-cpu lookup+put skipped: single CPU\n"));
    return;
  }

  vfs_node_t shared;
  vfs_node_t separate[VFS_PC_BENCH_CPUS];
  bool shared_ready = false;
  uint32_t separate_ready = 0;

  vfs_node_init(&shared);
  shared.flags = FS_FILE | FS_PAGE_CACHE;
  shared.length = VFS_PC_BENCH_CPUS * PAGE_SIZE;
  shared_ready = true;
  for (uint32_t i = 0; i < VFS_PC_BENCH_CPUS; i++) {
    void *frame = pmm_alloc_page();
    if (!frame)
      goto cleanup;
    vfs_page_t *page = vfs_cache_insert(&shared, i * PAGE_SIZE, (uint64_t)frame);
    if (!page) {
      pmm_free_page(frame);
      goto cleanup;
    }
    vfs_cache_put(&shared, page);
  }

  for (uint32_t i = 0; i < VFS_PC_BENCH_CPUS; i++) {
    vfs_node_init(&separate[i]);
    separate[i].flags = FS_FILE | FS_PAGE_CACHE;
    separate[i].length = PAGE_SIZE;
    separate_ready++;
    void *frame = pmm_alloc_page();
    if (!frame)
      goto cleanup;
    vfs_page_t *page = vfs_cache_insert(&separate[i], 0, (uint64_t)frame);
    if (!page) {
      pmm_free_page(frame);
      goto cleanup;
    }
    vfs_cache_put(&separate[i], page);
  }

  vfs_node_t *same_page[VFS_PC_BENCH_CPUS] = {&shared, &shared, &shared, &shared};
  uint32_t same_page_off[VFS_PC_BENCH_CPUS] = {0, 0, 0, 0};
  vfs_node_t *spread[VFS_PC_BENCH_CPUS];
  uint32_t spread_off[VFS_PC_BENCH_CPUS];
  vfs_node_t *per_node[VFS_PC_BENCH_CPUS];
  uint32_t per_node_off[VFS_PC_BENCH_CPUS];
  for (uint32_t i = 0; i < VFS_PC_BENCH_CPUS; i++) {
    spread[i] = &shared;
    spread_off[i] = i * PAGE_SIZE;
    per_node[i] = &separate[i];
    per_node_off[i] = 0;
  }

  kprintf("%s", ("[VFS-BENCH] multi-cpu lookup+put (single-cpu "));
  kprintf("%llu", (unsigned long long)(single_cycles));
  kprintf("%s", (" lockless / "));
  kprintf("%llu", (unsigned long long)(single_locked_cycles));
  kprintf("%s", (" locked cycles/op)\n"));
  vfs_pc_bench_run_phase("4cpu same page  ", false, same_page, same_page_off,
                         single_cycles);
  vfs_pc_bench_run_phase("4cpu same page  ", true, same_page, same_page_off,
                         single_locked_cycles);
  vfs_pc_bench_run_phase("4cpu spread page", false, spread, spread_off,
                         single_cycles);
  vfs_pc_bench_run_phase("4cpu spread page", true, spread, spread_off,
                         single_locked_cycles);
  vfs_pc_bench_run_phase("4cpu per node  ", false, per_node, per_node_off,
                         single_cycles);
  vfs_pc_bench_run_phase("4cpu per node  ", true, per_node, per_node_off,
                         single_locked_cycles);

cleanup:
  if (shared_ready)
    vfs_cache_clear(&shared);
  for (uint32_t i = 0; i < separate_ready; i++)
    vfs_cache_clear(&separate[i]);
}

/* ── Boot-time fill-integrity check (runs unconditionally once) ──────────
 *
 * Why this exists and why it runs on every boot: userspace shells die with
 * ld.so reporting an "undefined symbol" inside libc.so.6 while the file on
 * disk verifies byte-identical to a known-good copy. The kernel maps the
 * binary and its interpreter and never resolves versions itself, so the
 * only in-kernel explanation left is the fill path serving different bytes
 * than the disk holds (stale/zero-filled bulk windows, short reads marked
 * uptodate). This test compares, page by page over libc's first 128 KB
 * (ELF headers, .dynsym, version definitions - the exact area the loader
 * chokes on), three reads of the same bytes:
 *
 *   1. direct backend reads (node->read), which never touch the page cache;
 *   2. a bulk vfs_cache_readahead() window snapshotted exactly the way the
 *      demand-fault path snapshots it (lookup + loading/uptodate check,
 *      get_or_create() fallback).
 *
 * A mismatch prints the first differing file offset and both bytes: proof
 * with a location. A pass prints the byte count. Either way it costs one
 * 128 KB pass over one file, once per boot. */
#define VFS_FILLTEST_BYTES (128u * 1024u)

void vfs_cache_fill_selftest(void) {
  static const char *candidates[] = {
      "/usr/lib/libc.so.6",
      "/usr/lib/musl/lib/libc.so",
      NULL,
  };
  vfs_node_t *node = NULL;
  for (int i = 0; candidates[i] && !node; i++)
    node = vfs_resolve_path(candidates[i]);
  if (!node) {
    kprintf("%s", ("[VFS-FILLTEST] skipped: no libc candidate found\n"));
    return;
  }

  bool is_file = (node->flags & FS_TYPE_MASK) == FS_FILE;
  uint32_t want = node->length & ~(uint32_t)(PAGE_SIZE - 1);
  if (want > VFS_FILLTEST_BYTES)
    want = VFS_FILLTEST_BYTES;
  if (!is_file || !node->read || want < 2u * PAGE_SIZE) {
    kprintf("%s", ("[VFS-FILLTEST] skipped: unsuitable target\n"));
    vfs_close(node);
    return;
  }

  uint8_t *direct = kmalloc(PAGE_SIZE);
  uint8_t *cached = kmalloc(PAGE_SIZE);
  if (!direct || !cached) {
    kprintf("%s", ("[VFS-FILLTEST] skipped: out of memory\n"));
    if (direct)
      kfree(direct);
    if (cached)
      kfree(cached);
    vfs_close(node);
    return;
  }

  kprintf("%s", ("[VFS-FILLTEST] checking "));
  kprintf("%llu", (unsigned long long)(want));
  kprintf("%s", (" bytes of "));
  kprintf("%s", (node->name[0] ? node->name : "?"));
  kprintf("%s", (" (direct backend reads vs readahead window)\n"));

  /* Publish the whole window through the bulk path first, mirroring what
   * demand faults observe for a freshly exec'd library. */
  vfs_cache_invalidate_range(node, 0, want);
  vfs_cache_readahead(node, 0, want);

  uint32_t checked = 0;
  bool fail = false;
  for (uint32_t off = 0; off < want && !fail; off += PAGE_SIZE) {
    /* Backend truth for this page: bypasses the cache entirely. */
    if (vfs_read(node, off, PAGE_SIZE, direct) != PAGE_SIZE) {
      kprintf("%s", ("[VFS-FILLTEST] FAIL: short direct read at file offset "));
      kprintf("%llu", (unsigned long long)(off));
      kprintf("%s", (" (backend or size problem, not the cache)\n"));
      fail = true;
      break;
    }

    /* Bulk-path snapshot, exactly like vmm_fault's shared-mapping fast
     * path: lockless lookup, readiness recheck under the lock, and only
     * then get_or_create() (which waits out a concurrent fill). */
    vfs_page_t *page = vfs_cache_lookup(node, off);
    if (page) {
      bool ready = false;
      spinlock_acquire(&node->pages_lock);
      if (!page->loading && page->uptodate && page->frame_phys)
        ready = true;
      spinlock_release(&node->pages_lock);
      if (!ready) {
        vfs_cache_put(node, page);
        page = NULL;
      }
    }
    if (!page)
      page = vfs_cache_get_or_create(node, off);
    if (!page) {
      kprintf("%s", ("[VFS-FILLTEST] FAIL: no page for file offset "));
      kprintf("%llu", (unsigned long long)(off));
      kprintf("%s", (" (fill never completed)\n"));
      fail = true;
      break;
    }
    memcpy(cached, PHYS_TO_VIRT(page->frame_phys), PAGE_SIZE);
    vfs_cache_put(node, page);

    for (uint32_t i = 0; i < PAGE_SIZE; i++) {
      if (cached[i] != direct[i]) {
        kprintf("%s", ("[VFS-FILLTEST] FAIL: first diff at file offset "));
        kprintf("%llu", (unsigned long long)(off + i));
        kprintf("%s", (" (page "));
        kprintf("%llu", (unsigned long long)(off / PAGE_SIZE));
        kprintf("%s", ("): direct="));
        kprintf("0x%016llX", (unsigned long long)(direct[i]));
        kprintf("%s", (" cached="));
        kprintf("0x%016llX", (unsigned long long)(cached[i]));
        kprintf("%s", ("\n"));
        fail = true;
        break;
      }
    }
    if (!fail)
      checked += PAGE_SIZE;
  }

  if (!fail) {
    kprintf("%s", ("[VFS-FILLTEST] PASS "));
    kprintf("%llu", (unsigned long long)(checked));
    kprintf("%s", (" bytes identical\n"));
  }

  kfree(direct);
  kfree(cached);
  vfs_close(node);
}

void vfs_cache_bench(void) {
  const uint64_t iters = 200000;
  vfs_node_t node;
  vfs_node_init(&node);
  node.flags = FS_FILE | FS_PAGE_CACHE;
  node.length = PAGE_SIZE;

  void *frame = pmm_alloc_page();
  if (!frame) {
    vfs_cache_clear(&node);
    return;
  }
  vfs_page_t *page = vfs_cache_insert(&node, 0, (uint64_t)frame);
  if (!page) {
    pmm_free_page(frame);
    vfs_cache_clear(&node);
    return;
  }
  vfs_cache_put(&node, page);

  /* New form: the lookup validates a seqlock and tryrefs without touching
   * pages_lock; the put stays the lock-free packed drop. */
  uint64_t ops = 0;
  uint64_t t0 = rdtsc_fence();
  for (uint64_t i = 0; i < iters; i++) {
    vfs_page_t *p = vfs_cache_lookup(&node, 0);
    if (!p)
      break;
    vfs_cache_put(&node, p);
    ops++;
  }
  uint64_t lockless_cycles = rdtsc_fence() - t0;
  vfs_cache_bench_report("lookup+put lockless", ops, lockless_cycles);
  uint64_t single_cycles = ops ? lockless_cycles / ops : 0;

  /* Old form: every lookup took the node's page lock with interrupts
   * masked, for the same working set. */
  vfs_cache_lookup_force_locked = true;
  ops = 0;
  t0 = rdtsc_fence();
  for (uint64_t i = 0; i < iters; i++) {
    vfs_page_t *p = vfs_cache_lookup(&node, 0);
    if (!p)
      break;
    vfs_cache_put(&node, p);
    ops++;
  }
  uint64_t locked_cycles = rdtsc_fence() - t0;
  vfs_cache_lookup_force_locked = false;
  vfs_cache_bench_report("lookup+put locked  ", ops, locked_cycles);
  uint64_t single_locked_cycles = ops ? locked_cycles / ops : 0;

  vfs_cache_readahead_bench();

  vfs_pc_bench_scaling(single_cycles, single_locked_cycles);

  vfs_cache_clear(&node);
}
