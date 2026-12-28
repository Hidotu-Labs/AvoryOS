#include <ascension/mm/ksm.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/vma.h>
#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/zram.h>
#include "../console/klog.h"
#include "../lib/string.h"
#include "../lock/spinlock.h"
#include <ascension/sched/sched.h>
#include "../apic/lapic_timer.h"
#include "../smp/smp.h"

/* Same-page merging.
 *
 * A cycle walks every program twice. The first walk reads the pages nobody
 * used since the previous cycle and notes which contents occur more than once,
 * in two bitmaps indexed by a hash. The second walk write-protects, compares
 * and merges only pages marked there, and pages full of zeros. Pages in use
 * are never protected, so merging costs a program nothing until it writes to
 * a page it had left alone for at least a cycle.
 *
 * Coldness comes from the accessed bit: the second walk clears it and flushes
 * the TLB, so a clear bit in the next cycle means an unused page. The first
 * walk must not clear it, or the second would take pages in use for cold. */
#define KSM_BUCKETS 16384
#define KSM_FILTER_BITS 22 /* two bitmaps of 512 KiB, held during a cycle */
#define KSM_MAX_NODES 16384 /* distinct contents, 512 KiB, same */
#define KSM_MAX_CHAIN_PROBES 16
#define KSM_BATCH 64
#define KSM_TABLES_PER_LOCK 8
/* Stay well below the 16-bit frame reference count. */
#define KSM_MAX_SHARERS 16000
/* Pause between slices, so that a cycle never holds a CPU for long. Every page
 * is read in full: a slice must stay small next to the last-level cache, or
 * it evicts what the running programs use (3 MB on small laptops). */
#define KSM_SLICE_PAGES 128
#define KSM_SLICE_PAUSE 10u /* ticks, ~1 ms each */

/* Merging waits while less than half of the CPU time is idle, because with SMT
 * that already means that every core is in use. Real memory pressure overrides
 * this: swapping would cost the programs more. */
#define KSM_BUSY_WINDOW_MS 500u
#define KSM_BUSY_RETRY 10000u

#define KSM_EAGER_INTERVAL 10000u
#define KSM_MAX_EAGER_INTERVAL 60000u
#define KSM_IDLE_INTERVAL 60000u
#define KSM_MAX_IDLE_INTERVAL 480000u
/* A cycle that merges fewer pages than this makes the next one wait longer. */
#define KSM_WORTHWHILE 64

struct ksm_node {
  uint64_t phys_page; /* holds a reference until the cycle ends */
  uint64_t hash;
  uint32_t next; /* 0 = end of list */
  bool shared;
};

struct ksm_item {
  uint64_t va, phys; /* phys is pinned; 0 = dropped */
  uint64_t hash;
  uint64_t replacement;
};

/* All below is used by the one running cycle only. */
static struct ksm_node *ksm_nodes;
static uint32_t ksm_node_count;
static uint64_t *ksm_seen, *ksm_twice;
static uint32_t ksm_buckets[KSM_BUCKETS];
static struct ksm_item ksm_items[KSM_BATCH];

static volatile uint32_t ksm_scan_active = 0;
static struct ksm_stats ksm_global_stats = {0};
static volatile bool ksm_enabled = true;
static struct thread *ksm_thread = NULL;
static bool ksm_available;
static bool ksm_give_way; /* the daemon's cycle stops early */

static uint64_t ksm_hash_page(const uint64_t *data) {
  uint64_t h[4] = {0x9E3779B97F4A7C15ULL, 0xC2B2AE3D27D4EB4FULL,
                   0x165667B19E3779F9ULL, 0x27D4EB2F165667C5ULL};
  for (int i = 0; i < 512; i += 4)
    for (int k = 0; k < 4; k++) {
      h[k] = (h[k] ^ data[i + k]) * 0x9FB21C651E98DF25ULL;
      h[k] ^= h[k] >> 32;
    }
  uint64_t r = h[0];
  for (int k = 1; k < 4; k++) {
    r = (r ^ h[k]) * 0x9FB21C651E98DF25ULL;
    r ^= r >> 29;
  }
  return r;
}

static inline bool ksm_is_page_zero(const uint64_t *data) {
  for (int i = 0; i < 512; i++) {
    if (data[i] != 0)
      return false;
  }
  return true;
}

static inline uint64_t ksm_filter_bit(uint64_t hash) {
  return hash >> (64 - KSM_FILTER_BITS);
}

