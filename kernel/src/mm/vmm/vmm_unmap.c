#include "vmm_map_internal.h"
#define VMM_GATHER_TABLES 3 /* tables one emptied range can release */
#define VMM_GATHER_RUN_MAX 4095

static void vmm_free_empty_tables_to(uint64_t *pml4, uint64_t virtual_addr,
                                     struct vmm_gather *g);

/* True when the virtual range [base, base + size) contains the LAPIC MMIO
 * page as seen through the HHDM.  Used to flag any page-table operation that
 * can affect the mapping the interrupt path depends on. */
static bool vmm_dbg_range_has_lapic(uint64_t base, uint64_t size) {
  uint64_t lapic_va = lapic_get_va();
  return lapic_va != 0 && lapic_va >= base && lapic_va - base < size;
}

static void vmm_defer_table_free(void *phys) {
  int slot = vmm_pending_slot();
  if (slot < 0) {
    pmm_free_page(phys); /* early boot: nothing else can be walking tables */
    return;
  }
  hal_irq_state_t flags = hal_irq_save();
  uint32_t n = vmm_pending_table_count[slot];
  if (n < VMM_PENDING_TABLES) {
    vmm_pending_tables[slot][n] = phys;
    vmm_pending_table_count[slot] = n + 1;
    hal_irq_restore(flags);
    return;
  }
  hal_irq_restore(flags);
  pmm_free_page(phys); /* list full: fall back to freeing where it has always */
}                      /* been freed, rather than losing the request        */

static void vmm_gather_add(struct vmm_gather *g, uint64_t phys,
                           uint64_t pages) {
  if (g->count) {
    uint64_t *last = &g->runs[g->count - 1];
    uint64_t base = *last & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t have = *last & (PAGE_SIZE - 1);
    if (have + pages <= VMM_GATHER_RUN_MAX) {
      if (phys == base + have * PAGE_SIZE) {
        *last += pages;
        return;
      }
      if (phys + pages * PAGE_SIZE == base) {
        *last = phys | (have + pages);
        return;
      }
    }
  }
  g->runs[g->count++] = phys | pages;
}

static inline bool vmm_gather_has_room(const struct vmm_gather *g) {
  return g->count < VMM_GATHER_RUNS - VMM_GATHER_TABLES;
}

bool vmm_gather_needs_flush(const struct vmm_gather *g) {
  return !vmm_gather_has_room(g);
}

/* No lock may be held and interrupts must be on: this waits for other CPUs. */
void vmm_gather_flush(struct vmm_gather *g) {
  if (g->flush)
    tlb_shootdown_context_for((uint64_t)g->pml4);
  g->flush = 0;
  for (uint64_t i = 0; i < g->count; i++)
    pmm_free_range(g->runs[i] & ~(uint64_t)(PAGE_SIZE - 1),
                   g->runs[i] & (PAGE_SIZE - 1));
  g->count = 0;
}

void vmm_gather_end(struct vmm_gather *g) {
  vmm_gather_flush(g);
  pmm_free_page((void *)((uint64_t)g - pmm_get_hhdm_offset()));
}

/* An emptied page table waits for the TLB flush in the caller's gather, or in
 * the per-CPU deferred lists when there is none. */
static void vmm_release_table(struct vmm_gather *g, uint64_t *pml4,
                              uint64_t virtual_addr, uint64_t table_phys) {
  if (g) {
    g->flush = 1;
    vmm_gather_add(g, table_phys, 1);
    return;
  }
  tlb_flush_deferred(virtual_addr, (uint64_t)pml4);
  vmm_defer_table_free((void *)table_phys);
}

void vmm_free_empty_tables(uint64_t *pml4, uint64_t virtual_addr) {
  vmm_free_empty_tables_to(pml4, virtual_addr, NULL);
}

