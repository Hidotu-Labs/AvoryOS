#include "page_cache_internal.h"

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

/* Bench-only: force the scatter staging path even when the frames are one
 * contiguous run, so vfs_bench=1 can measure the bounce copy this change
 * removed.  Never set outside the benchmark. */
bool vfs_readahead_force_scratch;

uint64_t vfs_cached_pages;

/* Every leaf of a vfs_node page-cache tree must point at a live vfs_page_t.
 * The trees have been observed holding wild values after a kernel-heap
 * use-after-free, and the old test (`value >= 0xFFFF800000000000`) accepted
 * any high address, including unmapped ones.  Check the address really is a
 * managed-RAM page (so dereferencing it cannot page-fault) and carries the
 * live marker before touching any of its fields. */
bool page_value_valid(const void *value) {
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

void cache_report_invalid_value(const void *value) {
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
struct list_head vfs_pc_nodes = {&vfs_pc_nodes, &vfs_pc_nodes};
uint32_t vfs_pc_node_count;
spinlock_t vfs_pc_nodes_lock = SPINLOCK_INIT;

/* Reclaim and writeback counters, shown in /proc/vmstat. Diagnostics only, so
 * they are updated without atomics: a lost increment costs nothing. */
uint64_t vfs_pc_stat_idle_reclaimed;
uint64_t vfs_pc_stat_writeback_nodes;

/* Caller holds node->pages_lock. */
void cache_register_locked(vfs_node_t *node) {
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
void cache_unregister_locked(vfs_node_t *node) {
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

void cache_page_release(vfs_page_t *page) {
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
void cache_drop_invalid_locked(vfs_node_t *node, uint32_t offset,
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
bool vfs_cache_lookup_force_locked;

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

uint32_t vfs_cache_lookup_batch(vfs_node_t *node, uint32_t offset,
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
wait_queue_t vfs_page_load_wq[VFS_PAGE_LOAD_WQ_BUCKETS];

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

vfs_page_t *vfs_cache_get_or_create_err(vfs_node_t *node, uint32_t offset,
                                        int *err) {
  vfs_page_t *page;
  *err = -11; /* the two deadlines below: the page stayed busy too long */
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
    *err = -12;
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
    *err = -12;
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
      *err = -12;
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
    /* The read ABI returns a negative errno in the byte count. */
    int code = (int)read;
    *err = code == -12 ? -12 : code == -11 || code == -4 ? -11 : -5;
    vfs_cache_invalidate_fill(node, page, offset);
    vfs_cache_put(node, page);
    return NULL;
  }
  return page;
}

vfs_page_t *vfs_cache_get_or_create(vfs_node_t *node, uint32_t offset) {
  int err;
  return vfs_cache_get_or_create_err(node, offset, &err);
}
