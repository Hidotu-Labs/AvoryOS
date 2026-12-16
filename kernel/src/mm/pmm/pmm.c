#include <ascension/mm/pmm.h>
#include "mm/pmm/pmm_internal.h"
#include <ascension/mm/numa.h>
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"
#include <ascension/sched/sched.h>
#include "smp/smp.h"

#define PMM_ZONE_LOCK_CPUS 64
static uint32_t pmm_zone_lock_depth[PMM_ZONE_LOCK_CPUS];

static uint32_t pmm_zone_lock_slot(void) {
  struct cpu_info *cpu = cpu_get_current();
  uint32_t id = cpu ? cpu->cpu_id : 0;
  return id < PMM_ZONE_LOCK_CPUS ? id : PMM_ZONE_LOCK_CPUS - 1;
}

/* The depth changes only while IRQs are masked by the held lock, so the CPU
 * cannot migrate between the update and the check. */
void pmm_zone_lock(spinlock_t *lock) {
  spinlock_acquire(lock);
  pmm_zone_lock_depth[pmm_zone_lock_slot()]++;
}

void pmm_zone_unlock(spinlock_t *lock) {
  uint32_t slot = pmm_zone_lock_slot();
  if (pmm_zone_lock_depth[slot])
    pmm_zone_lock_depth[slot]--;
  spinlock_release(lock);
}

bool pmm_zone_lock_held_here(void) {
  hal_irq_state_t flags = hal_irq_save();
  bool held = pmm_zone_lock_depth[pmm_zone_lock_slot()] != 0;
  hal_irq_restore(flags);
  return held;
}

void pmm_bitmap_set_range(uint8_t *bm, size_t start_bit, size_t count) {
  if (start_bit < pmm_lowest_page)
    return;
  if (start_bit >= pmm_highest_page)
    return;
  if (start_bit + count > pmm_highest_page)
    count = pmm_highest_page - start_bit;

  size_t idx = start_bit - pmm_lowest_page;
  size_t end_idx = idx + count;

  while (idx < end_idx && (idx % 8) != 0) {
    pmm_bitmap_set(bm, idx);
    idx++;
  }

  if (end_idx > idx) {
    size_t full_bytes = (end_idx - idx) / 8;
    if (full_bytes > 0) {
      memset(&bm[idx / 8], 0xFF, full_bytes);
      idx += full_bytes * 8;
    }
  }

  while (idx < end_idx) {
    pmm_bitmap_set(bm, idx);
    idx++;
  }
}

void pmm_bitmap_clear_range(uint8_t *bm, size_t start_bit, size_t count) {
  if (start_bit < pmm_lowest_page)
    return;
  if (start_bit >= pmm_highest_page)
    return;
  if (start_bit + count > pmm_highest_page)
    count = pmm_highest_page - start_bit;

  size_t idx = start_bit - pmm_lowest_page;
  size_t end_idx = idx + count;

  while (idx < end_idx && (idx % 8) != 0) {
    pmm_bitmap_clear(bm, idx);
    idx++;
  }

  if (end_idx > idx) {
    size_t full_bytes = (end_idx - idx) / 8;
    if (full_bytes > 0) {
      memset(&bm[idx / 8], 0, full_bytes);
      idx += full_bytes * 8;
    }
  }

  while (idx < end_idx) {
    pmm_bitmap_clear(bm, idx);
    idx++;
  }
}

uint64_t pmm_get_zero_page_phys(void) {
  return pmm_zero_page_phys;
}

uint64_t pmm_get_usable_memory(void) { return pmm_usable_memory; }
uint64_t pmm_get_total_memory(void) { return pmm_total_memory; }
uint64_t pmm_get_managed_memory_end(void) { return pmm_highest_page * PAGE_SIZE; }
uint64_t pmm_get_hhdm_offset(void) { return pmm_physical_memory_offset; }

size_t pmm_get_free_pages(void) {
  size_t total = 0;
  uint32_t count = numa_node_count();
  for (uint32_t i = 0; i < count; i++) {
    struct numa_node *n = numa_get_node(i);
    if (n->online) {
      total += buddy_zone_free_pages(&n->zone);
    }
  }
  /* Pooled frames (PCP + pre-zeroed) are out of the buddy lists but
   * reclaimable via drain, so they count as free — same rationale as PCP. */
  return total + pmm_pcp_total_cached() + pmm_zero_pool_total_cached();
}