static void vmm_free_empty_tables_to(uint64_t *pml4, uint64_t virtual_addr,
                                     struct vmm_gather *g) {
  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;

  /* Kernel-half tables are shared between the kernel PML4 and every process
   * PML4 (both clone paths shallow-copy entries 256..511).  Freeing one
   * through a process PML4 hands a live table page to the PMM while the
   * kernel (and every other process) still points at it.  Flag it loudly. */
  if (pml4_index >= 256 &&
      (uint64_t)(uintptr_t)pml4 !=
          (uint64_t)(uintptr_t)vmm_get_kernel_pml4()) {
    vmm_dbg_out("[VMMDBG] WARNING: vmm_free_empty_tables on kernel-half "
                "address from a non-kernel PML4 va=");
    vmm_dbg_hex(virtual_addr);
    vmm_dbg_out(" cr3=");
    vmm_dbg_hex((uint64_t)(uintptr_t)pml4);
    vmm_dbg_out(" kernel=");
    vmm_dbg_hex((uint64_t)(uintptr_t)vmm_get_kernel_pml4());
    vmm_dbg_out("\n");
    /* The kernel half is shared by every process. Do not walk into or free
     * its page tables through a process PML4; doing so can invalidate the
     * LAPIC HHDM mapping used to acknowledge interrupts. */
    return;
  }

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  if (!(pml4_virt[pml4_index] & PAGE_FLAG_PRESENT))
    return;

  uint64_t  pdpt_phys = pml4_virt[pml4_index] & PAGE_MASK;
  uint64_t *pdpt_virt = (uint64_t *)PHYS_TO_VIRT(pdpt_phys);
  if (!(pdpt_virt[pdpt_index] & PAGE_FLAG_PRESENT) ||
      (pdpt_virt[pdpt_index] & PAGE_FLAG_PS))
    return;

  uint64_t  pd_phys = pdpt_virt[pdpt_index] & PAGE_MASK;
  uint64_t *pd_virt = (uint64_t *)PHYS_TO_VIRT(pd_phys);
  if (!(pd_virt[pd_index] & PAGE_FLAG_PRESENT) ||
      (pd_virt[pd_index] & PAGE_FLAG_PS))
    return;

  uint64_t  pt_phys = pd_virt[pd_index] & PAGE_MASK;
  uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT(pt_phys);

  bool pt_empty = true;
  for (int i = 0; i < 512; i++) {
    if ((pt_virt[i] & PAGE_FLAG_PRESENT) || zram_pte_slot(pt_virt[i])) {
      pt_empty = false;
      break;
    }
  }

  if (pt_empty) {
    pd_virt[pd_index] = 0;
    if (vmm_dbg_range_has_lapic(virtual_addr, 2ULL << 20)) {
      vmm_dbg_out("[VMMDBG] free PT: cleared PDE covering LAPIC va=");
      vmm_dbg_hex(virtual_addr);
      vmm_dbg_out(" pt_phys=");
      vmm_dbg_hex(pt_phys);
      vmm_dbg_out(" cr3=");
      vmm_dbg_hex((uint64_t)pml4);
      vmm_dbg_out("\n");
    }
    vmm_release_table(g, pml4, virtual_addr, pt_phys);

    bool pd_empty = true;
    for (int i = 0; i < 512; i++) {
      if (pd_virt[i] & PAGE_FLAG_PRESENT) {
        pd_empty = false;
        break;
      }
    }

    if (pd_empty) {
      pdpt_virt[pdpt_index] = 0;
      if (vmm_dbg_range_has_lapic(virtual_addr, 1ULL << 30)) {
        vmm_dbg_out("[VMMDBG] free PD: cleared PDPTE covering LAPIC va=");
        vmm_dbg_hex(virtual_addr);
        vmm_dbg_out(" pd_phys=");
        vmm_dbg_hex(pd_phys);
        vmm_dbg_out(" cr3=");
        vmm_dbg_hex((uint64_t)pml4);
        vmm_dbg_out("\n");
      }
      vmm_release_table(g, pml4, virtual_addr, pd_phys);

      bool pdpt_empty = true;
      for (int i = 0; i < 512; i++) {
        if (pdpt_virt[i] & PAGE_FLAG_PRESENT) {
          pdpt_empty = false;
          break;
        }
      }

      /* Process roots shallow-copy kernel PML4 entries. The shared PDPT
       * must retain its identity even when empty: clearing the kernel's
       * entry neither clears those copies nor updates them on the next
       * mapping. Recycling it leaves live roots pointing at unrelated RAM.
       * In particular, VMAP's pre-populated entries must survive vunmap. */
      if (pdpt_empty && pml4_index < 256) {
        pml4_virt[pml4_index] = 0;
        if (vmm_dbg_range_has_lapic(virtual_addr, 512ULL << 30)) {
          vmm_dbg_out("[VMMDBG] free PDPT: cleared PML4E covering LAPIC va=");
          vmm_dbg_hex(virtual_addr);
          vmm_dbg_out(" pdpt_phys=");
          vmm_dbg_hex(pdpt_phys);
          vmm_dbg_out(" cr3=");
          vmm_dbg_hex((uint64_t)pml4);
          vmm_dbg_out("\n");
        }
        vmm_release_table(g, pml4, virtual_addr, pdpt_phys);
      }
    }
  }
}

