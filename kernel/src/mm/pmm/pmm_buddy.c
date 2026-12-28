#include "mm/pmm/pmm_internal.h"
#include "console/klog.h"
#include "lib/string.h"
#include "hal/hal.h"

struct buddy_zone b_zone;

static volatile uint64_t buddy_corruption_reports;

static void buddy_trace(struct buddy_zone *zone, uint64_t phys, size_t order,
                         const char *operation, void *caller) {
  struct buddy_trace_event *event =
      &zone->trace[zone->trace_seq++ % BUDDY_TRACE_SLOTS];
  *event = (struct buddy_trace_event){phys, (uint64_t)caller, order, operation};
}

static bool buddy_link_readable(const struct list_head *node,
                                const struct list_head *head) {
  return node == head ||
         (((uint64_t)node & (PAGE_SIZE - 1)) == 0 &&
          pmm_kernel_ptr_is_managed(node));
}

/* All writers hold zone->lock. Keep intermediate split/merge accounting
 * private: unlinking a large block before relinking its pieces must not
 * look like memory pressure to a concurrent fault handler. */
static void buddy_list_account(struct buddy_zone *zone, size_t order,
                               size_t blocks) {
  if (zone->free_blocks[order] == blocks)
    return;
  size_t pages = zone->free_pages_in_lists;
  pages -= zone->free_blocks[order] << order;
  pages += blocks << order;
  zone->free_blocks[order] = blocks;
  zone->free_pages_in_lists = pages;
}

static void buddy_publish_free_pages(struct buddy_zone *zone) {
  __atomic_store_n(&zone->free_pages, zone->free_pages_in_lists, __ATOMIC_RELAXED);
}

#define BUDDY_4G 0x100000000ULL

/* Link a block header into a free list.  magic marks the header as "linked
 * in this boot"; see struct buddy_block in pmm_internal.h. */
static void buddy_list_link(struct buddy_zone *zone, struct buddy_block *block,
                            size_t order) {
  block->order = order;
  block->magic = zone->magic;
  /* In every list, blocks above 4 GB come before those below. Ordinary
   * allocations take the first and so leave memory below 4 GB to devices that
   * can reach no other, and those find it at the end. */
  if (buddy_to_phys(block) >= BUDDY_4G)
    list_add(&block->node, &zone->free_list[order]);
  else
    list_add_tail(&block->node, &zone->free_list[order]);
  buddy_list_account(zone, order, zone->free_blocks[order] + 1);
}

/* Unlink a block header from its free list.  Clearing magic guarantees a
 * recycled header can never pass buddy_zone_node_valid() again, so a stale
 * header (previous boot, PCP-parked page, or a block recycled through the
 * allocator) cannot be mistaken for a still-linked block.  That check
 * guards the double-free detector and the merge path, where a false
 * positive would list_del() an unlinked node and corrupt the free lists. */
static void buddy_list_unlink(struct buddy_zone *zone,
                               struct buddy_block *block) {
  list_del(&block->node);
  buddy_list_account(zone, block->order, zone->free_blocks[block->order] - 1);
  block->magic = 0;
}

/* A block handed to a caller must not look linked.  In split allocations the
 * retained half's header is not always rewritten (notably the upper half in
 * buddy_alloc_pages_range), so a stale "linked" header could otherwise make
 * the next free of that block look like a double free and drop the page. */
static void buddy_unmark_returned(uint64_t pfn) {
  virt_to_buddy(pfn * PAGE_SIZE)->magic = 0;
}

void buddy_report_corruption(const char *what, size_t order,
                            const struct list_head *node) {
  uint64_t n =
      __atomic_add_fetch(&buddy_corruption_reports, 1, __ATOMIC_RELAXED);
  if (n <= 8) {
    kprintf("%s", (KLOG_CLR_RED "[PMM] CORRUPTION: " KLOG_CLR_RESET));
    kprintf("%s", (what));
    kprintf("%s", (" in free_list["));
    kprintf("%llu", (unsigned long long)(order));
    kprintf("%s", ("] node="));
    kprintf("0x%016llX", (unsigned long long)((uint64_t)node));
    kprintf("%s", (" caller="));
    kprintf("0x%016llX", (unsigned long long)((uint64_t)__builtin_return_address(0)));
    kprintf("%s", (" - cutting the list at the last good link\n"));
  }
}

