#include "mm/pmm/pmm_internal.h"
#include <ascension/mm/numa.h>
#include <ascension/mm/page_ops.h>
#include "hal/hal.h"
#include "console/klog.h"
#include "lib/string.h"
#include "smp/smp.h"
#include <ascension/sched/sched.h>
#include <ascension/cpu/features.h>
#include "linuxkpi/fpu.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

static struct pcp_cache pcp_caches[MAX_CPUS];
static bool pcp_initialized = false;

void pmm_pcp_init(void) {
  for (uint32_t i = 0; i < MAX_CPUS; i++) {
    pcp_caches[i].count = 0;
    spinlock_init(&pcp_caches[i].lock);
  }
  pcp_initialized = true;
  kprintf("%s", ("[PMM] Per-CPU Page Frame Allocator (PCP) initialized.\n"));
}

size_t pmm_pcp_total_cached(void) {
  size_t total = 0;
  uint32_t ncpus = cpu_get_count();
  if (ncpus == 0 || ncpus > MAX_CPUS)
    ncpus = MAX_CPUS;
  for (uint32_t i = 0; i < ncpus; i++) {
    total += __atomic_load_n(&pcp_caches[i].count, __ATOMIC_RELAXED);
  }
  return total;
}

static void pmm_pcp_free_batch_to_zones(void **pages, uint32_t count) {
  if (count == 0)
    return;

  if (numa_node_count() <= 1) {
    struct numa_node *dn = numa_get_node(0);
    pmm_zone_lock(&dn->zone.lock);
    for (uint32_t i = 0; i < count; i++) {
      if (i && (i & 63) == 0) {
        buddy_zone_publish_free_pages(&dn->zone);
        pmm_zone_unlock(&dn->zone.lock);
        tlb_shootdown_poll();
        pmm_zone_lock(&dn->zone.lock);
      }
      buddy_free_internal_nopublish(&dn->zone, (uint64_t)pages[i], 0);
    }
    buddy_zone_publish_free_pages(&dn->zone);
    pmm_zone_unlock(&dn->zone.lock);
    return;
  }

  uint32_t idx = 0;
  while (idx < count) {
    int node = numa_phys_to_node((uint64_t)pages[idx]);
    struct numa_node *dn = numa_get_node(node);
    pmm_zone_lock(&dn->zone.lock);
    uint32_t batched = 0;
    while (idx < count && numa_phys_to_node((uint64_t)pages[idx]) == node) {
      if (batched && (batched & 63) == 0) {
        buddy_zone_publish_free_pages(&dn->zone);
        pmm_zone_unlock(&dn->zone.lock);
        tlb_shootdown_poll();
        pmm_zone_lock(&dn->zone.lock);
      }
      buddy_free_internal_nopublish(&dn->zone, (uint64_t)pages[idx], 0);
      idx++;
      batched++;
    }
    buddy_zone_publish_free_pages(&dn->zone);
    pmm_zone_unlock(&dn->zone.lock);
  }
}

