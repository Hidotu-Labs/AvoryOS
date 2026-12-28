#include "vmm_fault_internal.h"

void pf_shmem_put(vfs_node_t **node) { if (*node) vfs_close(*node); }

/* Page faults enter through an interrupt gate, so IF is normally clear even
 * for user tasks. File-cache fills and imported driver faults may read, wait,
 * or yield; let IPIs and timer/device IRQs run around those calls, but never
 * open interrupts from a nested hard-IRQ fault. */
bool pf_enable_irqs_for_wait(void) {
  bool were_enabled = hal_irq_enabled();
  if (!were_enabled) {
    extern int linuxkpi_irq_depth(void) __attribute__((weak));
    if (!linuxkpi_irq_depth || linuxkpi_irq_depth() == 0)
      hal_irq_enable();
  }
  return were_enabled;
}

/* After fork(), the pages of the parent stay copy-on-write even when the child
 * is gone. When a write finds that nobody shares its page any more, the pages
 * next to it are usually in the same state: make those writable too, instead
 * of taking a fault for each. Nothing is copied, and no flush is needed for
 * more rights on the same frame. Only within one 64 KB block, so that an
 * isolated write stays cheap. Caller holds mm->lock and the page-table lock. */
#define COW_AROUND 16
static bool cow_unshared(uint64_t entry) {
  uint64_t frame = entry & PAGE_MASK;
  return (entry & (PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW |
                   PAGE_FLAG_RW | PAGE_FLAG_REFAULT)) ==
             (PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW) &&
         frame != pmm_get_zero_page_phys() && pmm_is_managed(frame) &&
         pmm_get_ref((void *)frame) == 1;
}

void cow_unshare_around(struct mm_struct *mm, uint64_t *pt,
                               uint64_t virt) {
  /* A neighbour may be a new frame that waits for its flush; it looks the
   * same, and nobody may write to it yet. */
  if (__atomic_load_n(&mm->cow_pages, __ATOMIC_ACQUIRE))
    return;
  size_t at = (virt >> 12) & 511;
  size_t first = at & ~(size_t)(COW_AROUND - 1), end = first + COW_AROUND;
  if (!(at + 1 < end && cow_unshared(pt[at + 1])) &&
      !(at > first && cow_unshared(pt[at - 1])))
    return;
  struct vma *v = vma_find(&mm->vmas, virt);
  if (!v || (v->flags & 3) != MAP_PRIVATE || !(v->flags & MAP_ANONYMOUS) ||
      !(v->prot & PROT_WRITE) || v->linux_vma || v->file_node)
    return;
  uint64_t table = virt & ~0x1FFFFFULL;
  if (table + first * PAGE_SIZE < v->start)
    first = (v->start - table) / PAGE_SIZE;
  if (table + end * PAGE_SIZE > v->end)
    end = (v->end - table) / PAGE_SIZE;
  for (size_t i = at + 1; i < end && cow_unshared(pt[i]); i++)
    pt[i] = (pt[i] & ~PAGE_FLAG_COW) | PAGE_FLAG_RW;
  for (size_t i = at; i > first && cow_unshared(pt[i - 1]); i--)
    pt[i - 1] = (pt[i - 1] & ~PAGE_FLAG_COW) | PAGE_FLAG_RW;
}

uint64_t dp_build_flags(uint64_t prot) {
  if (prot == PROT_NONE)
    return 0;

  /* Preset the accessed bit: otherwise the CPU sets it with a slow locked
   * update on the first touch of every page. */
  uint64_t flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_A;
  if (prot & PROT_WRITE)
    flags |= PAGE_FLAG_RW;
  if (!(prot & PROT_EXEC))
    flags |= PAGE_FLAG_NX;
  return flags;
}

static inline void *vmm_anon_page(void) {
  void *frame = pmm_alloc_page();
  if (frame)
    pmm_mark_anon(frame, 1);
  return frame;
}

/* ---- Demand-fault low watermark ------------------------------------------
 *
 * Reclaim used to start only after a fault allocation had already failed,
 * so a burst could drive the buddy allocator to exactly zero and the fault
 * that arrived with nothing free killed a process even though megabytes of
 * clean cache were still droppable (2026-10-16 capture: two [VMM] OOM
 * demand-page kills with free_pages=0 and free_pages=40).  When free pages
 * dip below this watermark the next user fault drops clean cache first, so
 * the allocator keeps a small reclaimable headroom while a Firefox/KDE
 * burst runs instead of first hitting zero.
 *
 * Rate-limited: one reclaim pass every 250 ms is plenty to track a
 * demand-fault burst. Parked PCP
 * and zero-pool frames are returned unconditionally - cache reclaim cannot
 * see them, and merging them restores the high-order blocks that a TTM or
 * huge-page allocation needs. */
#define VMM_FAULT_WATERMARK_PAGES 2048u /* 8 MB */
#define VMM_FAULT_RECLAIM_INTERVAL_MS 250u
#define VMM_FAULT_RECLAIM_MAX_PAGES 4096u

static volatile uint64_t vmm_fault_reclaim_next_ms;

/* A sequential writer otherwise enters the fault gate for every 4 KiB.
 * After consecutive write faults, grow from 64 KiB to at most 256 KiB of
 * ordinary pages. Small/sparse regions and stacks keep demand allocation; reads
 * still use the shared zero page. This is not a huge-page policy change. */