static const char *buddy_node_bad_reason(const struct buddy_zone *zone,
                                         const struct list_head *node,
                                         size_t order) {
  uint64_t addr = (uint64_t)node;
  const struct list_head *head = &zone->free_list[order];
  uint64_t block_size = (uint64_t)1 << (order + 12);
  const struct buddy_block *block = (const struct buddy_block *)node;

  if (!node)
    return "null node";
  if (!pmm_kernel_ptr_is_managed(node))
    return "node outside managed RAM";
  if (addr & (block_size - 1))
    return "node misaligned for order";
  if (block->order != order)
    return "order field mismatch (header overwritten?)";
  if (block->magic != zone->magic)
    return "stale header (magic mismatch; previous boot or orphaned block?)";

  uint64_t pfn = (addr - pmm_physical_memory_offset) / PAGE_SIZE;
  if (pfn < pmm_lowest_page || pfn >= pmm_highest_page)
    return "pfn outside managed range";
  if (pmm_bitmap_test(pmm_bitmap, pfn - pmm_lowest_page))
    return "bitmap says allocated (double-owned or PCP-parked?)";

  uint64_t next = (uint64_t)block->node.next;
  uint64_t prev = (uint64_t)block->node.prev;
  if (next != (uint64_t)head && !pmm_kernel_ptr_is_managed((void *)next))
    return "next outside managed RAM";
  if (prev != (uint64_t)head && !pmm_kernel_ptr_is_managed((void *)prev))
    return "prev outside managed RAM";

  return "links not reciprocal";
}

static void buddy_report_node_detail(const struct buddy_zone *zone,
                                     const struct list_head *node,
                                     size_t order) {
  const struct buddy_block *block = (const struct buddy_block *)node;
  if (__atomic_load_n(&buddy_corruption_reports, __ATOMIC_RELAXED) > 8)
    return;
  kprintf("%s", (" reason="));
  kprintf("%s", (buddy_node_bad_reason(zone, node, order)));
  if (pmm_kernel_ptr_is_managed(node)) {
    kprintf("%s", (" stored_order="));
    kprintf("%llu", (unsigned long long)(block->order));
    kprintf("%s", (" next="));
    kprintf("0x%016llX", (unsigned long long)((uint64_t)block->node.next));
    kprintf("%s", (" prev="));
    kprintf("0x%016llX", (unsigned long long)((uint64_t)block->node.prev));
    uint64_t addr = (uint64_t)node;
    uint64_t pfn = (addr - pmm_physical_memory_offset) / PAGE_SIZE;
    if (pfn >= pmm_lowest_page && pfn < pmm_highest_page) {
      kprintf("%s", (" bitmap_alloc_bit="));
      kprintf("%llu", (unsigned long long)(pmm_bitmap_test(pmm_bitmap, pfn - pmm_lowest_page) ? 1 : 0));
      kprintf("%s", (" refcount="));
      kprintf("%llu", (unsigned long long)(__atomic_load_n(&pmm_refcounts[pfn - pmm_lowest_page],
                                  __ATOMIC_RELAXED)));
    }
    const struct list_head *head = &zone->free_list[order];
    kprintf("%s", (" zone=")); kprintf("0x%016llX", (unsigned long long)((uint64_t)zone));
    kprintf("%s", (" head.next=")); kprintf("0x%016llX", (unsigned long long)((uint64_t)head->next));
    kprintf("%s", (" head.prev=")); kprintf("0x%016llX", (unsigned long long)((uint64_t)head->prev));
    if (buddy_link_readable(block->node.next, head)) {
      kprintf("%s", (" next.prev="));
      kprintf("0x%016llX", (unsigned long long)((uint64_t)block->node.next->prev));
    }
    if (buddy_link_readable(block->node.prev, head)) {
      kprintf("%s", (" prev.next="));
      kprintf("0x%016llX", (unsigned long long)((uint64_t)block->node.prev->next));
    }
    uint64_t phys = (uint64_t)node - pmm_physical_memory_offset;
    uint64_t first = zone->trace_seq > BUDDY_TRACE_SLOTS
                         ? zone->trace_seq - BUDDY_TRACE_SLOTS : 0;
    for (uint64_t seq = first; seq < zone->trace_seq; seq++) {
      const struct buddy_trace_event *event =
          &zone->trace[seq % BUDDY_TRACE_SLOTS];
      uint64_t size = PAGE_SIZE << event->order;
      if (phys < event->phys || phys - event->phys >= size)
        continue;
      kprintf("%s", ("\n [PMM-HISTORY] seq=")); kprintf("%llu", (unsigned long long)(seq));
      kprintf("%s", (" op=")); kprintf("%s", (event->operation));
      kprintf("%s", (" phys=")); kprintf("0x%016llX", (unsigned long long)(event->phys));
      kprintf("%s", (" order=")); kprintf("%llu", (unsigned long long)(event->order));
      kprintf("%s", (" caller=")); kprintf("0x%016llX", (unsigned long long)(event->caller));
    }
  }
}