void vmm_unmap_page(uint64_t *pml4, uint64_t virtual_addr) {
  vmm_lock_acquire_for(pml4, virtual_addr);

  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;

  /* Kernel-half mappings are shared. A process PML4 contains copies of the
   * kernel root entries, so unmapping through it can clear a shared leaf or
   * release a shared page-table page and make later IRQ handling fault. */
  if (pml4_index >= 256 &&
      (uint64_t)(uintptr_t)pml4 !=
          (uint64_t)(uintptr_t)vmm_get_kernel_pml4()) {
    vmm_dbg_out("[VMMDBG] BLOCKED kernel-half unmap through process PML4 va=");
    vmm_dbg_hex(virtual_addr);
    vmm_dbg_out(" cr3=");
    vmm_dbg_hex((uint64_t)(uintptr_t)pml4);
    vmm_dbg_out(" kernel=");
    vmm_dbg_hex((uint64_t)(uintptr_t)vmm_get_kernel_pml4());
    vmm_dbg_out("\n");
    goto unlock;
  }

  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;
  size_t pt_index   = (virtual_addr >> 12) & 0x1FF;

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);

  if (!(pml4_virt[pml4_index] & PAGE_FLAG_PRESENT))
    goto unlock;
  uint64_t *pdpt_virt =
      (uint64_t *)PHYS_TO_VIRT(pml4_virt[pml4_index] & PAGE_MASK);

  uint64_t pdpt_entry = pdpt_virt[pdpt_index];
  if (!(pdpt_entry & PAGE_FLAG_PRESENT))
    goto unlock;
  if (pdpt_entry & PAGE_FLAG_PS)
    goto unlock; // 1 GB page — not supported at 4 KB granularity

  uint64_t *pd_virt = (uint64_t *)PHYS_TO_VIRT(pdpt_entry & PAGE_MASK);
  uint64_t  pd_entry = pd_virt[pd_index];
  if (!(pd_entry & PAGE_FLAG_PRESENT))
    goto unlock;

  if (pd_entry & PAGE_FLAG_PS) {
    // 2 MB huge page — clear the PDE and free all 512 constituent frames.
    // We must release vmm_lock before calling into the PMM to avoid a
    // lock-order inversion (pmm_free_pages acquires b_zone.lock).
    uint64_t huge_phys = pd_entry & 0xFFFFFFFE00000ULL;
    pd_virt[pd_index] = 0;
    tlb_flush_deferred(virtual_addr & ~0x1FFFFFULL, (uint64_t)pml4);
    vmm_lock_release();
    /* The vmm lock release may have been reached with interrupts masked, in
     * which case it performed the local invalidation but left remote TLB
     * acknowledgements queued.  Do not recycle any of the 512 frames until
     * those CPUs have stopped using the huge translation. */
    if (tlb_flush_deferred_drain())
      pmm_free_pages((void *)huge_phys, 512);
    else
      vmm_defer_frame_free((void *)huge_phys, 512);
    return;
  }

  uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT(pd_entry & PAGE_MASK);
  /* Unmapping a hole cannot leave a stale translation behind.  Besides being
   * redundant work, queuing a remote shootdown for every absent page in a
   * sparse munmap range can interrupt every CPU sharing this address space. */
  uint32_t swap_slot = zram_pte_slot(pt_virt[pt_index]);
  if (!(pt_virt[pt_index] & PAGE_FLAG_PRESENT) && !swap_slot)
    goto unlock;
  uint64_t cleared_pte = pt_virt[pt_index];
  pt_virt[pt_index] = 0;
  if (swap_slot) zram_slot_put(swap_slot);
  else if (cleared_pte & PAGE_FLAG_PRESENT)
    devframe_pte_remove(virtual_addr, cleared_pte & PAGE_MASK);
  tlb_flush_deferred(virtual_addr, (uint64_t)pml4);

  if (pml4_index < 256 ||
      (pml4_index >= 256 && virtual_addr < KERNEL_HEAP_BASE)) {
    vmm_free_empty_tables(pml4, virtual_addr);
  }

