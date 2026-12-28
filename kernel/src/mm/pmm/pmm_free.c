#include "pmm_parts.h"

__attribute__((optimize("O3"))) void pmm_free_pages(void *ptr, size_t count) {
  /* Callers re-releasing a frame report here; kept local so source-slicing
   * test harnesses that extract this function compile standalone. */
  static volatile uint64_t buddy_double_free_skips;

  if (!ptr || count == 0 || (uint64_t)ptr == pmm_zero_page_phys)
    return;

  size_t order = pmm_get_order(count);
  if (order >= MAX_ORDER)
    return;

  uint64_t addr = (uint64_t)ptr;
  uint64_t pfn = addr / PAGE_SIZE;
  size_t num_pages = 1ULL << order;

  if (pfn < pmm_lowest_page || pfn >= pmm_highest_page ||
      num_pages > pmm_highest_page - pfn ||
      (addr & (num_pages * PAGE_SIZE - 1))) {
    return;
  }
  /* Validate the entire rounded allocation before touching any references. */
  for (size_t i = 0; i < num_pages; i++)
    if (!pmm_is_managed(addr + i * PAGE_SIZE))
      return;

  int node = numa_phys_to_node(addr);
  struct numa_node *n = numa_get_node(node);

  for (size_t i = 0; i < num_pages; i++)
    if (numa_phys_to_node(addr + i * PAGE_SIZE) != node)
      return;

  pmm_zone_lock(&n->zone.lock);

  if (order > 0 && num_pages <= 512) {
    uint64_t released_bits[8] = {0};
    size_t released_count = 0;
    for (size_t i = 0; i < num_pages; i++) {
      uint64_t phys = addr + i * PAGE_SIZE;
      if (!pmm_put_ref(phys, __builtin_return_address(0)))
        continue;
      pmm_anon_clear(phys, 1);
      if (!pmm_bitmap_test(pmm_bitmap, pfn + i - pmm_lowest_page)) {
        uint64_t skips =
            __atomic_add_fetch(&buddy_double_free_skips, 1, __ATOMIC_RELAXED);
        if (skips <= 8) {
          kprintf("%s", (KLOG_CLR_RED
                    "[PMM] WARN: free of already-free page " KLOG_CLR_RESET));
          kprintf("0x%016llX", (unsigned long long)(phys));
          kprintf("%s", (" caller="));
          kprintf("0x%016llX", (unsigned long long)((uint64_t)__builtin_return_address(0)));
          kprintf("%s", (" - ignored\n"));
        }
        continue;
      }
      released_bits[i >> 6] |= 1ULL << (i & 63);
      released_count++;
    }

    if (released_count == num_pages) {
      buddy_free_internal(&n->zone, addr, order);
    } else if (released_count > 0) {
      size_t freed_so_far = 0;
      for (size_t i = 0; i < num_pages; i++) {
        if (!(released_bits[i >> 6] & (1ULL << (i & 63))))
          continue;
        if (freed_so_far && (freed_so_far & 63) == 0) {
          buddy_zone_publish_free_pages(&n->zone);
          pmm_zone_unlock(&n->zone.lock);
          tlb_shootdown_poll();
          pmm_zone_lock(&n->zone.lock);
        }
        buddy_free_internal_nopublish(&n->zone, addr + i * PAGE_SIZE, 0);
        freed_so_far++;
      }
      buddy_zone_publish_free_pages(&n->zone);
    }
  } else {
    for (size_t i = 0; i < num_pages; i++) {
      /* A big block is released page by page, each with its own coalescing
       * pass. Holding the zone lock (interrupts masked) across all of it keeps
       * this CPU from answering TLB shootdown IPIs for tens of milliseconds and
       * stalls every other CPU queued on the lock. Pages already freed stay
       * freed and the rest are still ours, so letting go between batches is
       * safe. */
      if (i && (i & 63) == 0) {
        buddy_zone_publish_free_pages(&n->zone);
        pmm_zone_unlock(&n->zone.lock);
        tlb_shootdown_poll();
        pmm_zone_lock(&n->zone.lock);
      }
      uint64_t phys = addr + i * PAGE_SIZE;
      /* Mixed/shared blocks must release every last-reference page, even if
       * another page remains shared or was already released. Buddy coalescing
       * rebuilds the larger block when its final constituent becomes free. */
      if (!pmm_put_ref(phys, __builtin_return_address(0)))
        continue;
      pmm_anon_clear(phys, 1);
      /* Mirror pmm_decref(): never link a page that is already on the buddy
       * free list.  put_ref can only reach zero for such a page if the
       * reference count and the allocation bitmap disagree - the frame was
       * released through another path - and linking it again would hand it
       * to a second owner. */
      if (!pmm_bitmap_test(pmm_bitmap, pfn + i - pmm_lowest_page)) {
        uint64_t skips =
            __atomic_add_fetch(&buddy_double_free_skips, 1, __ATOMIC_RELAXED);
        if (skips <= 8) {
          kprintf("%s", (KLOG_CLR_RED
                    "[PMM] WARN: free of already-free page " KLOG_CLR_RESET));
          kprintf("0x%016llX", (unsigned long long)(phys));
          kprintf("%s", (" caller="));
          kprintf("0x%016llX", (unsigned long long)((uint64_t)__builtin_return_address(0)));
          kprintf("%s", (" - ignored\n"));
        }
        continue;
      }
      buddy_free_internal_nopublish(&n->zone, phys, 0);
    }
    buddy_zone_publish_free_pages(&n->zone);
  }

  pmm_zone_unlock(&n->zone.lock);
  if (pmm_sites_enabled)
    pmm_site_record_free(num_pages, __builtin_return_address(0));
}

