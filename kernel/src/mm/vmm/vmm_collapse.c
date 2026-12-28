#include "vmm_internal.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/mempolicy.h>
#include <ascension/mm/page_ops.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/zram.h>
#include <ascension/sched/sched.h>

/* Turning filled 4 KB pages into 2 MB pages.
 *
 * Windows games under Wine get their memory in steps of 1 to 16 MB. The first
 * touch of a 2 MB region then comes while the mapping is still small, and the
 * region has 4 KB pages from then on. In a process that uses a lot of memory,
 * a write fault in a region that is nearly full copies the region into a 2 MB
 * page. Such faults also look at the regions filled earlier, a few at a time.
 *
 * The contents are read the way swap and page merging do it: write-protect
 * and pin the pages, flush, copy, then check that nothing changed. A write
 * fault in between copies its page because of the pin, which the check sees. */
#define COLLAPSE_BYTES (2ULL << 20)
#define COLLAPSE_PAGES 512u
#define COLLAPSE_FILLED 384u       /* so at most a quarter is wasted */
#define COLLAPSE_RESIDENT (256ULL << 20)
#define COLLAPSE_SIZE_FAULTS 1024u /* how often the process is measured */
#define COLLAPSE_SCAN_FAULTS 32u   /* how often older regions are looked at */
#define COLLAPSE_SCAN_REGIONS 16u
#define COLLAPSE_RETRY_FAULTS 32u

static uint64_t collapsed_regions;

uint64_t vmm_collapsed_regions(void) {
  return __atomic_load_n(&collapsed_regions, __ATOMIC_RELAXED);
}

static bool vma_covers(const struct mm_struct *mm, const struct vma *v,
                       uint64_t base) {
  return v && !mm->mlockall_future && base >= v->start &&
         base + COLLAPSE_BYTES <= v->end && (v->flags & 3) == MAP_PRIVATE &&
         (v->flags & MAP_ANONYMOUS) &&
         !(v->flags & (MAP_NOHUGEPAGE | MAP_STACK | MAP_GROWSDOWN |
                       MAP_SYSV_SHM | MAP_LOCKED)) &&
         (v->prot & PROT_WRITE) && !v->file_node && !v->linux_vma &&
         v->numa_policy == MPOL_DEFAULT;
}

/* The entry that points at the page table of base, or NULL. */
static uint64_t *table_entry(uint64_t cr3, uint64_t base) {
  uint64_t *table = PHYS_TO_VIRT(cr3 & PAGE_MASK);
  for (int shift = 39; shift > 21; shift -= 9) {
    uint64_t entry = table[(base >> shift) & 511];
    if (!(entry & PAGE_FLAG_PRESENT) || (entry & PAGE_FLAG_PS))
      return NULL;
    table = PHYS_TO_VIRT(entry & PAGE_MASK);
  }
  uint64_t *pde = &table[(base >> 21) & 511];
  return (*pde & PAGE_FLAG_PRESENT) && !(*pde & PAGE_FLAG_PS) ? pde : NULL;
}

/* Cheap look at 8 of the 512 pages: mostly there, and used lately. */
static bool looks_filled(uint64_t cr3, uint64_t base) {
  uint64_t *pde = table_entry(cr3, base);
  if (!pde)
    return false;
  const uint64_t *pt = PHYS_TO_VIRT(*pde & PAGE_MASK);
  uint64_t zero = pmm_get_zero_page_phys();
  unsigned filled = 0, used = 0;
  for (unsigned i = 32; i < COLLAPSE_PAGES; i += 64) {
    uint64_t entry = pt[i];
    if (!(entry & PAGE_FLAG_PRESENT) || (entry & PAGE_MASK) == zero)
      continue;
    filled++;
    used += (entry & PAGE_FLAG_A) != 0;
  }
  return filled >= 6 && used >= 4;
}

/* Bits that all pages of a 2 MB page have in common. */
#define ATTR_MASK                                                              \
  (~(PAGE_MASK | PAGE_FLAG_A | PAGE_FLAG_D | PAGE_FLAG_RW | PAGE_FLAG_COW))

/* True when every page can move. Pages of forks, merged pages, driver pins,
 * locked pages and swap entries say no. */