unlock:
  vmm_lock_release();
}

/* Clear [va, end) one page table at a time, with one TLB flush for each. The
 * frames stay with their owner: nothing here takes or drops a reference. The
 * translations are gone on every CPU on return, as with vmm_unmap_page().
 * A 2 MB page in a user range takes the vmm_unmap_page() path. */
static void unmap_range_keep_frames(uint64_t *pml4, uint64_t va, uint64_t end) {
  bool user = va <= USER_SPACE_LIMIT;

  while (va < end) {
    uint64_t chunk_end = (va & ~0x1FFFFFULL) + 0x200000ULL;
    if (chunk_end > end || chunk_end <= va)
      chunk_end = end;

    vmm_lock_acquire_for(pml4, va);
    size_t pml4_index = (va >> 39) & 0x1FF;
    size_t pdpt_index = (va >> 30) & 0x1FF;
    size_t pd_index   = (va >> 21) & 0x1FF;
    uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
    uint64_t *pt_virt = NULL;
    bool huge = false;
    if (pml4_virt[pml4_index] & PAGE_FLAG_PRESENT) {
      uint64_t *pdpt_virt =
          (uint64_t *)PHYS_TO_VIRT(pml4_virt[pml4_index] & PAGE_MASK);
      uint64_t pdpt_entry = pdpt_virt[pdpt_index];
      if ((pdpt_entry & PAGE_FLAG_PRESENT) && !(pdpt_entry & PAGE_FLAG_PS)) {
        uint64_t *pd_virt = (uint64_t *)PHYS_TO_VIRT(pdpt_entry & PAGE_MASK);
        uint64_t pd_entry = pd_virt[pd_index];
        if (pd_entry & PAGE_FLAG_PRESENT) {
          if (pd_entry & PAGE_FLAG_PS)
            huge = true;
          else
            pt_virt = (uint64_t *)PHYS_TO_VIRT(pd_entry & PAGE_MASK);
        }
      }
    }

    if (pt_virt) {
      size_t unmapped = 0;
      uint64_t first_va = 0;
      for (uint64_t cur = va; cur < chunk_end; cur += PAGE_SIZE) {
        size_t pt_index = (cur >> 12) & 0x1FF;
        uint64_t cleared = pt_virt[pt_index];
        uint32_t swap_slot = user ? zram_pte_slot(cleared) : 0;
        if (!(cleared & PAGE_FLAG_PRESENT) && !swap_slot)
          continue;
        pt_virt[pt_index] = 0;
        if (swap_slot)
          zram_slot_put(swap_slot);
        else
          devframe_pte_remove(cur, cleared & PAGE_MASK);
        if (!unmapped++)
          first_va = cur;
      }
      if (unmapped == 1)
        tlb_flush_deferred(first_va, (uint64_t)pml4);
      else if (unmapped && user)
        tlb_flush_deferred_context((uint64_t)pml4);
      else if (unmapped)
        tlb_flush_deferred_all();
      if (unmapped && (pml4_index < 256 || first_va < KERNEL_HEAP_BASE))
        vmm_free_empty_tables(pml4, first_va);
    }
    vmm_lock_release();
    if (huge && user)
      vmm_unmap_page(pml4, va);

    va = chunk_end;
  }
}