void pmm_free_page(void *ptr) { pmm_decref(ptr); }

/* ---- Contiguous runs of referenced frames --------------------------------
 *
 * fork, munmap and exit take or drop one reference on each of thousands of
 * frames, and faults hand those frames out in contiguous runs. Working on a
 * run costs one locked operation per four frames instead of one or more per
 * frame, and returns whole blocks to the buddy instead of single pages whose
 * cold headers each have to be written and merged. */
typedef uint64_t __attribute__((may_alias)) pmm_ref_word;
#define PMM_REF_ONES 0x0001000100010001ULL
#define PMM_REF_TOPS 0x8000800080008000ULL
/* Runs shorter than this go through the per-CPU cache, where they stay warm. */
#define PMM_FREE_RANGE_MIN 16

/* Four counters can move together when each is in 1..0x7fff. Zero, pinned and
 * nearly saturated counters keep the checks of the per-frame functions. */
static inline bool pmm_ref_word_plain(uint64_t word) {
  return !(word & PMM_REF_TOPS) && !((word - PMM_REF_ONES) & PMM_REF_TOPS);
}

static bool pmm_range_is_managed(uint64_t phys, size_t count) {
  uint64_t pfn = phys / PAGE_SIZE;
  if (!count || (phys & (PAGE_SIZE - 1)) || !pmm_managed_bitmap ||
      pfn < pmm_lowest_page || pfn >= pmm_highest_page ||
      count > pmm_highest_page - pfn)
    return false;
  size_t bit = pfn - pmm_lowest_page, end = bit + count;
  while (bit < end) {
    if (!(bit & 7) && end - bit >= 8) {
      if (pmm_managed_bitmap[bit >> 3] != 0xFF)
        return false;
      bit += 8;
    } else if (!pmm_bitmap_test(pmm_managed_bitmap, bit++)) {
      return false;
    }
  }
  return true;
}

static inline bool pmm_range_has_zero_page(uint64_t phys, size_t count) {
  return pmm_zero_page_phys >= phys &&
         pmm_zero_page_phys - phys < count * PAGE_SIZE;
}

__attribute__((optimize("O3"))) bool pmm_incref_range(uint64_t phys,
                                                      size_t count) {
  if (!pmm_range_is_managed(phys, count))
    return false;
  bool plain = !pmm_range_has_zero_page(phys, count);
  uint16_t *ref = &pmm_refcounts[phys / PAGE_SIZE - pmm_lowest_page];
  for (size_t i = 0; i < count;) {
    if (plain && count - i >= 4 && !((uintptr_t)&ref[i] & 7)) {
      pmm_ref_word *word = (pmm_ref_word *)&ref[i];
      uint64_t old = __atomic_load_n(word, __ATOMIC_ACQUIRE);
      bool done = false;
      while (!done && pmm_ref_word_plain(old))
        done = __atomic_compare_exchange_n(word, &old, old + PMM_REF_ONES,
                                           false, __ATOMIC_ACQ_REL,
                                           __ATOMIC_ACQUIRE);
      if (done) {
        i += 4;
        continue;
      }
    }
    pmm_incref((void *)(phys + i * PAGE_SIZE));
    i++;
  }
  return true;
}