static bool can_freeze(const uint64_t *pt, uint64_t *attr) {
  uint64_t zero = pmm_get_zero_page_phys();
  unsigned filled = 0;
  for (unsigned i = 0; i < COLLAPSE_PAGES; i++) {
    uint64_t entry = pt[i], frame = entry & PAGE_MASK;
    if (!entry || ((entry & PAGE_FLAG_PRESENT) && frame == zero))
      continue;
    if (!(entry & PAGE_FLAG_PRESENT) || !(entry & PAGE_FLAG_USER) ||
        !(entry & (PAGE_FLAG_RW | PAGE_FLAG_COW)) ||
        (entry & (PAGE_FLAG_MLOCKED | PAGE_FLAG_REFAULT | PAGE_FLAG_PAT |
                  PAGE_FLAG_PWT | PAGE_FLAG_PCD)) ||
        vmm_is_vdso_frame(frame) || !pmm_is_managed(frame) ||
        pmm_get_ref((void *)frame) != 1)
      return false;
    if (filled++ && (entry & ATTR_MASK) != *attr)
      return false;
    *attr = entry & ATTR_MASK;
  }
  return filled >= COLLAPSE_FILLED;
}

/* The frame of an entry that was pinned, or 0. */
static uint64_t pinned_frame(uint64_t entry) {
  uint64_t frame = entry & PAGE_MASK;
  return entry && frame != pmm_get_zero_page_phys() ? frame : 0;
}

#define USED_BITS (PAGE_FLAG_A | PAGE_FLAG_D)