size_t pmm_get_free_pages_including_pcp(void) {
  return pmm_get_free_pages();
}

/* Bounded per-caller alloc/free counters.  kernel-side tests that measure a
 * page-level delta over a bounded interval can enable/reset the registry at
 * pass start, dump it on a nonzero delta, and attribute the retained pages to
 * allocation (or free) call sites.  Keyed by exact return addresses; a full
 * registry coalesces into slot 0 so the counter set stays finite. */
#define PMM_SITE_SLOTS 96

struct pmm_site {
  void *caller;
  unsigned long pages;
};

static struct pmm_site pmm_alloc_sites[PMM_SITE_SLOTS];
static struct pmm_site pmm_free_sites[PMM_SITE_SLOTS];
static bool pmm_sites_enabled;
static spinlock_t pmm_sites_lock = SPINLOCK_INIT;

static struct pmm_site *pmm_site_of(struct pmm_site *table, void *caller) {
  uintptr_t start = (uintptr_t)caller;
  struct pmm_site *coalesce = &table[0];

  for (size_t probe = 0; probe < PMM_SITE_SLOTS; probe++) {
    struct pmm_site *site = &table[(start + probe * 7) % PMM_SITE_SLOTS];
    if (site->caller == caller)
      return site;
  }
  for (size_t probe = 0; probe < PMM_SITE_SLOTS; probe++) {
    struct pmm_site *site = &table[(start + probe * 7) % PMM_SITE_SLOTS];
    if (!site->caller && !site->pages) {
      site->caller = caller;
      return site;
    }
  }
  return coalesce;
}

void pmm_site_record_alloc(size_t pages, void *caller) {
  if (!pmm_sites_enabled || !caller)
    return;
  spinlock_acquire(&pmm_sites_lock);
  pmm_site_of(pmm_alloc_sites, caller)->pages += pages;
  spinlock_release(&pmm_sites_lock);
}

void pmm_site_record_free(size_t pages, void *caller) {
  if (!pmm_sites_enabled || !caller)
    return;
  spinlock_acquire(&pmm_sites_lock);
  pmm_site_of(pmm_free_sites, caller)->pages += pages;
  spinlock_release(&pmm_sites_lock);
}

void pmm_sites_reset(void) {
  spinlock_acquire(&pmm_sites_lock);
  for (size_t i = 0; i < PMM_SITE_SLOTS; i++)
    pmm_alloc_sites[i] = (struct pmm_site){0, 0};
  for (size_t i = 0; i < PMM_SITE_SLOTS; i++)
    pmm_free_sites[i] = (struct pmm_site){0, 0};
  pmm_sites_enabled = true;
  spinlock_release(&pmm_sites_lock);
}

void pmm_sites_stop(void) {
  spinlock_acquire(&pmm_sites_lock);
  pmm_sites_enabled = false;
  spinlock_release(&pmm_sites_lock);
}

void pmm_sites_dump(const char *tag) {
  /* Snapshot under the lock and print after releasing it. Printing can block
   * on the serial ring; while this lock was held, every CPU entering
   * heap_big_alloc/free spun on it with interrupts masked and the machine
   * stopped taking timer ticks. Boot diagnostics are single-caller, so the
   * static snapshot needs no further protection. */
  static struct pmm_site alloc_snap[PMM_SITE_SLOTS];
  static struct pmm_site free_snap[PMM_SITE_SLOTS];
  spinlock_acquire(&pmm_sites_lock);
  for (size_t i = 0; i < PMM_SITE_SLOTS; i++) {
    alloc_snap[i] = pmm_alloc_sites[i];
    free_snap[i] = pmm_free_sites[i];
  }
  spinlock_release(&pmm_sites_lock);

  kprintf("[INFO] PMM site dump (%s)\n", tag);
  for (size_t i = 0; i < PMM_SITE_SLOTS; i++) {
    struct pmm_site *site = &alloc_snap[i];
    if (!site->pages)
      continue;
    kprintf("%s", ("  alloc="));
    kprintf("0x%016llX", (unsigned long long)((uint64_t)site->caller));
    kprintf("%s", (" pages="));
    kprintf("%llu", (unsigned long long)(site->pages));
    kprintf("%c", ('\n'));
  }
  for (size_t i = 0; i < PMM_SITE_SLOTS; i++) {
    struct pmm_site *site = &free_snap[i];
    if (!site->pages)
      continue;
    kprintf("%s", ("  free ="));
    kprintf("0x%016llX", (unsigned long long)((uint64_t)site->caller));
    kprintf("%s", (" pages="));
    kprintf("%llu", (unsigned long long)(site->pages));
    kprintf("%c", ('\n'));
  }
}