void vmm_unmap_kernel_range(uint64_t *pml4, uint64_t start_va, size_t pages) {
  if (!pml4 || !pages || start_va < KERNEL_SPACE_BASE ||
      (uint64_t)(uintptr_t)pml4 !=
          (uint64_t)(uintptr_t)vmm_get_kernel_pml4())
    return;
  uint64_t va = start_va & PAGE_MASK;
  unmap_range_keep_frames(pml4, va, va + (uint64_t)pages * PAGE_SIZE);
}

void vmm_unmap_user_range(uint64_t *pml4, uint64_t start_va, uint64_t end_va) {
  if (!pml4 || start_va >= end_va || end_va - 1 > USER_SPACE_LIMIT)
    return;
  unmap_range_keep_frames(pml4, start_va & PAGE_MASK, end_va);
}

/* Batch unmap primitive for teardown_range(). The caller must hold both
 * mm->lock (so no fault can install concurrently) and vmm_lock.
 *
 * Clears one 4 KB PTE and queues its invalidation, reporting the released
 * frame in *frame_out (PAGE_MASKed). 2 MB PDEs are only *reported*
 * (VMM_UNMAP_HUGE) without being cleared: wholesale release is only valid
 * when the whole block is going away *and* owned, which the caller decides
 * from VMA state. Empty-table reclamation, the deferred drain and the PMM
 * free all happen once per batch in the caller — this removes one
 * vmm_lock round-trip, one 512-entry PT scan and one drain attempt per
 * page versus vmm_unmap_page(). */
static inline uint64_t vmm_span_next(uint64_t va, unsigned shift,
                                      uint64_t end) {
  uint64_t next = ((va >> shift) + 1) << shift;
  return (next <= va || next > end) ? end : next;
}

uint64_t vmm_next_populated_locked(uint64_t *pml4, uint64_t va, uint64_t end) {
  bool user_only =
      (uint64_t)(uintptr_t)pml4 != (uint64_t)(uintptr_t)vmm_get_kernel_pml4();
  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  while (va < end) {
    size_t pml4_index = (va >> 39) & 0x1FF;
    if (pml4_index >= 256 && user_only)
      return end; /* vmm_unmap_page_locked() treats all of it as a hole */
    uint64_t e4 = pml4_virt[pml4_index];
    if (!(e4 & PAGE_FLAG_PRESENT)) {
      va = vmm_span_next(va, 39, end);
      continue;
    }
    uint64_t *pdpt_virt = (uint64_t *)PHYS_TO_VIRT(e4 & PAGE_MASK);
    uint64_t e3 = pdpt_virt[(va >> 30) & 0x1FF];
    if (!(e3 & PAGE_FLAG_PRESENT) || (e3 & PAGE_FLAG_PS)) {
      va = vmm_span_next(va, 30, end);
      continue;
    }
    uint64_t *pd_virt = (uint64_t *)PHYS_TO_VIRT(e3 & PAGE_MASK);
    uint64_t e2 = pd_virt[(va >> 21) & 0x1FF];
    if (!(e2 & PAGE_FLAG_PRESENT)) {
      va = vmm_span_next(va, 21, end);
      continue;
    }
    if (e2 & PAGE_FLAG_PS)
      return va;
    uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT(e2 & PAGE_MASK);
    uint64_t table_end = vmm_span_next(va, 21, end);
    for (; va < table_end; va += PAGE_SIZE) {
      uint64_t pte = pt_virt[(va >> 12) & 0x1FF];
      if ((pte & PAGE_FLAG_PRESENT) || zram_pte_slot(pte))
        return va;
    }
  }
  return end;
}