bool vmm_anon_write_cluster(struct thread *current, uint64_t cr3,
                                    uint64_t page, uint64_t start,
                                    uint64_t end, uint64_t prot,
                                    uint64_t mapping_flags) {
  bool sequential = current->anon_write_next == page &&
                    current->anon_write_start == start;
  unsigned previous = current->anon_write_cluster_pages;
  current->anon_write_cluster_pages = 0;
  current->anon_write_next = page + PAGE_SIZE;
  current->anon_write_start = start;
  if (!sequential || end <= start || end - start < 1024 * 1024 ||
      page < start || page >= end || !(prot & PROT_WRITE) ||
      (mapping_flags & (MAP_PRIVATE | MAP_ANONYMOUS)) !=
          (MAP_PRIVATE | MAP_ANONYMOUS) ||
      (mapping_flags & (MAP_SHARED | MAP_STACK | MAP_GROWSDOWN | MAP_SYSV_SHM |
                        MAP_LOCKED)) ||
      current->mm->mlockall_future ||
      !vmm_zero_pool_usable(MPOL_DEFAULT))
    return false;

  unsigned limit = previous >= 8 ? 16 : 8;
  uint64_t remaining = (end - page) / PAGE_SIZE;
  unsigned count = remaining > limit ? limit : (unsigned)remaining;
  if (count < 2) return false;
  if (pmm_get_free_pages() < VMM_FAULT_WATERMARK_PAGES + count)
    return false;
  void *frames[64] = {0};
  unsigned allocated = 0;
  unsigned unzeroed = count;
  bool try_zero_pool = true;
  for (; allocated < count; allocated++) {
    if (try_zero_pool) frames[allocated] = vmm_anon_zeroed_page();
    if (!frames[allocated]) {
      // Once empty, leave the idle refill to replenish the pool. Repeated
      // misses in the same batch only repeat locking and counter updates.
      if (try_zero_pool) unzeroed = allocated;
      try_zero_pool = false;
      frames[allocated] = vmm_anon_page();
      if (!frames[allocated]) break;
    }
  }
  if (!allocated) return false;
  if (unzeroed < allocated) {
    void *pages[64];
    for (unsigned i = unzeroed; i < allocated; i++)
      pages[i - unzeroed] = PHYS_TO_VIRT((uint64_t)frames[i]);
    /* One guarded vector batch instead of a separate zero operation for
     * every frame. Publish only after the batch's store fence completes. */
    if (cpu_has_avx2() || cpu_has_avx512()) {
      kernel_fpu_begin();
      page_zero_batch(pages, allocated - unzeroed);
      kernel_fpu_end();
    } else {
      page_zero_nt_batch(pages, allocated - unzeroed);
    }
  }

  bool handled = false;
  spinlock_acquire(&current->mm->lock);
  struct vma *v = vma_find(&current->mm->vmas, page);
  bool valid = v && v->start == start && v->end == end &&
               v->prot == prot && v->flags == mapping_flags &&
               !v->file_node && !v->linux_vma &&
               v->numa_policy == MPOL_DEFAULT &&
               !current->mm->mlockall_future &&
               vmm_zero_pool_usable(v->numa_policy);
  if (valid) {
    /* Writable and about to be written: preset the dirty bit as well. */
    uint64_t flags = dp_build_flags(v->prot) | PAGE_FLAG_D;
    vmm_lock_acquire_for((uint64_t *)cr3, page);
    handled = vmm_map_fresh_pages_locked((uint64_t *)cr3, page, frames,
                                         allocated, flags);
    vmm_lock_release();
  }
  spinlock_release(&current->mm->lock);
  for (unsigned i = 0; i < allocated; i++)
    if (frames[i]) pmm_free_page(frames[i]);
  if (!valid) {
    current->anon_write_next = 0;
    return true; // retry the fault against the replacement VMA
  }
  if (handled) {
    current->anon_write_next = page + (uint64_t)allocated * PAGE_SIZE;
    current->anon_write_cluster_pages = allocated;
  }
  return handled;
}

void vmm_fault_watermark_reclaim(void) {
  uint64_t now = lapic_timer_get_ms();
  uint64_t next = __atomic_load_n(&vmm_fault_reclaim_next_ms, __ATOMIC_RELAXED);

  if (now < next)
    return;
  if (!__atomic_compare_exchange_n(&vmm_fault_reclaim_next_ms, &next,
                                   now + VMM_FAULT_RECLAIM_INTERVAL_MS, false,
                                   __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    return;

  size_t free_pages = pmm_get_free_pages();
  if (free_pages >= VMM_FAULT_WATERMARK_PAGES)
    return;

  size_t target = VMM_FAULT_WATERMARK_PAGES - free_pages;
  if (target > VMM_FAULT_RECLAIM_MAX_PAGES)
    target = VMM_FAULT_RECLAIM_MAX_PAGES;
  pmm_pcp_drain_all();
  if (thread_stack_cache_reclaim)
    thread_stack_cache_reclaim(8);
  if (ext2_buffer_cache_shrink)
    ext2_buffer_cache_shrink(16);
  if (pty_shrink_unused_buffers)
    pty_shrink_unused_buffers();
  mm_file_cache_reclaim(target);
}