static bool ksm_vma_eligible(struct vma *v) {
  if (!v)
    return false;
  /* Only exclusive anonymous pages can be frozen through this one PTE.
   * File-cache, shared-memory and device aliases may remain writable. */
  if (!(v->flags & MAP_PRIVATE) || !(v->flags & MAP_ANONYMOUS) ||
      !(v->prot & PROT_WRITE) ||
      (v->flags & (MAP_SHARED | MAP_SYSV_SHM | MAP_LOCKED)) || v->linux_vma || v->file_node)
    return false;
  return true;
}

/* Pin up to KSM_BATCH unused pages of mm from *va on. Returns their number and
 * advances *va; *done is set at the end of the address space. With `age`, used
 * pages lose their accessed bit; *aged then asks for a flush. */
static unsigned ksm_collect(struct mm_struct *mm, uint64_t cr3, uint64_t *va,
                            bool age, bool *aged, bool *done) {
  uint64_t zero = pmm_get_zero_page_phys();
  unsigned n = 0;
  spinlock_acquire(&mm->lock);
  for (unsigned tables = 0; n < KSM_BATCH && tables < KSM_TABLES_PER_LOCK;
       tables++) {
    struct vma *v = mm->mlockall_future ? NULL
                                        : vmm_vma_after(mm->vmas.root, *va);
    if (!v) {
      *done = true;
      break;
    }
    if (*va < v->start)
      *va = v->start;
    if (!ksm_vma_eligible(v)) {
      *va = v->end;
      continue;
    }
    uint64_t at = *va, end = (at | 0x1FFFFFULL) + 1;
    if (end > v->end)
      end = v->end;
    vmm_lock_acquire_for((uint64_t *)cr3, at);
    uint64_t *pte = vmm_get_pte_ptr((uint64_t *)cr3, at);
    if (!pte)
      at = end;
    for (; at < end && n < KSM_BATCH; at += PAGE_SIZE, pte++) {
      uint64_t entry = __atomic_load_n(pte, __ATOMIC_RELAXED);
      uint64_t phys = entry & PAGE_MASK;
      if (!(entry & PAGE_FLAG_PRESENT) || !(entry & PAGE_FLAG_USER) ||
          (entry & PAGE_FLAG_MLOCKED) ||
          !(entry & (PAGE_FLAG_RW | PAGE_FLAG_COW)) || phys == zero ||
          vmm_is_vdso_frame(phys) || !pmm_is_managed(phys))
        continue;
      if (entry & PAGE_FLAG_A) {
        if (age) {
          __atomic_fetch_and(pte, ~PAGE_FLAG_A, __ATOMIC_RELAXED);
          *aged = true;
        }
        continue;
      }
      /* More references mean a merged page, a fork's page or a driver. */
      if (pmm_get_ref((void *)phys) != 1)
        continue;
      pmm_incref((void *)phys);
      ksm_items[n++] = (struct ksm_item){.va = at, .phys = phys};
    }
    vmm_lock_release();
    *va = at;
  }
  spinlock_release(&mm->lock);
  return n;
}

/* First walk: note the contents. A program may change a page while it is read;
 * then the note is wrong, which the second walk finds out. */
static void ksm_count_batch(unsigned n) {
  for (unsigned i = 0; i < n; i++) {
    uint64_t bit =
        ksm_filter_bit(ksm_hash_page(PHYS_TO_VIRT(ksm_items[i].phys)));
    uint64_t mask = 1ULL << (bit & 63);
    if (ksm_seen[bit >> 6] & mask)
      ksm_twice[bit >> 6] |= mask;
    ksm_seen[bit >> 6] |= mask;
    pmm_free_page((void *)ksm_items[i].phys);
  }
}