/* Call from a thread of mm, without locks and with interrupts on. */
static bool collapse_region(struct mm_struct *mm, uint64_t cr3, uint64_t base) {
  uint64_t *old = kmalloc(COLLAPSE_PAGES * sizeof(*old));
  if (!old)
    return false;
  void *huge = pmm_alloc_huge_page();
  if (!huge) {
    kfree(old);
    return false;
  }

  uint64_t attr = 0;
  spinlock_acquire(&mm->lock);
  vmm_lock_acquire_for((uint64_t *)cr3, base);
  uint64_t *pde = table_entry(cr3, base);
  uint64_t *pt = pde ? PHYS_TO_VIRT(*pde & PAGE_MASK) : NULL;
  bool ok = pt && vma_covers(mm, vma_find(&mm->vmas, base), base) &&
            can_freeze(pt, &attr);
  if (ok) {
    for (unsigned i = 0; i < COLLAPSE_PAGES; i++) {
      if (pt[i] & PAGE_FLAG_RW)
        pt[i] = (pt[i] & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
      old[i] = pt[i] & ~USED_BITS;
      if (pinned_frame(old[i]))
        pmm_incref((void *)pinned_frame(old[i]));
    }
    /* Until the flush other CPUs still write to these frames, so no write
     * fault may copy one yet. */
    __atomic_add_fetch(&mm->cow_flushes, 1, __ATOMIC_ACQ_REL);
  }
  vmm_lock_release();
  spinlock_release(&mm->lock);
  if (!ok) {
    pmm_free_pages(huge, COLLAPSE_PAGES);
    kfree(old);
    return false;
  }
  tlb_shootdown_context_for_pcid(cr3, mm->pcid);
  __atomic_sub_fetch(&mm->cow_flushes, 1, __ATOMIC_RELEASE);

  for (unsigned i = 0; i < COLLAPSE_PAGES; i++) {
    void *dst = PHYS_TO_VIRT((uint64_t)huge + i * PAGE_SIZE);
    if (pinned_frame(old[i]))
      page_copy(dst, PHYS_TO_VIRT(pinned_frame(old[i])));
    else
      page_zero(dst);
  }
  pmm_mark_anon(huge, COLLAPSE_PAGES);

  uint64_t table = 0;
  spinlock_acquire(&mm->lock);
  vmm_lock_acquire_for((uint64_t *)cr3, base);
  pde = table_entry(cr3, base);
  pt = pde ? PHYS_TO_VIRT(*pde & PAGE_MASK) : NULL;
  ok = pt && vma_covers(mm, vma_find(&mm->vmas, base), base);
  for (unsigned i = 0; ok && i < COLLAPSE_PAGES; i++) {
    uint64_t frame = pinned_frame(old[i]);
    ok = (pt[i] & ~USED_BITS) == old[i] &&
         (!frame || pmm_get_ref((void *)frame) == 2);
  }
  if (ok) {
    table = *pde & PAGE_MASK;
    /* Read-only until every CPU has left the old frames: one that still reads
     * those must not miss a write to the new ones. */
    __atomic_store_n(pde,
                     (uint64_t)huge | attr | PAGE_FLAG_PS | PAGE_FLAG_COW |
                         PAGE_FLAG_A | PAGE_FLAG_D,
                     __ATOMIC_RELEASE);
    __atomic_add_fetch(&mm->cow_flushes, 1, __ATOMIC_ACQ_REL);
  }
  vmm_lock_release();
  spinlock_release(&mm->lock);

  if (ok) {
    tlb_shootdown_context_for_pcid(cr3, mm->pcid);
    __atomic_sub_fetch(&mm->cow_flushes, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&collapsed_regions, 1, __ATOMIC_RELAXED);
    pmm_free_page((void *)table);
  } else {
    pmm_free_pages(huge, COLLAPSE_PAGES);
  }
  for (unsigned i = 0; i < COLLAPSE_PAGES; i++) {
    void *frame = (void *)pinned_frame(old[i]);
    if (!frame)
      continue;
    pmm_free_page(frame); /* the pin */
    if (ok)
      pmm_free_page(frame); /* the former mapping's */
  }
  kfree(old);
  return ok;
}

/* The next older region worth converting, or 0. Looks at a few per call. */
static uint64_t next_filled_region(struct mm_struct *mm, uint64_t cr3) {
  uint64_t found = 0;
  spinlock_acquire(&mm->lock);
  uint64_t base = mm->collapse_cursor;
  for (unsigned n = 0; n < COLLAPSE_SCAN_REGIONS && !found; n++) {
    struct vma *v = vmm_vma_after(mm->vmas.root, base);
    if (!v) {
      base = 0;
      break;
    }
    if (base < v->start)
      base = (v->start + COLLAPSE_BYTES - 1) & ~(COLLAPSE_BYTES - 1);
    if (!vma_covers(mm, v, base)) {
      /* Nothing more in this mapping. The next can start in the same region. */
      base = (v->end + COLLAPSE_BYTES - 1) & ~(COLLAPSE_BYTES - 1);
      continue;
    }
    vmm_lock_acquire_for((uint64_t *)cr3, base);
    if (looks_filled(cr3, base))
      found = base;
    vmm_lock_release();
    base += COLLAPSE_BYTES;
  }
  mm->collapse_cursor = base;
  spinlock_release(&mm->lock);
  return found;
}

bool vmm_collapse_on_fault(struct mm_struct *mm, uint64_t cr3, uint64_t addr) {
  uint32_t fault =
      __atomic_add_fetch(&mm->collapse_faults, 1, __ATOMIC_RELAXED);
  if (!__atomic_load_n(&mm->collapse_large, __ATOMIC_RELAXED)) {
    if (fault % COLLAPSE_SIZE_FAULTS)
      return false;
    /* The lock keeps the page tables from being freed during the walk. */
    spinlock_acquire(&mm->lock);
    bool large = vmm_user_resident_bytes(cr3, NULL) >= COLLAPSE_RESIDENT;
    spinlock_release(&mm->lock);
    if (!large)
      return false;
    __atomic_store_n(&mm->collapse_large, true, __ATOMIC_RELAXED);
  }
  if (vmm_thp_mode() == THP_MODE_NEVER || !vmm_thp_memory_plentiful() ||
      zram_under_pressure())
    return false;

  uint64_t base = addr & ~(COLLAPSE_BYTES - 1);
  if (fault % COLLAPSE_SCAN_FAULTS == 0) {
    uint64_t older = next_filled_region(mm, cr3);
    if (older && collapse_region(mm, cr3, older) && older == base)
      return true;
  }

  uint32_t retry = __atomic_load_n(&mm->collapse_retry, __ATOMIC_RELAXED);
  if ((int32_t)(fault - retry) < 0)
    return false;
  spinlock_acquire(&mm->lock);
  bool wanted = vma_covers(mm, vma_find(&mm->vmas, addr), base);
  if (wanted) {
    vmm_lock_acquire_for((uint64_t *)cr3, base);
    wanted = looks_filled(cr3, base);
    vmm_lock_release();
  }
  spinlock_release(&mm->lock);
  if (!wanted)
    return false;
  if (collapse_region(mm, cr3, base))
    return true;
  __atomic_store_n(&mm->collapse_retry, fault + COLLAPSE_RETRY_FAULTS,
                   __ATOMIC_RELAXED);
  return false;
}