static bool buddy_zone_node_valid(const struct buddy_zone *zone,
                                  const struct list_head *node, size_t order) {
  uint64_t addr = (uint64_t)node;
  const struct list_head *head = &zone->free_list[order];
  uint64_t block_size = (uint64_t)1 << (order + 12);
  struct buddy_block *block = (struct buddy_block *)node;

  if (!node || !pmm_kernel_ptr_is_managed(node))
    return false;
  if (addr & (block_size - 1))
    return false;
  if (block->order != order)
    return false;
  if (block->magic != zone->magic)
    return false;

  uint64_t pfn = (addr - pmm_physical_memory_offset) / PAGE_SIZE;
  if (pfn < pmm_lowest_page || pfn >= pmm_highest_page ||
      pmm_bitmap_test(pmm_bitmap, pfn - pmm_lowest_page))
    return false;

  uint64_t next = (uint64_t)block->node.next;
  uint64_t prev = (uint64_t)block->node.prev;
  if (!buddy_link_readable((void *)next, head))
    return false;
  if (!buddy_link_readable((void *)prev, head))
    return false;

  return block->node.next->prev == node && block->node.prev->next == node;
}

bool buddy_node_valid(const struct list_head *node, size_t order) {
  return buddy_zone_node_valid(&b_zone, node, order);
}

static bool buddy_list_nonempty(struct buddy_zone *zone, size_t order) {
  struct list_head *head = &zone->free_list[order];
  uint64_t steps = 0;

  for (;;) {
    struct list_head *first = head->next;
    if (first == head) {
      buddy_list_account(zone, order, 0);
      return false;
    }
    if (++steps <= pmm_page_count && buddy_zone_node_valid(zone, first, order))
      return true;

    buddy_report_corruption("first link", order, first);
    buddy_report_node_detail(zone, first, order);
    kprintf("%s", ("\n"));
    if (pmm_kernel_ptr_is_managed(first)) {
      struct list_head *next = first->next;
      if (steps < pmm_page_count && next != first && next != head &&
          buddy_link_readable(next, head)) {
        head->next = next;
        next->prev = head;
        if (zone->free_blocks[order])
          buddy_list_account(zone, order, zone->free_blocks[order] - 1);
        continue;
      }
    }
    INIT_LIST_HEAD(head);
    buddy_list_account(zone, order, 0);
    return false;
  }
}

static struct buddy_block *buddy_list_pop(struct buddy_zone *zone, size_t order) {
  if (!buddy_list_nonempty(zone, order))
    return NULL;
  struct buddy_block *block =
      list_first_entry(&zone->free_list[order], struct buddy_block, node);
  buddy_list_unlink(zone, block);
  return block;
}

