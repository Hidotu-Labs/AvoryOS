#include "page_cache_internal.h"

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
      /* This runs only on a miss, so ra_prev_offset is stale once readahead
       * has served a few reads. A cached preceding page also means the reader
       * got here in order; without that check, every window that worked was
       * followed by one read a page at a time. */
      if (offset == node->ra_prev_offset ||
          (offset == 0 && node->length > PAGE_SIZE) ||
          (page_offset && vfs_pc_tree_lookup(&node->pages,
                                             cache_key(page_offset - PAGE_SIZE)))) {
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
    /* A request that is not sequential still needs all of its own pages: read
     * them with one command rather than one each. */
    if (!page && ra_evaluated && (ra_window > 0 || size - done > count)) {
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
void vfs_cache_invalidate_fill(vfs_node_t *node, vfs_page_t *page,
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
  node->pc_write_gen++;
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
  node->pc_write_gen++;
  cache_remove_range(node, first, last, false);
  spinlock_release(&node->pages_lock);
}

/* The file's data in [offset, offset + length) was written on disk through
 * another node of the same file. A page that is mapped or dirty has to stay,
 * or later changes through the mapping would be lost, so it takes the new data
 * in place (@buffer: kernel memory, NULL after a failed write). The rest is
 * dropped, which also stays right when two nodes write the range at once. */
void vfs_cache_peer_write(vfs_node_t *node, uint32_t offset, uint32_t length,
                          const uint8_t *buffer) {
  spinlock_acquire(&node->pages_lock);
  node->pc_write_gen++;
  for (uint32_t done = 0, count; done < length && node->pages.entries;
       done += count) {
    uint32_t current = offset + done;
    uint32_t in_page = current & (PAGE_SIZE - 1);
    count = PAGE_SIZE - in_page;
    if (count > length - done)
      count = length - done;
    vfs_page_t *page = vfs_pc_tree_lookup(&node->pages, cache_key(current));
    if (!page)
      continue;
    if (!page_value_valid(page)) {
      cache_drop_invalid_locked(node, current, page);
      continue;
    }
    if (page->uptodate && !page->loading && page->frame_phys &&
        (page->dirty || page->writeback ||
         pmm_get_ref((void *)page->frame_phys) != 1)) {
      if (buffer)
        memcpy((uint8_t *)PHYS_TO_VIRT(page->frame_phys) + in_page,
               buffer + done, count);
      continue;
    }
    bool releasable = false;
    page = cache_delete_locked(node, cache_key(current), &releasable);
    if (page && releasable)
      cache_page_release(page);
  }
  spinlock_release(&node->pages_lock);
}

/* The file was resized through another node of the same file. */
void vfs_cache_peer_truncate(vfs_node_t *node, uint32_t size) {
  spinlock_acquire(&node->pages_lock);
  node->pc_write_gen++;
  if (node->pages.entries) {
    uint32_t in_page = size & (PAGE_SIZE - 1);
    uint64_t first = cache_key(size);
    vfs_page_t *page = in_page ? vfs_pc_tree_lookup(&node->pages, first) : NULL;
    if (page && page_value_valid(page) && page->uptodate && !page->loading &&
        page->frame_phys &&
        (page->dirty || page->writeback ||
         pmm_get_ref((void *)page->frame_phys) != 1)) {
      /* Has to stay, see vfs_cache_peer_write(). */
      memset((uint8_t *)PHYS_TO_VIRT(page->frame_phys) + in_page, 0,
             PAGE_SIZE - in_page);
      first++;
    }
    cache_remove_range(node, first, UINT32_MAX >> 12, false);
  }
  spinlock_release(&node->pages_lock);
}

void vfs_cache_update_or_invalidate(vfs_node_t *node, uint32_t offset,
                                    uint32_t length, const uint8_t *buffer) {
  if (!node || !length)
    return;

  /* Nothing cached, nothing to update. The lock orders this check after the
   * write: a fill that starts later reads the new data. */
  spinlock_acquire(&node->pages_lock);
  bool empty = node->pages.entries == 0;
  spinlock_release(&node->pages_lock);
  if (empty)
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

uint64_t vfs_cache_write_begin(vfs_node_t *node) {
  spinlock_acquire(&node->pages_lock);
  bool alone = node->pc_writers++ == 0;
  uint32_t gen = ++node->pc_write_gen;
  spinlock_release(&node->pages_lock);
  return ((uint64_t)alone << 32) | gen;
}

void vfs_cache_write_end(vfs_node_t *node, uint64_t token, uint32_t offset,
                         uint32_t length, const uint8_t *buffer) {
  bool insert = node->cache_writes && (token >> 32) && length && buffer &&
                !is_user_ptr((uint64_t)buffer) &&
                pmm_get_free_pages_including_pcp() > kswapd_low_pages;
  uint64_t end = (uint64_t)offset + length;
  uint64_t pos = ((uint64_t)offset + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
  if (insert)
    cache_touch(node);
  for (; insert && pos < end; pos += PAGE_SIZE) {
    /* A page the write covers only in part needs the rest from the disk,
     * unless the rest lies past the end of the file. */
    uint32_t bytes = end - pos < PAGE_SIZE ? (uint32_t)(end - pos) : PAGE_SIZE;
    if (bytes < PAGE_SIZE && end < node->length)
      break;
    vfs_page_t *present = vfs_cache_lookup(node, (uint32_t)pos);
    if (present) {
      vfs_cache_put(node, present); /* already updated in place */
      continue;
    }
    void *frame = pmm_alloc_page();
    vfs_page_t *page = frame ? kmalloc(sizeof(*page)) : NULL;
    if (!page) {
      if (frame)
        pmm_free_page(frame);
      break; /* only an optimization: the data is on the disk */
    }
    uint8_t *data = PHYS_TO_VIRT((uint64_t)frame);
    memcpy(data, buffer + (pos - offset), bytes);
    if (bytes < PAGE_SIZE)
      memset(data + bytes, 0, PAGE_SIZE - bytes);
    memset(page, 0, sizeof(*page));
    page->magic = VFS_PAGE_MAGIC;
    page->offset = (uint32_t)pos;
    page->frame_phys = (uint64_t)frame;
    page->uptodate = true;

    /* Any other writer, truncation or invalidation since the write began may
     * have reached the disk after it, so its data must not be published. The
     * end of the file is checked under the same lock for the zeroed tail. */
    spinlock_acquire(&node->pages_lock);
    insert = node->pc_write_gen == (uint32_t)token &&
             (bytes == PAGE_SIZE || end >= node->length);
    bool added = insert &&
                 !vfs_pc_tree_lookup(&node->pages, cache_key((uint32_t)pos)) &&
                 !vfs_pc_tree_insert(&node->pages, cache_key((uint32_t)pos), page);
    if (added) {
      __atomic_add_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
      cache_register_locked(node);
    }
    spinlock_release(&node->pages_lock);
    if (!added) {
      kfree(page);
      pmm_free_page(frame);
    }
  }
  spinlock_acquire(&node->pages_lock);
  node->pc_writers--;
  spinlock_release(&node->pages_lock);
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
  node->pc_write_gen++;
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
  uint64_t last_key;
  size_t seen;
  bool visited;
};

static bool collect_reclaimable(uint64_t key, void *value, void *opaque) {
  struct reclaim_batch *batch = opaque;
  batch->last_key = key;
  batch->seen++;
  batch->visited = true;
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

/* *seen receives the number of pages looked at. */
static size_t cache_reclaim(vfs_node_t *node, size_t target, size_t *seen) {
  *seen = 0;
  if (!node || !target)
    return 0;
  size_t reclaimed = 0;
  if (!spinlock_try_acquire(&node->pages_lock))
    return 0;
  uint64_t cursor = 0;
  while (reclaimed < target) {
    struct reclaim_batch batch = {0};
    vfs_pc_tree_for_each_range(&node->pages, cursor, UINT64_MAX,
                               collect_reclaimable, &batch);
    *seen += batch.seen;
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
    if (!batch.visited || batch.last_key == UINT64_MAX ||
        (!deleted && !invalid_deleted))
      break;
    cursor = batch.last_key + 1;
  }
  spinlock_release(&node->pages_lock);
  return reclaimed;
}

size_t vfs_cache_reclaim(vfs_node_t *node, size_t target) {
  size_t seen;
  return cache_reclaim(node, target, &seen);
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

/* Visit up to `target` pages' worth of registered files, each node once.
 * Visited nodes rotate to the tail, so repeated calls spread the work.
 * Bounded: the visit count is fixed on entry, and nothing allocates. */
#define VFS_PC_SKIP_MAX 31u /* passes */
#define VFS_PC_POOR_SCAN 64u /* pages looked at per page released */

size_t vfs_pc_walk(size_t target, enum vfs_pc_walk_mode mode) {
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
      else if (mode == VFS_PC_WALK_QUICK && node->pc_skip) {
        node->pc_skip--;
        node = NULL;
      }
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
        size_t seen;
        size_t got = cache_reclaim(node, target - reclaimed, &seen);
        reclaimed += got;
        /* Programs keep the pages of their libraries and data mapped, so
         * looking at those again a few milliseconds later finds nothing. */
        if (seen > got * VFS_PC_POOR_SCAN) {
          uint8_t next = node->pc_skip_next * 2 + 1;
          node->pc_skip_next = next > VFS_PC_SKIP_MAX ? VFS_PC_SKIP_MAX : next;
          node->pc_skip = node->pc_skip_next;
        } else if (got) {
          node->pc_skip = node->pc_skip_next = 0;
        }
        if (mode == VFS_PC_WALK_IDLE)
          vfs_pc_stat_idle_reclaimed += got;
      }
    }
    vfs_pc_prune(node);
    vfs_close(node);
  }
  return reclaimed;
}