__attribute__((optimize("O3"))) void *pmm_pcp_alloc_page(void) {
  if (!pcp_initialized)
    return NULL;

  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS)
    return NULL;

  uint32_t cpu_id = cpu->cpu_id;
  struct pcp_cache *pcp = &pcp_caches[cpu_id];

  /* A remote pressure drain can move these frames back to the buddy.
   * Hold the cache lock through the pop and reference-count handoff. */
  spinlock_acquire(&pcp->lock);
  if (__builtin_expect(pcp->count > 0, 1)) {
    void *page = pcp->pages[--pcp->count];
    uint64_t pfn = (uint64_t)page / PAGE_SIZE;
    __atomic_store_n(&pmm_refcounts[pfn - pmm_lowest_page], 1, __ATOMIC_RELEASE);
    spinlock_release(&pcp->lock);
    return page;
  }
  spinlock_release(&pcp->lock);

  /* Refill a local batch from the buddy zone without holding pcp->lock. */
  int node = numa_cpu_to_node(cpu_id);
  struct numa_node *n = numa_get_node(node);
  void *batch[PCP_BATCH];

  pmm_zone_lock(&n->zone.lock);
  uint32_t got = buddy_alloc_batch_locked(&n->zone, batch, PCP_BATCH);
  pmm_zone_unlock(&n->zone.lock);

  // If local node was empty, try fallback nodes
  if (got == 0) {
    for (int fb = 0; fb < MAX_NUMA_NODES; fb++) {
      int alt_node = n->fallback_order[fb];
      if (alt_node == NUMA_NO_NODE || alt_node == node)
        continue;
      struct numa_node *an = numa_get_node(alt_node);
      if (!an->online)
        continue;

      pmm_zone_lock(&an->zone.lock);
      got = buddy_alloc_batch_locked(&an->zone, batch, PCP_BATCH);
      pmm_zone_unlock(&an->zone.lock);
      if (got > 0)
        break;
    }
  }

  if (got == 0)
    return NULL;

  void *page = batch[--got];
  uint64_t pfn = (uint64_t)page / PAGE_SIZE;
  __atomic_store_n(&pmm_refcounts[pfn - pmm_lowest_page], 1, __ATOMIC_RELEASE);

  if (got > 0) {
    void *overflow[PCP_BATCH];
    uint32_t overflow_count = 0;

    hal_irq_state_t flags = hal_irq_save();
    cpu = cpu_get_current();
    if (cpu && cpu->cpu_id < MAX_CPUS) {
      pcp = &pcp_caches[cpu->cpu_id];
      spinlock_acquire(&pcp->lock);
      uint32_t space = pcp->count < PCP_CAPACITY ? PCP_CAPACITY - pcp->count : 0;
      uint32_t to_stash = got < space ? got : space;
      for (uint32_t i = 0; i < to_stash; i++) {
        pcp->pages[pcp->count++] = batch[i];
      }
      spinlock_release(&pcp->lock);
      for (uint32_t i = to_stash; i < got; i++) {
        overflow[overflow_count++] = batch[i];
      }
    } else {
      for (uint32_t i = 0; i < got; i++) {
        overflow[overflow_count++] = batch[i];
      }
    }
    hal_irq_restore(flags);

    if (overflow_count > 0)
      pmm_pcp_free_batch_to_zones(overflow, overflow_count);
  }

  pmm_check_low_watermark();
  return page;
}

__attribute__((optimize("O3"))) uint32_t
pmm_pcp_alloc_batch(void **out, uint32_t max_count) {
  if (!pcp_initialized || max_count == 0)
    return 0;

  uint32_t got = 0;
  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS) {
    hal_irq_restore(flags);
    return 0;
  }

  uint32_t cpu_id = cpu->cpu_id;
  struct pcp_cache *pcp = &pcp_caches[cpu_id];
  spinlock_acquire(&pcp->lock);
  while (got < max_count && pcp->count > 0) {
    void *page = pcp->pages[--pcp->count];
    uint64_t pfn = (uint64_t)page / PAGE_SIZE;
    __atomic_store_n(&pmm_refcounts[pfn - pmm_lowest_page], 1, __ATOMIC_RELEASE);
    out[got++] = page;
  }
  spinlock_release(&pcp->lock);
  hal_irq_restore(flags);

  if (got < max_count) {
    int node = numa_cpu_to_node(cpu_id);
    struct numa_node *n = numa_get_node(node);
    pmm_zone_lock(&n->zone.lock);
    uint32_t buddy_got =
        buddy_alloc_batch_locked(&n->zone, out + got, max_count - got);
    pmm_zone_unlock(&n->zone.lock);
    for (uint32_t i = 0; i < buddy_got; i++) {
      uint64_t pfn = (uint64_t)out[got + i] / PAGE_SIZE;
      __atomic_store_n(&pmm_refcounts[pfn - pmm_lowest_page], 1,
                       __ATOMIC_RELEASE);
    }
    got += buddy_got;
  }

  return got;
}