/* The page's frozen contents: find an equal one, or offer it to later pages. */
static void ksm_find_replacement(struct ksm_item *it) {
  const uint64_t *words = PHYS_TO_VIRT(it->phys);
  uint64_t zero = pmm_get_zero_page_phys();
  if (zero && ksm_is_page_zero(words)) {
    it->replacement = zero;
    return;
  }
  it->hash = ksm_hash_page(words);
  uint32_t *bucket = &ksm_buckets[it->hash % KSM_BUCKETS];
  unsigned probes = 0;
  for (uint32_t i = *bucket; i && probes++ < KSM_MAX_CHAIN_PROBES;
       i = ksm_nodes[i].next) {
    struct ksm_node *node = &ksm_nodes[i];
    if (node->hash != it->hash || node->phys_page == it->phys ||
        pmm_get_ref((void *)node->phys_page) > KSM_MAX_SHARERS ||
        memcmp(PHYS_TO_VIRT(node->phys_page), words, PAGE_SIZE))
      continue;
    if (!node->shared) {
      node->shared = true;
      ksm_global_stats.pages_shared++;
    }
    it->replacement = node->phys_page;
    pmm_incref((void *)it->replacement); /* the new mapping's */
    return;
  }
  if (ksm_node_count < KSM_MAX_NODES) {
    pmm_incref((void *)it->phys);
    ksm_nodes[ksm_node_count] = (struct ksm_node){
        .phys_page = it->phys, .hash = it->hash, .next = *bucket};
    *bucket = ksm_node_count++;
  }
}