vmm_unmap_kind_t vmm_unmap_page_locked(uint64_t *pml4, uint64_t virtual_addr,
                                       uint64_t *frame_out) {
  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;
  size_t pt_index   = (virtual_addr >> 12) & 0x1FF;

  if (pml4_index >= 256 &&
      (uint64_t)(uintptr_t)pml4 !=
          (uint64_t)(uintptr_t)vmm_get_kernel_pml4()) {
    return VMM_UNMAP_HOLE;
  }

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  if (!(pml4_virt[pml4_index] & PAGE_FLAG_PRESENT))
    return VMM_UNMAP_HOLE;
  uint64_t *pdpt_virt =
      (uint64_t *)PHYS_TO_VIRT(pml4_virt[pml4_index] & PAGE_MASK);

  uint64_t pdpt_entry = pdpt_virt[pdpt_index];
  if (!(pdpt_entry & PAGE_FLAG_PRESENT) || (pdpt_entry & PAGE_FLAG_PS))
    return VMM_UNMAP_HOLE; // hole or 1 GB leaf: not 4 KB granular

  uint64_t *pd_virt = (uint64_t *)PHYS_TO_VIRT(pdpt_entry & PAGE_MASK);
  uint64_t pd_entry = pd_virt[pd_index];
  if (!(pd_entry & PAGE_FLAG_PRESENT))
    return VMM_UNMAP_HOLE;

  if (pd_entry & PAGE_FLAG_PS) {
    if (frame_out)
      *frame_out = pd_entry & 0xFFFFFFFE00000ULL;
    return VMM_UNMAP_HUGE;
  }

  uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT(pd_entry & PAGE_MASK);
  uint64_t pte = pt_virt[pt_index];
  uint32_t swap_slot = zram_pte_slot(pte);
  if (swap_slot) {
    pt_virt[pt_index] = 0;
    zram_slot_put(swap_slot);
    /* Clearing a software swap PTE changes the address-space translation
     * state too. Queue it with present-page unmaps so the batch drain below
     * can invalidate any cached walk before the PTE storage is reused. */
    tlb_flush_deferred(virtual_addr, (uint64_t)pml4);
    if (frame_out) *frame_out = 0;
    return VMM_UNMAP_4K; /* sweep table, but no physical frame to free */
  }
  if (!(pte & PAGE_FLAG_PRESENT))
    return VMM_UNMAP_HOLE;
  pt_virt[pt_index] = 0;
  devframe_pte_remove(virtual_addr, pte & PAGE_MASK);
  tlb_flush_deferred(virtual_addr, (uint64_t)pml4);
  if (frame_out)
    *frame_out = pte & PAGE_MASK;
  return VMM_UNMAP_4K;
}

/* Clear the populated part of [va, end), all inside one VMA whose pages own a
 * frame reference each, into @g. Stops when *budget entries were cleared, the
 * gather is full, or a 2 MB page needs the caller's general path: *slow is set
 * for that. Returns the first address not handled. Caller holds mm->lock and
 * vmm_lock, and flushes the gather before the frames can be reused. */
uint64_t vmm_gather_unmap_locked(struct vmm_gather *g, uint64_t va,
                                 uint64_t end, bool owns_huge,
                                 uint32_t *budget, bool *slow) {
  uint64_t *pml4 = g->pml4;
  while (*budget && vmm_gather_has_room(g)) {
    va = vmm_next_populated_locked(pml4, va, end);
    if (va >= end)
      return end;
    uint64_t *table = PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
    table = PHYS_TO_VIRT(table[(va >> 39) & 0x1FF] & PAGE_MASK);
    table = PHYS_TO_VIRT(table[(va >> 30) & 0x1FF] & PAGE_MASK);
    uint64_t *pde = &table[(va >> 21) & 0x1FF];

    if (*pde & PAGE_FLAG_PS) {
      const uint64_t huge = 2ULL << 20;
      uint64_t phys = *pde & 0xFFFFFFFE00000ULL;
      if (!owns_huge || (va & (huge - 1)) || end - va < huge ||
          !pmm_is_managed(phys)) {
        *slow = true;
        return va;
      }
      *pde = 0;
      g->flush = 1;
      vmm_gather_add(g, phys, 512);
      vmm_free_empty_tables_to(pml4, va, g);
      va += huge;
      (*budget)--;
      continue;
    }

    uint64_t *pt = PHYS_TO_VIRT(*pde & PAGE_MASK);
    uint64_t start = va, table_end = vmm_span_next(va, 21, end);
    for (; va < table_end && *budget && vmm_gather_has_room(g);
         va += PAGE_SIZE) {
      uint64_t *entry = &pt[(va >> 12) & 0x1FF];
      uint64_t pte = *entry;
      if (!pte)
        continue;
      uint32_t swap_slot = zram_pte_slot(pte);
      if (!swap_slot && !(pte & PAGE_FLAG_PRESENT))
        continue;
      *entry = 0;
      g->flush = 1;
      (*budget)--;
      if (swap_slot)
        zram_slot_put(swap_slot);
      else if (pmm_is_managed(pte & PAGE_MASK))
        vmm_gather_add(g, pte & PAGE_MASK, 1);
      else
        devframe_pte_remove(va, pte & PAGE_MASK);
    }
    vmm_free_empty_tables_to(pml4, start, g);
  }
  return va;
}