__attribute__((optimize("O3"))) bool pmm_pcp_free_page(void *ptr) {
  if (!pcp_initialized || !ptr)
    return false;

  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS)
    return false;

  struct pcp_cache *pcp = &pcp_caches[cpu->cpu_id];

  spinlock_acquire(&pcp->lock);
  if (pcp->count < PCP_CAPACITY) {
    pcp->pages[pcp->count++] = ptr;
    spinlock_release(&pcp->lock);
    return true;
  }

  /* Cache is full: pop PCP_BATCH pages into a local array to drain.
   * Keep 'ptr' in the local cache as a hot page. */
  void *drain_batch[PCP_BATCH];
  for (uint32_t i = 0; i < PCP_BATCH; i++) {
    drain_batch[i] = pcp->pages[--pcp->count];
  }
  pcp->pages[pcp->count++] = ptr;
  spinlock_release(&pcp->lock);

  /* Drain popped pages to their respective NUMA buddy zones without holding pcp->lock */
  pmm_pcp_free_batch_to_zones(drain_batch, PCP_BATCH);

  return true;
}

void pmm_pcp_drain_local(void) {
  if (!pcp_initialized)
    return;

  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS) {
    hal_irq_restore(flags);
    return;
  }

  struct pcp_cache *pcp = &pcp_caches[cpu->cpu_id];
  spinlock_acquire(&pcp->lock);
  uint32_t count = pcp->count;
  void *drain_buf[PCP_CAPACITY];
  for (uint32_t i = 0; i < count; i++) {
    drain_buf[i] = pcp->pages[i];
  }
  pcp->count = 0;
  spinlock_release(&pcp->lock);
  hal_irq_restore(flags);

  pmm_pcp_free_batch_to_zones(drain_buf, count);
}

void pmm_pcp_drain_all(void) {
  if (!pcp_initialized)
    return;

  pmm_zero_pool_drain_all();

  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    struct pcp_cache *pcp = &pcp_caches[c];
    spinlock_acquire(&pcp->lock);
    uint32_t count = pcp->count;
    void *drain_buf[PCP_CAPACITY];
    for (uint32_t i = 0; i < count; i++) {
      drain_buf[i] = pcp->pages[i];
    }
    pcp->count = 0;
    spinlock_release(&pcp->lock);

    pmm_pcp_free_batch_to_zones(drain_buf, count);
  }
}

/* ---- Pre-zeroed page pool -------------------------------------------------
 *
 * Anonymous faults, BSS, CoW-zero breaks and exec-stack setup all need a
 * freshly zeroed frame (~1-2 us of memset on the fault path).  This pool
 * moves the zeroing to idle CPUs: the idle loops refill it in the background
 * and fault paths pop an already-zeroed frame with no memset.
 *
 * Ownership matches the PCP convention: pooled frames are out of the buddy
 * free lists with refcount 0 (owned by the pool); pop sets refcount 1.  The
 * per-CPU pcp lock guards the local pool (short sections only).  Allocation
 * and zeroing in refill happen outside the lock.  page_zero is the GP-reg
 * non-temporal engine, safe in any context (see page_ops_init).
 *
 * Bounds: ZERO_POOL_CAP frames per CPU are hidden from the buddy allocator,
 * so every OOM path must be able to reclaim them — pmm_zero_pool_drain_all()
 * (also called from pmm_pcp_drain_all above) returns them to PCP/buddy, and
 * pmm_get_free_pages() counts them as free.  Consumers must always fall back
 * to alloc+zero inline when the pool is empty, and must only use pooled pages
 * where a zeroed frame is actually wanted (never for pages that will be fully
 * overwritten, e.g. CoW copies) and where no NUMA bind policy applies.
 */
#define ZERO_POOL_CAP 128
#define ZERO_POOL_REFILL 32

static void *zero_pool[MAX_CPUS][ZERO_POOL_CAP];
static uint32_t zero_count[MAX_CPUS];
/* Observability: hits+misses say whether the pool is warm when faults need
 * it; refilled counts idle-produced pages. Reported in fork_probe_maybe_dump
 * next to the TSC table so boot-vs-steady-state hit rate is visible. */