/* Second walk. Returns the pages merged; drops every pin. */
static unsigned ksm_merge_batch(struct mm_struct *mm, uint64_t cr3,
                                unsigned n) {
  unsigned wanted = 0, merged = 0;
  for (unsigned i = 0; i < n; i++) {
    const uint64_t *words = PHYS_TO_VIRT(ksm_items[i].phys);
    uint64_t bit = ksm_filter_bit(ksm_hash_page(words));
    if ((ksm_twice[bit >> 6] >> (bit & 63) & 1) || ksm_is_page_zero(words))
      ksm_items[wanted++] = ksm_items[i];
    else
      pmm_free_page((void *)ksm_items[i].phys);
  }
  if (!wanted)
    return 0;

  /* Write-protect them. The pin makes a write fault copy the page instead of
   * reusing it, so the contents stay put from the flush below on. */
  bool flush = false;
  spinlock_acquire(&mm->lock);
  for (unsigned i = 0; i < wanted; i++) {
    struct ksm_item *it = &ksm_items[i];
    struct vma *v = vma_find(&mm->vmas, it->va);
    bool ok = false;
    vmm_lock_acquire_for((uint64_t *)cr3, it->va);
    uint64_t *pte = vmm_get_pte_ptr((uint64_t *)cr3, it->va);
    uint64_t entry = pte ? *pte : 0;
    if (ksm_vma_eligible(v) && (entry & PAGE_FLAG_PRESENT) &&
        (entry & PAGE_FLAG_USER) && !(entry & PAGE_FLAG_MLOCKED) &&
        !(entry & PAGE_FLAG_A) && (entry & (PAGE_FLAG_RW | PAGE_FLAG_COW)) &&
        (entry & PAGE_MASK) == it->phys && pmm_get_ref((void *)it->phys) == 2) {
      ok = true;
      if (entry & PAGE_FLAG_RW) {
        *pte = (entry & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
        flush = true;
      }
    }
    vmm_lock_release();
    if (!ok) {
      pmm_free_page((void *)it->phys);
      it->phys = 0;
    }
  }
  /* Until the flush, other CPUs can still write to these frames: a write
   * fault that copied one now would lose what they write. */
  if (flush)
    __atomic_add_fetch(&mm->cow_flushes, 1, __ATOMIC_ACQ_REL);
  spinlock_release(&mm->lock);
  /* Spinlocks mask IRQs, so the synchronous flush must be outside them. */
  if (flush) {
    tlb_shootdown_context_for_pcid(cr3, mm->pcid);
    __atomic_sub_fetch(&mm->cow_flushes, 1, __ATOMIC_RELEASE);
  }

  for (unsigned i = 0; i < wanted; i++)
    if (ksm_items[i].phys)
      ksm_find_replacement(&ksm_items[i]);

  spinlock_acquire(&mm->lock);
  for (unsigned i = 0; i < wanted; i++) {
    struct ksm_item *it = &ksm_items[i];
    if (!it->phys || !it->replacement)
      continue;
    vmm_lock_acquire_for((uint64_t *)cr3, it->va);
    uint64_t *pte = vmm_get_pte_ptr((uint64_t *)cr3, it->va);
    uint64_t entry = pte ? *pte : 0;
    /* Any write, unmap or protection change since then cancels the merge, and
     * so does a third reference: a driver may be using the frame. */
    bool valid = (entry & PAGE_FLAG_PRESENT) && (entry & PAGE_FLAG_COW) &&
                 !(entry & (PAGE_FLAG_RW | PAGE_FLAG_MLOCKED)) &&
                 (entry & PAGE_MASK) == it->phys &&
                 pmm_get_ref((void *)it->phys) == 2;
    if (valid)
      *pte = it->replacement | (entry & ~PAGE_MASK);
    vmm_lock_release();
    if (valid) {
      pmm_free_page((void *)it->phys); /* the former mapping's */
      merged++;
      if (it->replacement == pmm_get_zero_page_phys())
        ksm_global_stats.zero_pages_merged++;
      else
        ksm_global_stats.pages_sharing++;
    } else if (it->replacement != pmm_get_zero_page_phys()) {
      pmm_free_page((void *)it->replacement);
    }
  }
  spinlock_release(&mm->lock);
  /* The pins keep the old frames until no CPU can read them any more. */
  if (merged)
    tlb_shootdown_context_for_pcid(cr3, mm->pcid);
  for (unsigned i = 0; i < wanted; i++)
    if (ksm_items[i].phys)
      pmm_free_page((void *)ksm_items[i].phys);
  return merged;
}

/* Whether programs need the CPUs, judged over at least KSM_BUSY_WINDOW_MS.
 * Called by the daemon only. */
static bool ksm_cpus_busy(void) {
  static uint64_t last_ms, last_idle;
  static bool busy;
  uint64_t now = lapic_timer_get_ms();
  uint64_t elapsed = now - last_ms;
  if (elapsed < KSM_BUSY_WINDOW_MS)
    return busy;
  uint32_t cpus = cpu_get_count();
  uint64_t idle = 0;
  for (uint32_t i = 0; i < cpus; i++) {
    uint64_t ms = 0;
    sched_get_cpu_times(i, NULL, NULL, &ms);
    idle += ms;
  }
  uint64_t idled = idle > last_idle ? idle - last_idle : 0;
  busy = idled * 2 < elapsed * cpus;
  last_ms = now;
  last_idle = idle;
  return busy;
}

static bool ksm_should_give_way(void) {
  return ksm_cpus_busy();
}

static void ksm_pause(void) {
  struct thread *self = sched_get_current();
  if (!self || self != ksm_thread) { /* a cycle asked for through /proc */
    sched_yield();
    return;
  }
  sched_prepare_sleep(self, lapic_timer_get_ticks() + KSM_SLICE_PAUSE);
  sched_yield();
  self->wakeup_ticks = 0;
  self->state = THREAD_RUNNING;
  ksm_give_way = ksm_should_give_way();
}

static uint64_t ksm_walk(bool merge) {
  struct mm_struct *mm = NULL;
  uint64_t cr3 = 0, merged = 0;
  unsigned slice = 0;
  while (ksm_enabled && !ksm_give_way && (mm = vmm_pin_next_mm(mm, &cr3))) {
    uint64_t va = 0;
    bool done = false, aged = false;
    while (!done && ksm_enabled && !ksm_give_way) {
      unsigned n = ksm_collect(mm, cr3, &va, merge, &aged, &done);
      if (merge) {
        merged += ksm_merge_batch(mm, cr3, n);
      } else {
        ksm_count_batch(n);
        ksm_global_stats.pages_scanned += n;
      }
      slice += n + 8; /* a batch without pages is work too */
      if (slice >= KSM_SLICE_PAGES) {
        slice = 0;
        ksm_pause();
      }
    }
    if (aged)
      tlb_shootdown_context_for_pcid(cr3, mm->pcid);
    mm_put(mm, cr3); /* only its address is used from here on */
  }
  return merged;
}

uint64_t ksm_scan_pass(void) {
  /* A masked caller cannot wait for remote TLB acknowledgements. */
  if (!ksm_available || !hal_irq_enabled())
    return 0;
  if (__atomic_exchange_n(&ksm_scan_active, 1, __ATOMIC_ACQUIRE) != 0)
    return 0;

  ksm_give_way = false;
  uint64_t merged = 0, distinct = 0, scanned = ksm_global_stats.pages_scanned;
  size_t filter = (1ULL << KSM_FILTER_BITS) / 8;
  ksm_seen = kmalloc_fallback(filter);
  ksm_twice = kmalloc_fallback(filter);
  ksm_nodes = kmalloc_fallback(KSM_MAX_NODES * sizeof(struct ksm_node));
  if (ksm_seen && ksm_twice && ksm_nodes) {
    memset(ksm_seen, 0, filter);
    memset(ksm_twice, 0, filter);
    memset(ksm_buckets, 0, sizeof(ksm_buckets));
    ksm_node_count = 1;
    ksm_walk(false);
    if (!ksm_give_way)
      merged = ksm_walk(true);
    for (uint32_t i = 1; i < ksm_node_count; i++)
      pmm_free_page((void *)ksm_nodes[i].phys_page);
    distinct = ksm_node_count - 1;
    if (!ksm_give_way)
      ksm_global_stats.scan_cycles++;
  }
  kfree(ksm_seen);
  kfree(ksm_twice);
  kfree(ksm_nodes);
  if (!ksm_give_way || merged)
    kprintf("[KSM] merged %llu of %llu unused pages, %llu KB freed; %llu distinct "
          "candidates (total zero=%llu sharing=%llu)\n",
          (unsigned long long)merged,
          (unsigned long long)(ksm_global_stats.pages_scanned - scanned),
          (unsigned long long)merged * 4, (unsigned long long)distinct,
          (unsigned long long)ksm_global_stats.zero_pages_merged,
          (unsigned long long)ksm_global_stats.pages_sharing);
  __atomic_store_n(&ksm_scan_active, 0, __ATOMIC_RELEASE);
  return merged;
}

static void ksm_worker(void) {
  struct thread *self = sched_get_current();
  uint32_t interval = KSM_IDLE_INTERVAL;
  uint64_t cycles = 0;
  for (;;) {
    sched_prepare_sleep(self, lapic_timer_get_ticks() + interval);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;

    if (ksm_enabled && ksm_should_give_way()) {
      interval = KSM_BUSY_RETRY;
      continue;
    }
    /* Few free pages alone mean nothing: the file cache fills them. */
    bool low_memory = zram_under_pressure();
    uint32_t base = low_memory ? KSM_EAGER_INTERVAL : KSM_IDLE_INTERVAL;
    uint32_t max = low_memory ? KSM_MAX_EAGER_INTERVAL : KSM_MAX_IDLE_INTERVAL;
    if (!ksm_enabled) {
      interval = base;
      continue;
    }
    if (!low_memory)
      __atomic_add_fetch(&ksm_global_stats.passes_idle, 1, __ATOMIC_RELAXED);
    uint64_t merged = ksm_scan_pass();
    if (ksm_give_way) {
      interval = KSM_BUSY_RETRY;
      continue;
    }
    /* The first cycle only starts the aging. */
    if (cycles++ == 0 || merged >= KSM_WORTHWHILE)
      interval = base;
    else
      interval = interval * 2 > max ? max : interval * 2;
  }
}

void ksm_init(void) {
  /* Initialization owns the only daemon. Never allocate threads in the
   * timer ISR, which can run before scheduler/KSM initialization. */
  if (ksm_available)
    return;
  /* `ksm=0` on the kernel command line keeps the merger off, so anonymous-
   * memory corruption can be bisected against zram (`zram=0`). */
  {
    extern const char *kernel_boot_cmdline;
    const char *s = kernel_boot_cmdline;
    while (s && (s = strstr(s, "ksm=0"))) {
      bool start = s == kernel_boot_cmdline || s[-1] == ' ';
      bool end = s[5] == '\0' || s[5] == ' ';
      if (start && end) {
        kprintf("%s", ("[KSM] disabled by ksm=0\n"));
        return;
      }
      s += 5;
    }
  }
  ksm_available = true;
  ksm_enabled = true;

  ksm_thread = sched_create_kernel_thread(ksm_worker, NULL, true);
  if (ksm_thread) {
    strcpy(ksm_thread->comm, "ksmd");
    sched_set_priority(ksm_thread, SCHED_PRIORITY_BACKGROUND, 19);
    kprintf("%s", ("[KSM] Kernel Samepage Merging daemon (ksmd) initialized.\n"));
  } else {
    kprintf("%s", ("[KSM] Kernel Samepage Merging initialized (manual scan mode).\n"));
  }
}

void ksm_get_stats(struct ksm_stats *out) {
  if (!out)
    return;
  *out = ksm_global_stats;
  out->running = ksm_enabled;
}

void ksm_set_running(bool run) {
  ksm_enabled = run;
  if (run)
    ksm_scan_pass();
}

bool ksm_is_running(void) {
  return ksm_enabled;
}