/* Clear the anon tag of @count frames starting at bitmap index @idx. */
static void pmm_anon_clear_bits(uint64_t idx, size_t count) {
  if (!pmm_anon_bitmap)
    return;
  uint64_t cleared = 0;
  while (count) {
    unsigned shift = idx & 7;
    size_t n = 8 - shift < count ? 8 - shift : count;
    uint8_t mask = (uint8_t)(((1u << n) - 1) << shift);
    uint8_t old = __atomic_fetch_and(&pmm_anon_bitmap[idx >> 3], (uint8_t)~mask,
                                     __ATOMIC_ACQ_REL);
    for (unsigned hit = old & mask; hit; hit &= hit - 1)
      cleared++;
    idx += n;
    count -= n;
  }
  if (cleared)
    __atomic_sub_fetch(&pmm_anon_frames, cleared, __ATOMIC_RELAXED);
}

/* Drop one reference on each frame of [phys, phys + count pages). Returns
 * false, having changed nothing, when any frame is not managed RAM. */
__attribute__((optimize("O3"))) bool pmm_free_range(uint64_t phys,
                                                    size_t count) {
  if (!pmm_range_is_managed(phys, count))
    return false;
  if (count < PMM_FREE_RANGE_MIN || numa_node_count() > 1 ||
      pmm_range_has_zero_page(phys, count)) {
    for (size_t i = 0; i < count; i++)
      pmm_free_page((void *)(phys + i * PAGE_SIZE));
    return true;
  }

  struct numa_node *n = numa_get_node(numa_phys_to_node(phys));
  uint64_t pfn = phys / PAGE_SIZE, end = pfn + count;
  while (pfn < end) {
    /* One 64-frame aligned window at a time bounds the zone lock hold. */
    uint64_t base = pfn & ~63ULL;
    uint64_t stop = base + 64 < end ? base + 64 : end;
    uint64_t released = 0;
    for (uint64_t p = pfn; p < stop;) {
      uint16_t *ref = &pmm_refcounts[p - pmm_lowest_page];
      if (stop - p >= 4 && !((uintptr_t)ref & 7)) {
        pmm_ref_word *word = (pmm_ref_word *)ref;
        uint64_t old = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        bool done = false;
        while (!done && pmm_ref_word_plain(old))
          done = __atomic_compare_exchange_n(word, &old, old - PMM_REF_ONES,
                                             false, __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE);
        if (done) {
          for (unsigned lane = 0; lane < 4; lane++)
            if (((old >> (lane * 16)) & 0xFFFF) == 1)
              released |= 1ULL << (p + lane - base);
          p += 4;
          continue;
        }
      }
      if (pmm_put_ref(p * PAGE_SIZE, __builtin_return_address(0)))
        released |= 1ULL << (p - base);
      p++;
    }
    pfn = stop;
    if (!released)
      continue;

    size_t freed = 0;
    pmm_zone_lock(&n->zone.lock);
    for (unsigned bit = 0; bit < 64;) {
      /* A frame already on the buddy list must not be linked again. */
      if (!((released >> bit) & 1) ||
          !pmm_bitmap_test(pmm_bitmap, base + bit - pmm_lowest_page)) {
        bit++;
        continue;
      }
      unsigned run = 1;
      while (bit + run < 64 && ((released >> (bit + run)) & 1) &&
             pmm_bitmap_test(pmm_bitmap, base + bit + run - pmm_lowest_page))
        run++;
      pmm_anon_clear_bits(base + bit - pmm_lowest_page, run);
      freed += run;
      while (run) {
        unsigned order = 0;
        while (order < 6 && !(bit & (1u << order)) && (2u << order) <= run)
          order++;
        buddy_free_internal_nopublish(&n->zone, (base + bit) * PAGE_SIZE,
                                      order);
        bit += 1u << order;
        run -= 1u << order;
      }
    }
    buddy_zone_publish_free_pages(&n->zone);
    pmm_zone_unlock(&n->zone.lock);
    if (pmm_sites_enabled)
      pmm_site_record_free(freed, __builtin_return_address(0));
  }
  return true;
}