static uint64_t zero_hits;
static uint64_t zero_misses;
static uint64_t zero_refilled;

void pmm_zero_pool_stats(uint64_t *hits, uint64_t *misses,
                         uint64_t *refilled, size_t *cached) {
  if (hits)
    *hits = __atomic_load_n(&zero_hits, __ATOMIC_RELAXED);
  if (misses)
    *misses = __atomic_load_n(&zero_misses, __ATOMIC_RELAXED);
  if (refilled)
    *refilled = __atomic_load_n(&zero_refilled, __ATOMIC_RELAXED);
  if (cached)
    *cached = pmm_zero_pool_total_cached();
}

/* Pooled frames are trusted to stay zero for as long as they sit here, so a
 * stray kernel write into a freed frame (a use-after-free) is handed straight
 * to userspace as "zeroed" memory. Check a sample of pops, report what the
 * corruption looks like, and zero the frame so the consumer still gets what it
 * asked for. Reading a frame that was filled with non-temporal stores costs a
 * DRAM round trip, which is why this samples instead of checking every pop. */
#ifdef PMM_ZERO_POOL_VERIFY
static void zero_pool_verify(void *page) {
  static uint32_t tick;
  static uint32_t reports;
  if (__atomic_fetch_add(&tick, 1, __ATOMIC_RELAXED) & 7)
    return;

  const uint64_t *w = (const uint64_t *)PHYS_TO_VIRT((uint64_t)page);
  for (uint32_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++) {
    if (!w[i])
      continue;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 8) {
      kprintf("[PMM] zero-pool frame %#llx was dirty at +%#x: %#llx %#llx "
            "%#llx %#llx - zeroing it (a kernel write hit a freed frame)\n",
            (unsigned long long)(uintptr_t)page,
            (unsigned)(i * sizeof(uint64_t)), (unsigned long long)w[i],
            (unsigned long long)(i + 1 < 512 ? w[i + 1] : 0),
            (unsigned long long)(i + 2 < 512 ? w[i + 2] : 0),
            (unsigned long long)(i + 3 < 512 ? w[i + 3] : 0));
    }
    memset((void *)w, 0, PAGE_SIZE);
    return;
  }
}
#else
static inline void zero_pool_verify(void *page) { (void)page; }
#endif

void *pmm_alloc_zeroed_page(void) {
  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS) {
    hal_irq_restore(flags);
    return NULL;
  }

  void *page = NULL;
  uint32_t id = cpu->cpu_id;
  struct pcp_cache *pcp = &pcp_caches[id];

  spinlock_acquire(&pcp->lock);
  if (zero_count[id] > 0) {
    page = zero_pool[id][--zero_count[id]];
    uint64_t pfn = (uint64_t)page / PAGE_SIZE;
    __atomic_store_n(&pmm_refcounts[pfn - pmm_lowest_page], 1,
                     __ATOMIC_RELEASE);
  }
  spinlock_release(&pcp->lock);
  hal_irq_restore(flags);
  if (page) {
    __atomic_add_fetch(&zero_hits, 1, __ATOMIC_RELAXED);
    zero_pool_verify(page);
    struct thread *cur = sched_get_current();
    if (cur)
      cur->pmm_alloc_bytes += PAGE_SIZE;
  } else {
    __atomic_add_fetch(&zero_misses, 1, __ATOMIC_RELAXED);
  }
  return page;
}

bool pmm_zero_pool_needs_refill(void) {
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS)
    return false;
  return __atomic_load_n(&zero_count[cpu->cpu_id], __ATOMIC_RELAXED) <
             ZERO_POOL_CAP &&
         !pmm_memory_low(); /* others need the pages more */
}

/* The last resort when the buddy lists are empty: a frame from the caches of
 * any CPU. pmm_get_free_pages() counts those as free, so code that checks it
 * and leaves a reserve must be able to get them. */