/* Clear a whole 2 MB PDE while holding vmm_lock (batch counterpart of the
 * huge branch in vmm_unmap_page()). Reports the block base in *base_out for
 * the caller to release after the deferred drain, mirroring the
 * drain-then-free ordering of safe_unmap_and_free(). */
void vmm_unmap_huge_locked(uint64_t *pml4, uint64_t virtual_addr,
                           uint64_t *base_out) {
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t *pdpt_virt =
      (uint64_t *)PHYS_TO_VIRT(pml4_virt[pml4_index] & PAGE_MASK);
  uint64_t *pd_virt =
      (uint64_t *)PHYS_TO_VIRT(pdpt_virt[pdpt_index] & PAGE_MASK);
  uint64_t pd_entry = pd_virt[pd_index];
  if (base_out)
    *base_out = pd_entry & 0xFFFFFFFE00000ULL;
  pd_virt[pd_index] = 0;
  tlb_flush_deferred_context((uint64_t)pml4);
}

/*
 * vmm_split_huge_page - replace a 2 MB leaf mapping with 512 equivalent 4 KB
 * page-table entries.
 *
 * Tearing down part of a huge mapping must not release the frames the caller
 * still owns, but clearing the PDE drops all 512 of them at once.  Splitting
 * first lets the caller unmap exactly the range it asked for.
 *
 * Returns true when the address is described by a 4 KB page table on return
 * (including when it already was), and false only when the table for the split
 * could not be allocated.
 */
bool vmm_split_huge_page(uint64_t *pml4, uint64_t virtual_addr) {
  bool actually_split = false;
  bool ok = true;

  vmm_lock_acquire_for(pml4, virtual_addr);

  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  if (!(pml4_virt[pml4_index] & PAGE_FLAG_PRESENT))
    goto out;
  uint64_t *pdpt_virt =
      (uint64_t *)PHYS_TO_VIRT(pml4_virt[pml4_index] & PAGE_MASK);
  uint64_t pdpt_entry = pdpt_virt[pdpt_index];
  if (!(pdpt_entry & PAGE_FLAG_PRESENT))
    goto out;
  if (pdpt_entry & PAGE_FLAG_PS) {
    /* A 1 GB leaf.  vmm_unmap_page() refuses to unmap anything below one and
     * this function cannot split one, so reporting success would have the
     * caller release a frame that is still mapped. */
    ok = false;
    goto out;
  }

  uint64_t *pd_virt = (uint64_t *)PHYS_TO_VIRT(pdpt_entry & PAGE_MASK);
  if (!(pd_virt[pd_index] & PAGE_FLAG_PRESENT))
    goto out;
  if (!(pd_virt[pd_index] & PAGE_FLAG_PS))
    goto out; // already 4 KB granularity

  // get_next_level() performs the in-place leaf-to-table conversion, including
  // the PAT bit relocation between the huge-page and PTE encodings.
  if (!get_next_level(pd_virt, pd_index, true, 2)) {
    ok = false;
    goto out;
  }
  actually_split = true;

out:
  vmm_lock_release();

  if (actually_split) {
    /* Replacing a leaf PDE with a table pointer does not invalidate the
     * large-page translation other CPUs have already cached, and one invlpg
     * for a single 4 KB page inside it is not enough to clear all 512.  This is
     * a rare path (only hit when a huge mapping is partially torn down). A
     * user mapping needs a context flush; only shared kernel mappings need a
     * machine-wide flush. */
    if (virtual_addr <= USER_SPACE_LIMIT)
      tlb_shootdown_context_for((uint64_t)pml4);
    else
      tlb_shootdown_all();
  }

  return ok;

}