void buddy_zone_init(struct buddy_zone *zone) {
  for (int i = 0; i < MAX_ORDER; i++) {
    INIT_LIST_HEAD(&zone->free_list[i]);
    zone->free_blocks[i] = 0;
  }
  zone->free_pages_in_lists = 0;
  buddy_publish_free_pages(zone);
  spinlock_init(&zone->lock);
  zone->trace_seq = 0;
  /* The TSC keeps counting across a guest reboot, so boot N+1 gets a tag
   * that differs from any header the previous boot left in DRAM. */
  zone->magic = (uint32_t)hal_cpu_cycle_count() | 1u;
}

/* Early boot already chooses aligned, disjoint free blocks and initializes
 * their bitmap/refcounts. Preserve that layout while publishing the same
 * list accounting used by runtime splits and merges. CPUs are not online yet. */
void buddy_zone_seed_block(struct buddy_zone *zone, uint64_t phys, size_t order) {
  buddy_list_link(zone, virt_to_buddy(phys), order);
  buddy_publish_free_pages(zone);
}

void buddy_zone_publish_free_pages(struct buddy_zone *zone) {
  buddy_publish_free_pages(zone);
}

__attribute__((optimize("O3"))) void
buddy_free_internal_nopublish(struct buddy_zone *zone, uint64_t phys,
                              size_t order) {
  uint64_t pfn = phys / PAGE_SIZE;

  if (phys & (((uint64_t)1 << (order + 12)) - 1)) {
    buddy_report_corruption("misaligned free", order, (void *)phys);
    return;
  }

  pmm_bitmap_clear_range(pmm_bitmap, pfn, (1ULL << order));
  buddy_trace(zone, phys, order, "free", __builtin_return_address(0));

  while (order < MAX_ORDER - 1) {
    if (zone->free_blocks[order] == 0)
      break;
    uint64_t buddy_pfn = pfn ^ (1ULL << order);

    bool buddy_free = true;
    if (buddy_pfn < pmm_lowest_page || buddy_pfn >= pmm_highest_page ||
        !pmm_is_managed(buddy_pfn * PAGE_SIZE) ||
        pmm_bitmap_test(pmm_bitmap, buddy_pfn - pmm_lowest_page)) {
      buddy_free = false;
    }
    if (!buddy_free)
      break;

    struct buddy_block *buddy = virt_to_buddy(buddy_pfn * PAGE_SIZE);
    if (buddy_zone_node_valid(zone, &buddy->node, order)) {
      buddy_list_unlink(zone, buddy);
      pfn = (pfn < buddy_pfn) ? pfn : buddy_pfn;
      order++;
      buddy_trace(zone, pfn * PAGE_SIZE, order, "merge",
                   __builtin_return_address(0));
    } else {
      break;
    }
  }

  struct buddy_block *block = virt_to_buddy(pfn * PAGE_SIZE);
  if (buddy_zone_node_valid(zone, &block->node, order)) {
    buddy_report_corruption("double free of linked block", order,
                            &block->node);
    return;
  }
  buddy_list_link(zone, block, order);
}

__attribute__((optimize("O3"))) void buddy_free_internal(struct buddy_zone *zone,
                                                         uint64_t phys,
                                                         size_t order) {
  buddy_free_internal_nopublish(zone, phys, order);
  buddy_publish_free_pages(zone);
}