void *pmm_pcp_steal_page(void) {
  if (!pcp_initialized)
    return NULL;
  uint32_t ncpus = cpu_get_count();
  if (ncpus == 0 || ncpus > MAX_CPUS)
    ncpus = MAX_CPUS;
  for (uint32_t i = 0; i < ncpus; i++) {
    struct pcp_cache *pcp = &pcp_caches[i];
    if (!__atomic_load_n(&pcp->count, __ATOMIC_RELAXED) &&
        !__atomic_load_n(&zero_count[i], __ATOMIC_RELAXED))
      continue;
    void *page = NULL;
    spinlock_acquire(&pcp->lock);
    if (pcp->count > 0)
      page = pcp->pages[--pcp->count];
    else if (zero_count[i] > 0)
      page = zero_pool[i][--zero_count[i]];
    if (page)
      __atomic_store_n(&pmm_refcounts[(uint64_t)page / PAGE_SIZE -
                                      pmm_lowest_page], 1, __ATOMIC_RELEASE);
    spinlock_release(&pcp->lock);
    if (page)
      return page;
  }
  return NULL;
}

size_t pmm_zero_pool_total_cached(void) {
  size_t total = 0;
  for (uint32_t i = 0; i < MAX_CPUS; i++)
    total += __atomic_load_n(&zero_count[i], __ATOMIC_RELAXED);
  return total;
}

void pmm_zero_pool_refill(uint32_t max_pages) {
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS)
    return;
  uint32_t id = cpu->cpu_id;

  while (max_pages > 0) {
    uint32_t batch = max_pages > 32 ? 32 : max_pages;
    void *phys_pages[32];
    void *virt_pages[32];
    uint32_t allocated = pmm_pcp_alloc_batch(phys_pages, batch);
    for (uint32_t i = 0; i < allocated; i++) {
      virt_pages[i] = PHYS_TO_VIRT((uint64_t)phys_pages[i]);
    }

    if (allocated == 0)
      return;

    /* Zero all allocated frames via hardware streaming non-temporal stores
     * bypassing CPU caches, draining WC buffers with a single sfence.
     * Uses AVX2 / AVX-512 non-temporal stores when available with FPU guard. */
    if (cpu_has_avx2() || cpu_has_avx512()) {
      kernel_fpu_begin();
      page_zero_batch(virt_pages, allocated);
      kernel_fpu_end();
    } else {
      page_zero_nt_batch(virt_pages, allocated);
    }

    for (uint32_t i = 0; i < allocated; i++) {
      uint64_t pfn = (uint64_t)phys_pages[i] / PAGE_SIZE;
      __atomic_store_n(&pmm_refcounts[pfn - pmm_lowest_page], 0, __ATOMIC_RELEASE);
    }

    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&pcp_caches[id].lock);
    uint32_t current_count = zero_count[id];
    uint32_t space = current_count < ZERO_POOL_CAP ? ZERO_POOL_CAP - current_count : 0;
    uint32_t to_add = allocated < space ? allocated : space;

    for (uint32_t i = 0; i < to_add; i++) {
      zero_pool[id][current_count + i] = phys_pages[i];
    }
    zero_count[id] = current_count + to_add;
    __atomic_add_fetch(&zero_refilled, to_add, __ATOMIC_RELAXED);
    spinlock_release(&pcp_caches[id].lock);
    hal_irq_restore(flags);

    /* If the pool became full during refill, return excess pages to PCP */
    for (uint32_t i = to_add; i < allocated; i++) {
      pmm_pcp_free_page(phys_pages[i]);
    }

    if (to_add < allocated)
      return; /* Pool is completely full */

    max_pages -= allocated;
  }
}

void pmm_zero_pool_drain_all(void) {
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    void *drain_buf[ZERO_POOL_CAP];
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&pcp_caches[c].lock);
    uint32_t count = zero_count[c] <= ZERO_POOL_CAP ? zero_count[c] : 0;
    for (uint32_t i = 0; i < count; i++)
      drain_buf[i] = zero_pool[c][i];
    zero_count[c] = 0;
    spinlock_release(&pcp_caches[c].lock);
    hal_irq_restore(flags);

    for (uint32_t i = 0; i < count; i++)
      pmm_pcp_free_page(drain_buf[i]);
  }
}