bool pmm_is_managed(uint64_t phys) {
  uint64_t pfn = phys / PAGE_SIZE;
  if (pfn < pmm_lowest_page || pfn >= pmm_highest_page || pmm_managed_bitmap == NULL)
    return false;
  return pmm_bitmap_test(pmm_managed_bitmap, pfn - pmm_lowest_page);
}

bool pmm_kernel_ptr_is_managed(const void *ptr) {
  uint64_t v = (uint64_t)ptr;
  if (!v || v < pmm_physical_memory_offset)
    return false;
  return pmm_is_managed(v - pmm_physical_memory_offset);
}

static volatile uint64_t pmm_ref_errors;

static void pmm_report_ref_error(const char *operation, uint64_t phys,
                                 uint16_t ref, void *caller) {
  if (__atomic_add_fetch(&pmm_ref_errors, 1, __ATOMIC_RELAXED) > 16)
    return;
  kprintf("%s", ("[PMM] REF ERROR: "));
  kprintf("%s", (operation));
  kprintf("%s", (" phys=")); kprintf("0x%016llX", (unsigned long long)(phys));
  kprintf("%s", (" ref=")); kprintf("%llu", (unsigned long long)(ref));
  kprintf("%s", (" caller=")); kprintf("0x%016llX", (unsigned long long)((uint64_t)caller));
  kprintf("%s", (" allocated="));
  kprintf("%llu", (unsigned long long)(pmm_bitmap_test(pmm_bitmap, phys / PAGE_SIZE - pmm_lowest_page)));
  kprintf("%s", ("\n"));
}

/* Never publish an underflow value: another CPU can allocate a PCP page
 * between a fetch_sub(0) and the attempted store(0) repair. */