__attribute__((optimize("O3"))) void *buddy_alloc_internal(struct buddy_zone *zone,
                                                          size_t order) {
  if (order >= MAX_ORDER)
    return NULL;

  pmm_zone_lock(&zone->lock);

  size_t cur_order = order;
  while (cur_order < MAX_ORDER && !buddy_list_nonempty(zone, cur_order)) {
    cur_order++;
  }

  if (cur_order == MAX_ORDER) {
    buddy_publish_free_pages(zone);
    pmm_zone_unlock(&zone->lock);
    return NULL; // OOM
  }

  struct buddy_block *block =
      list_first_entry(&zone->free_list[cur_order], struct buddy_block, node);
  buddy_list_unlink(zone, block);

  uint64_t pfn = buddy_to_phys(block) / PAGE_SIZE;
  buddy_trace(zone, pfn * PAGE_SIZE, cur_order, "allocate",
               __builtin_return_address(0));

  while (cur_order > order) {
    cur_order--;
    uint64_t buddy_pfn = pfn + (1ULL << cur_order);
    struct buddy_block *buddy = virt_to_buddy(buddy_pfn * PAGE_SIZE);
    buddy_list_link(zone, buddy, cur_order);
  }

  pmm_bitmap_set_range(pmm_bitmap, pfn, 1ULL << order);

  for (size_t i = 0; i < (1ULL << order); i++) {
    pmm_refcounts[pfn + i - pmm_lowest_page] = 1;
  }

  buddy_unmark_returned(pfn);
  buddy_publish_free_pages(zone);
  pmm_zone_unlock(&zone->lock);
  return (void *)(pfn * PAGE_SIZE);
}

void *buddy_alloc_page_locked(struct buddy_zone *zone) {
  size_t cur_order = 0;
  struct buddy_block *block = NULL;

  while (cur_order < MAX_ORDER) {
    block = buddy_list_pop(zone, cur_order);
    if (block)
      break;
    cur_order++;
  }

  if (!block) {
    buddy_publish_free_pages(zone);
    return NULL;
  }

  uint64_t pfn = buddy_to_phys(block) / PAGE_SIZE;
  buddy_trace(zone, pfn * PAGE_SIZE, cur_order, "pcp-refill",
               __builtin_return_address(0));

  while (cur_order > 0) {
    cur_order--;
    uint64_t buddy_pfn = pfn + (1ULL << cur_order);
    struct buddy_block *buddy = virt_to_buddy(buddy_pfn * PAGE_SIZE);
    buddy_list_link(zone, buddy, cur_order);
  }

  pmm_bitmap_set_range(pmm_bitmap, pfn, 1);
  pmm_refcounts[pfn - pmm_lowest_page] = 1;
  buddy_unmark_returned(pfn);
  buddy_publish_free_pages(zone);
  return (void *)(pfn * PAGE_SIZE);
}

/* Allocate up to max_count order-0 frames under zone->lock using higher-order
 * blocks when available so a PCP refill pays one split + one bitmap/refcount
 * pass instead of 32 order-0 allocations and 32 EPT header touches.
 * Returned frames have refcount 0 (PCP-owned). */
__attribute__((optimize("O3"))) uint32_t
buddy_alloc_batch_locked(struct buddy_zone *zone, void **out,
                         uint32_t max_count) {
  uint32_t got = 0;

  while (got < max_count) {
    uint32_t rem = max_count - got;
    size_t want_order = 0;
    while (want_order + 1 < MAX_ORDER && (1u << (want_order + 1)) <= rem) {
      want_order++;
    }

    struct buddy_block *block = NULL;
    size_t cur_order = want_order;
    while (cur_order < MAX_ORDER) {
      block = buddy_list_pop(zone, cur_order);
      if (block)
        break;
      cur_order++;
    }

    if (!block) {
      /* Fragmented: try smaller orders down to 0 */
      while (want_order > 0) {
        want_order--;
        block = buddy_list_pop(zone, want_order);
        if (block) {
          cur_order = want_order;
          break;
        }
      }
      if (!block)
        break;
    }

    uint64_t pfn = buddy_to_phys(block) / PAGE_SIZE;
    buddy_trace(zone, pfn * PAGE_SIZE, cur_order, "pcp-batch",
                __builtin_return_address(0));

    while (cur_order > want_order) {
      cur_order--;
      uint64_t buddy_pfn = pfn + (1ULL << cur_order);
      struct buddy_block *buddy = virt_to_buddy(buddy_pfn * PAGE_SIZE);
      buddy_list_link(zone, buddy, cur_order);
    }

    uint32_t n_pages = 1u << want_order;
    pmm_bitmap_set_range(pmm_bitmap, pfn, n_pages);
    for (uint32_t i = 0; i < n_pages; i++) {
      __atomic_store_n(&pmm_refcounts[pfn + i - pmm_lowest_page], 0,
                       __ATOMIC_RELAXED);
      out[got++] = (void *)((pfn + i) * PAGE_SIZE);
    }
  }

  buddy_publish_free_pages(zone);
  return got;
}

