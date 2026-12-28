#include "page_cache_internal.h"
#define CACHE_NODE_LIMIT 256u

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