static bool pmm_put_ref(uint64_t phys, void *caller) {
  uint16_t *ref = &pmm_refcounts[phys / PAGE_SIZE - pmm_lowest_page];
  uint16_t old = __atomic_load_n(ref, __ATOMIC_ACQUIRE);
  for (;;) {
    if (old == 0) {
      pmm_report_ref_error("release of zero reference", phys, old, caller);
      return false;
    }
    if (old == UINT16_MAX)
      return false; /* permanently pinned */
    if (__atomic_compare_exchange_n(ref, &old, old - 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return old == 1;
  }
}

/* Per-frame "user anonymous" tag.  One bit per managed frame, indexed like
 * pmm_bitmap, plus a count of tagged frames.  A frame is tagged when a fault,
 * copy or swap-in path installs it as private anonymous memory, and untagged
 * when its last reference is dropped or it is returned to the buddy in bulk. */
static uint64_t pmm_anon_frames;

static bool pmm_anon_index(uint64_t phys, uint64_t *idx) {
  if (!pmm_anon_bitmap || (phys & (PAGE_SIZE - 1)) || !pmm_is_managed(phys))
    return false;
  *idx = phys / PAGE_SIZE - pmm_lowest_page;
  return true;
}

void pmm_mark_anon(void *ptr, size_t count) {
  uint64_t base = (uint64_t)ptr;
  for (size_t i = 0; i < count; i++) {
    uint64_t idx;
    if (!pmm_anon_index(base + i * PAGE_SIZE, &idx))
      continue;
    uint8_t mask = (uint8_t)(1u << (idx & 7));
    uint8_t old = __atomic_fetch_or(&pmm_anon_bitmap[idx >> 3], mask, __ATOMIC_ACQ_REL);
    if (!(old & mask))
      __atomic_add_fetch(&pmm_anon_frames, 1, __ATOMIC_RELAXED);
  }
}

static void pmm_anon_clear(uint64_t phys, size_t count) {
  for (size_t i = 0; i < count; i++) {
    uint64_t idx;
    if (!pmm_anon_index(phys + i * PAGE_SIZE, &idx))
      continue;
    uint8_t mask = (uint8_t)(1u << (idx & 7));
    uint8_t old = __atomic_fetch_and(&pmm_anon_bitmap[idx >> 3], (uint8_t)~mask, __ATOMIC_ACQ_REL);
    if (old & mask)
      __atomic_sub_fetch(&pmm_anon_frames, 1, __ATOMIC_RELAXED);
  }
}

bool pmm_is_anon(void *ptr) {
  uint64_t idx;
  if (!pmm_anon_index((uint64_t)ptr, &idx))
    return false;
  return (__atomic_load_n(&pmm_anon_bitmap[idx >> 3], __ATOMIC_ACQUIRE) >> (idx & 7)) & 1;
}

uint64_t pmm_get_anon_pages(void) {
  return __atomic_load_n(&pmm_anon_frames, __ATOMIC_RELAXED);
}

void pmm_incref(void *ptr) {
  if (!ptr || (uint64_t)ptr == pmm_zero_page_phys)
    return;
  if (!pmm_is_managed((uint64_t)ptr))
    return;
  if ((uint64_t)ptr & (PAGE_SIZE - 1))
    return;
  uint64_t pfn = (uint64_t)ptr / PAGE_SIZE;

  uint16_t *ref = &pmm_refcounts[pfn - pmm_lowest_page];
  uint16_t old = __atomic_load_n(ref, __ATOMIC_ACQUIRE);
  for (;;) {
    if (old == UINT16_MAX)
      return;
    if (old == 0 || old == UINT16_MAX - 1) {
      pmm_report_ref_error("invalid retain", (uint64_t)ptr, old,
                           __builtin_return_address(0));
      return;
    }
    if (__atomic_compare_exchange_n(ref, &old, old + 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return;
  }
}

__attribute__((optimize("O3"))) void pmm_decref(void *ptr) {
  if (!ptr || (uint64_t)ptr == pmm_zero_page_phys)
    return;
  if (!pmm_is_managed((uint64_t)ptr))
    return;
  if ((uint64_t)ptr & (PAGE_SIZE - 1))
    return;
  uint64_t pfn = (uint64_t)ptr / PAGE_SIZE;

  if (!pmm_put_ref((uint64_t)ptr, __builtin_return_address(0)))
    return;
  pmm_anon_clear((uint64_t)ptr, 1);

  if (!pmm_bitmap_test(pmm_bitmap, pfn - pmm_lowest_page)) {
    return; // already on the buddy free list
  }

  if (pmm_pcp_free_page(ptr)) {
    if (pmm_sites_enabled)
      pmm_site_record_free(1, __builtin_return_address(0));
    return;
  }

  int node = numa_phys_to_node((uint64_t)ptr);
  struct numa_node *n = numa_get_node(node);

  pmm_zone_lock(&n->zone.lock);
  buddy_free_internal(&n->zone, (uint64_t)ptr, 0);
  pmm_zone_unlock(&n->zone.lock);
  if (pmm_sites_enabled)
    pmm_site_record_free(1, __builtin_return_address(0));
}

uint16_t pmm_get_ref(void *ptr) {
  if (!ptr)
    return 0;
  if (!pmm_is_managed((uint64_t)ptr))
    return 1;
  uint64_t pfn = (uint64_t)ptr / PAGE_SIZE;
  return __atomic_load_n(&pmm_refcounts[pfn - pmm_lowest_page], __ATOMIC_RELAXED);
}

static volatile uint64_t buddy_mark_used_skips;

void pmm_mark_used(void *ptr, size_t count) {
  if (count == 0 || !ptr)
    return;

  uint64_t addr = (uint64_t)ptr;
  if (addr == pmm_zero_page_phys)
    return;

  size_t start_bit = addr / PAGE_SIZE;

  for (size_t i = 0; i < count; i++) {
    size_t pfn = start_bit + i;
    if (pmm_managed_bitmap && pfn >= pmm_lowest_page && pfn < pmm_highest_page &&
        pmm_bitmap_test(pmm_managed_bitmap, pfn - pmm_lowest_page) &&
        !pmm_bitmap_test(pmm_bitmap, pfn - pmm_lowest_page)) {
      uint64_t n =
          __atomic_add_fetch(&buddy_mark_used_skips, 1, __ATOMIC_RELAXED);
      if (n <= 8) {
        kprintf("%s", (KLOG_CLR_RED
                  "[PMM] WARN: pmm_mark_used on a free buddy page " KLOG_CLR_RESET));
        kprintf("0x%016llX", (unsigned long long)((uint64_t)pfn * PAGE_SIZE));
        kprintf("%s", (" - ignored\n"));
      }
      continue;
    }
    pmm_bitmap_set_range(pmm_bitmap, pfn, 1);
  }
}

/* Low-watermark hook for kswapd. The reclaim thread installs it; the buddy
 * slow path calls it once free memory falls under the watermark. The hook
 * only wakes the thread, so the allocator never reclaims inline. */
static size_t pmm_low_watermark_pages;
static void (*pmm_low_watermark_hook)(void);

void pmm_set_low_watermark(size_t pages, void (*hook)(void)) {
  pmm_low_watermark_pages = pages;
  __atomic_store_n(&pmm_low_watermark_hook, hook, __ATOMIC_RELEASE);
}

__attribute__((optimize("O3"))) void *pmm_alloc_pages(size_t count) {
  if (count == 0)
    return NULL;

  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  int node = (cpu && cpu->cpu_id < MAX_CPUS) ? numa_cpu_to_node(cpu->cpu_id) : 0;
  hal_irq_restore(flags);

  void *res = pmm_alloc_pages_node(count, node);
  if (res) {
    struct thread *cur = sched_get_current();
    if (cur)
      cur->pmm_alloc_bytes += (uint64_t)count * PAGE_SIZE;
    if (pmm_sites_enabled)
      pmm_site_record_alloc(count, __builtin_return_address(0));
  }
  void (*hook)(void) = __atomic_load_n(&pmm_low_watermark_hook, __ATOMIC_ACQUIRE);
  if (res && hook && pmm_get_free_pages_including_pcp() < pmm_low_watermark_pages)
    hook();
  return res;
}

void *pmm_alloc_pages_constrained(size_t count, uint64_t max_phys_addr) {
  return pmm_alloc_pages_range(count, 0, max_phys_addr);
}

void *pmm_alloc_pages_range(size_t count, uint64_t min_phys_addr,
                            uint64_t max_phys_addr) {
  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  int node = (cpu && cpu->cpu_id < MAX_CPUS) ? numa_cpu_to_node(cpu->cpu_id) : 0;
  hal_irq_restore(flags);

  struct numa_node *n = numa_get_node(node);
  void *res = buddy_alloc_pages_range(&n->zone, count, min_phys_addr, max_phys_addr);
  if (res) {
    if (pmm_sites_enabled)
      pmm_site_record_alloc(count, __builtin_return_address(0));
    return res;
  }

  // Try fallback nodes if local node cannot satisfy range
  for (int fb = 0; fb < MAX_NUMA_NODES; fb++) {
    int alt_node = n->fallback_order[fb];
    if (alt_node == NUMA_NO_NODE || alt_node == node)
      continue;
    struct numa_node *an = numa_get_node(alt_node);
    if (!an->online)
      continue;
    res = buddy_alloc_pages_range(&an->zone, count, min_phys_addr, max_phys_addr);
    if (res)
      return res;
  }

  return NULL;
}

__attribute__((optimize("O3"))) void *pmm_alloc_page(void) {
  void *page = pmm_pcp_alloc_page();
  if (page) {
    struct thread *cur = sched_get_current();
    if (cur)
      cur->pmm_alloc_bytes += PAGE_SIZE;
    if (pmm_sites_enabled)
      pmm_site_record_alloc(1, __builtin_return_address(0));
    return page;
  }
  return pmm_alloc_pages(1);
}

__attribute__((optimize("O3"))) void *pmm_alloc_huge_page(void) {
  void *phys = pmm_alloc_pages(512);
  if (!phys)
    return NULL;
  if ((uint64_t)phys & 0x1FFFFFULL) {
    pmm_free_pages(phys, 512);
    return NULL;
  }
  return phys;
}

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