void *buddy_alloc_pages_range(struct buddy_zone *zone, size_t count,
                             uint64_t min_phys_addr, uint64_t max_phys_addr) {
  if (count == 0)
    return NULL;

  size_t order = pmm_get_order(count);
  if (order >= MAX_ORDER)
    return NULL;

  pmm_zone_lock(&zone->lock);

  for (size_t cur_order = order; cur_order < MAX_ORDER; cur_order++) {
    struct buddy_block *found_block = NULL;
    uint64_t target_phys = 0;
    struct list_head *pos;

    if (!buddy_list_nonempty(zone, cur_order))
      continue;

    /* From the end, where the blocks below 4 GB are. The Broadcom wl driver
     * comes here for every packet, with the zone lock held and interrupts
     * masked. Walking past every free block above 4 GB cost it 100 us and more
     * once programs had filled the memory below. */
    for (pos = zone->free_list[cur_order].prev;
         pos != &zone->free_list[cur_order]; pos = pos->prev) {
      /* The check above covers the first entry only. */
      if (!buddy_zone_node_valid(zone, pos, cur_order))
        break;
      struct buddy_block *block = list_entry(pos, struct buddy_block, node);
      uint64_t phys = buddy_to_phys(block);
      if (phys >= BUDDY_4G && max_phys_addr <= BUDDY_4G)
        break; /* only higher ones from here on */
      uint64_t block_end = phys + (1ULL << cur_order) * PAGE_SIZE;
      uint64_t allocation_size = (1ULL << order) * PAGE_SIZE;
      uint64_t candidate = phys > min_phys_addr ? phys : min_phys_addr;
      candidate = (candidate + allocation_size - 1) & ~(allocation_size - 1);
      uint64_t allowed_end = block_end < max_phys_addr ? block_end
                                                       : max_phys_addr;
      if (candidate < allowed_end &&
          allocation_size <= allowed_end - candidate) {
        found_block = block;
        target_phys = candidate;
        break;
      }
    }

    if (found_block) {
      buddy_list_unlink(zone, found_block);
      uint64_t pfn = buddy_to_phys(found_block) / PAGE_SIZE;
      buddy_trace(zone, pfn * PAGE_SIZE, cur_order, "allocate-range",
                   __builtin_return_address(0));
      uint64_t target_pfn = target_phys / PAGE_SIZE;

      while (cur_order > order) {
        cur_order--;
        uint64_t half_pages = 1ULL << cur_order;
        uint64_t buddy_pfn;
        if (target_pfn >= pfn + half_pages) {
          buddy_pfn = pfn;
          pfn += half_pages;
        } else {
          buddy_pfn = pfn + half_pages;
        }
        struct buddy_block *buddy = virt_to_buddy(buddy_pfn * PAGE_SIZE);
        buddy_list_link(zone, buddy, cur_order);
      }

      pmm_bitmap_set_range(pmm_bitmap, pfn, 1ULL << order);
      for (size_t i = 0; i < (1ULL << order); i++)
        pmm_refcounts[pfn + i - pmm_lowest_page] = 1;

      buddy_unmark_returned(pfn);
      buddy_publish_free_pages(zone);
      pmm_zone_unlock(&zone->lock);
      return (void *)(pfn * PAGE_SIZE);
    }
  }

  buddy_publish_free_pages(zone);
  pmm_zone_unlock(&zone->lock);
  return NULL;
}

size_t buddy_zone_free_pages(struct buddy_zone *zone) {
  return __atomic_load_n(&zone->free_pages, __ATOMIC_RELAXED);
}
