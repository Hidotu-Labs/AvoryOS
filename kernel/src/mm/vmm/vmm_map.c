#include "vmm_map_internal.h"

#define VMM_LOCK_SHARDS 64

struct vmm_lock_shard {
  spinlock_t lock;
} __attribute__((aligned(64)));

struct vmm_cpu_lock_state {
  spinlock_t *held_lock;
  uint64_t caller_ip;
} __attribute__((aligned(64)));

static spinlock_t vmm_lock = SPINLOCK_INIT;
static struct vmm_lock_shard vmm_shard_locks[VMM_LOCK_SHARDS];
static struct vmm_cpu_lock_state vmm_cpu_state[MAX_CPUS];
static spinlock_t *vmm_early_held_lock = NULL;

spinlock_t *vmm_get_lock(void) { return &vmm_lock; }

static inline spinlock_t *vmm_select_lock(uint64_t *pml4,
                                          uint64_t virtual_addr) {
  if (!pml4 || virtual_addr > USER_SPACE_LIMIT)
    return &vmm_lock;
  uint64_t raw = (uint64_t)(uintptr_t)pml4;
  uint64_t hhdm = pmm_get_hhdm_offset();
  if (hhdm && raw >= hhdm)
    raw -= hhdm;
  uint64_t pml4_phys = raw & PAGE_MASK;
  uint64_t kernel_phys = (uint64_t)(uintptr_t)vmm_get_kernel_pml4() & PAGE_MASK;
  if (!pml4_phys || pml4_phys == kernel_phys)
    return &vmm_lock;
  uint64_t h = pml4_phys >> 12;
  h ^= h >> 6;
  return &vmm_shard_locks[h & (VMM_LOCK_SHARDS - 1)].lock;
}

bool vmm_cpu_holds_lock(uint32_t cpu_id) {
  if (cpu_id >= MAX_CPUS)
    return false;
  return __atomic_load_n(&vmm_cpu_state[cpu_id].held_lock, __ATOMIC_ACQUIRE) !=
         NULL;
}

void vmm_lock_acquire_at_for(uint64_t *pml4, uint64_t virtual_addr,
                             uint64_t caller_ip) {
  spinlock_t *lk = vmm_select_lock(pml4, virtual_addr);
  uint64_t wait_cycles = 0;
  if (!spinlock_try_acquire(lk)) {
    uint64_t t0 = rdtsc();
    spinlock_acquire(lk);
    wait_cycles = rdtsc() - t0;
  }
  int slot = vmm_pending_slot();
  if (slot >= 0) {
    __atomic_store_n(&vmm_cpu_state[slot].held_lock, lk, __ATOMIC_RELEASE);
    vmm_cpu_state[slot].caller_ip = caller_ip;
  } else {
    vmm_early_held_lock = lk;
  }
  if (lk == &vmm_lock) {
    lockdiag_spot_take(LOCKDIAG_SPOT_VMM, wait_cycles, caller_ip);
  }
}

void vmm_lock_acquire_at(uint64_t caller_ip) {
  vmm_lock_acquire_at_for(NULL, KERNEL_SPACE_BASE, caller_ip);
}

void *vmm_pending_tables[MAX_CPUS][VMM_PENDING_TABLES];
uint32_t vmm_pending_table_count[MAX_CPUS];
static struct {
  void *phys;
  uint16_t pages;
} vmm_pending_frames[MAX_CPUS][VMM_PENDING_TABLES];
static uint32_t vmm_pending_frame_count[MAX_CPUS];

void vmm_defer_frame_free(void *phys, uint16_t pages) {
  if (!phys || !pages)
    return;
  int slot = vmm_pending_slot();
  if (slot < 0)
    return; /* Without a CPU slot we cannot prove remote TLBs are clear. */
  hal_irq_state_t flags = hal_irq_save();
  slot = vmm_pending_slot();
  uint32_t n = vmm_pending_frame_count[slot];
  if (n < VMM_PENDING_TABLES) {
    vmm_pending_frames[slot][n].phys = phys;
    vmm_pending_frames[slot][n].pages = pages;
    vmm_pending_frame_count[slot] = n + 1;
    hal_irq_restore(flags);
    return;
  }
  hal_irq_restore(flags);
  if (pages == 1)
    pmm_free_page(phys);
  else
    pmm_free_pages(phys, pages);
}

static void vmm_drain_pending(void) {
  /* Order matters: invalidate, then release the frames.  A drain from an
   * interrupt-masked context (the page-fault path releases vmm_lock with
   * IF=0) cannot wait for remote acknowledgements and leaves the requests
   * queued; keep the table frames parked until a drain that can wait has
   * actually acknowledged, or a remote CPU could walk a freed table. */
  if (!tlb_flush_deferred_drain())
    return;

  /* The flush for a parked frame was queued on the same CPU, so the frame may
   * go once nothing from this CPU's list is outstanding. Check for each one:
   * the thread can move, and others park frames here meanwhile. A drain that is
   * still in flight frees what is left when it gets here. */
  for (;;) {
    hal_irq_state_t flags = hal_irq_save();
    int slot = vmm_pending_slot();
    void *phys = NULL;
    uint16_t pages = 1;
    if (slot >= 0 && tlb_flush_deferred_idle()) {
      if (vmm_pending_table_count[slot]) {
        phys = vmm_pending_tables[slot][--vmm_pending_table_count[slot]];
      } else if (vmm_pending_frame_count[slot]) {
        uint32_t n = --vmm_pending_frame_count[slot];
        phys = vmm_pending_frames[slot][n].phys;
        pages = vmm_pending_frames[slot][n].pages;
      }
    }
    hal_irq_restore(flags);
    if (!phys)
      return;
    if (pages == 1)
      pmm_free_page(phys);
    else
      pmm_free_pages(phys, pages);
  }
}

void vmm_drain_deferred_work(void) { vmm_drain_pending(); }

void vmm_lock_release(void) {
  int slot = vmm_pending_slot();
  spinlock_t *lk;
  if (slot >= 0) {
    lk = vmm_cpu_state[slot].held_lock;
    __atomic_store_n(&vmm_cpu_state[slot].held_lock, NULL, __ATOMIC_RELEASE);
    vmm_cpu_state[slot].caller_ip = 0;
  } else {
    lk = vmm_early_held_lock;
    vmm_early_held_lock = NULL;
  }
  if (!lk)
    lk = &vmm_lock;
  if (lk == &vmm_lock)
    lockdiag_spot_drop(LOCKDIAG_SPOT_VMM);
  /* spinlock_release restores the caller's interrupt state before the drain
   * runs, so the deferred shootdowns below execute in exactly the context
   * that would have issued them inline. */
  spinlock_release(lk);
  vmm_drain_pending();
}

// ---------------------------------------------------------------------------
// Internal helpers (no locking — caller must hold vmm_lock)
// ---------------------------------------------------------------------------

uint64_t *get_next_level(uint64_t *current_level, size_t index,
                                bool allocate, unsigned level) {
  if (current_level[index] & PAGE_FLAG_PRESENT) {
    if (current_level[index] & PAGE_FLAG_PS) {
      if (!allocate || (level != 3 && level != 2))
        return NULL;

      uint64_t old = current_level[index];
      void *new_table_phys = pmm_alloc();
      if (!new_table_phys)
        return NULL;
      uint64_t *new_table = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_table_phys);

      if (level == 3) {
        /* Split a 1 GiB PDPTE into 512 equivalent 2 MiB PDEs.  The PAT
           position is bit 12 for both huge-page formats. */
        const uint64_t address_mask = PAGE_MASK & ~((1ULL << 30) - 1ULL);
        uint64_t base = old & address_mask;
        uint64_t leaf_flags = old & ~address_mask;
        if (base == (lapic_get_phys() & ~0x3FFFFFFFULL)) {
          vmm_dbg_out("[VMMDBG] split 1G page covering LAPIC base=");
          vmm_dbg_hex(base);
          vmm_dbg_out("\n");
        }
        for (size_t i = 0; i < 512; i++)
          new_table[i] = (base + i * (1ULL << 21)) | leaf_flags;
      } else {
        /* Split a 2 MiB PDE into 512 4 KiB PTEs.  Huge-page PAT is bit 12;
           the 4 KiB PTE encoding moves PAT to bit 7 (the former PS bit). */
        const uint64_t address_mask = PAGE_MASK & ~((1ULL << 21) - 1ULL);
        uint64_t base = old & address_mask;
        bool pat = (old & (1ULL << 12)) != 0;
        uint64_t leaf_flags = old & ~address_mask;
        leaf_flags &= ~((1ULL << 12) | PAGE_FLAG_PS);
        if (pat)
          leaf_flags |= PAGE_FLAG_PAT;
        if (base == (lapic_get_phys() & ~0x1FFFFFULL)) {
          vmm_dbg_out("[VMMDBG] split 2M page covering LAPIC base=");
          vmm_dbg_hex(base);
          vmm_dbg_out("\n");
        }
        for (size_t i = 0; i < 512; i++)
          new_table[i] = (base + i * PAGE_SIZE) | leaf_flags;
      }

      uint64_t table_flags = old & (PAGE_FLAG_PRESENT | PAGE_FLAG_RW |
                                    PAGE_FLAG_USER | PAGE_FLAG_PWT |
                                    PAGE_FLAG_PCD);
      current_level[index] = (uint64_t)new_table_phys | table_flags;
      return new_table;
    }
    uint64_t next_phys = current_level[index] & PAGE_MASK;
    return (uint64_t *)PHYS_TO_VIRT(next_phys);
  }

  if (!allocate)
    return NULL;

  void *new_table_phys = pmm_alloc();
  if (!new_table_phys)
    return NULL;

  uint64_t *new_table_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_table_phys);
  for (size_t i = 0; i < 512; i++)
    new_table_virt[i] = 0;

  current_level[index] = ((uint64_t)new_table_phys) | PAGE_FLAG_PRESENT |
                         PAGE_FLAG_RW | PAGE_FLAG_USER;
  return new_table_virt;
}

bool vmm_ensure_table_locked(uint64_t *pml4, uint64_t virtual_addr) {
  uint64_t *table = PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  for (unsigned level = 4; level > 1; level--) {
    uint64_t *entry = &table[(virtual_addr >> (3 + 9 * level)) & 0x1FF];
    if ((*entry & PAGE_FLAG_PRESENT) && (*entry & PAGE_FLAG_PS))
      return false;
    table = get_next_level(entry, 0, true, level);
    if (!table)
      return false;
    *entry |= PAGE_FLAG_USER | PAGE_FLAG_RW;
  }
  return true;
}

// Map a single page without acquiring the lock.
// Must only be called while vmm_lock is already held.
//
// flush_tlb controls whether invlpg is issued after writing the PTE.
//
// Pass flush_tlb=false when installing a brand-new mapping (non-present →
// present). The x86 architecture guarantees that the CPU will not use a
// stale TLB entry for an address it has never successfully translated, so
// no invalidation is required for fresh mappings. Issuing invlpg anyway
// wastes 40-100 cycles per page and serialises the pipeline.
//
// Pass flush_tlb=true when *replacing* an existing present mapping (e.g.
// CoW break, permission change) to evict the old cached translation.
static bool vmm_map_page_nolock(uint64_t *pml4, uint64_t virtual_addr,
                                uint64_t physical_addr, uint64_t flags,
                                bool flush_tlb) {
  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;
  size_t pt_index   = (virtual_addr >> 12) & 0x1FF;

  uint64_t *pml4_virt      = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t  propagate_flags = flags & (PAGE_FLAG_USER | PAGE_FLAG_RW);

  uint64_t *pdpt_virt = get_next_level(pml4_virt, pml4_index, true, 4);
  if (!pdpt_virt) {
    kprintf("%s", ("[VMM] Error: Failed to get/create PDPT for vaddr 0x"));
    kprintf("%llu", (unsigned long long)(virtual_addr));
    kprintf("%s", ("\n"));
    return false;
  }
  pml4_virt[pml4_index] |= propagate_flags;

  uint64_t *pd_virt = get_next_level(pdpt_virt, pdpt_index, true, 3);
  if (!pd_virt) {
    kprintf("%s", ("[VMM] Error: Failed to get/create PD for vaddr 0x"));
    kprintf("%llu", (unsigned long long)(virtual_addr));
    kprintf("%s", ("\n"));
    return false;
  }
  pdpt_virt[pdpt_index] |= propagate_flags;

  uint64_t *pt_virt = get_next_level(pd_virt, pd_index, true, 2);
  if (!pt_virt) {
    kprintf("%s", ("[VMM] Error: Failed to get/create PT for vaddr 0x"));
    kprintf("%llu", (unsigned long long)(virtual_addr));
    kprintf("%s", ("\n"));
    return false;
  }
  pd_virt[pd_index] |= propagate_flags;

  if (zram_pte_slot(pt_virt[pt_index])) return false;
  uint64_t old_pte = pt_virt[pt_index];
  pt_virt[pt_index] = (physical_addr & PAGE_MASK) | flags | PAGE_FLAG_PRESENT;
  /* The new leaf takes its device-frame reference before the replaced one
   * gives its back, so replacing a mapping with itself never reaches zero. */
  devframe_pte_install(virtual_addr, physical_addr & PAGE_MASK);
  if (old_pte & PAGE_FLAG_PRESENT)
    devframe_pte_remove(virtual_addr, old_pte & PAGE_MASK);

  if (flush_tlb)
    tlb_flush_deferred(virtual_addr, (uint64_t)pml4);

  return true;
}

// Caller holds vmm_lock. Check leaf presence without allocating page-table
// levels. Fresh mappings must not wait for a remote TLB acknowledgement.
bool vmm_page_present_nolock(uint64_t *pml4, uint64_t virtual_addr) {
  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index = (virtual_addr >> 21) & 0x1FF;
  size_t pt_index = (virtual_addr >> 12) & 0x1FF;

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t *pdpt = get_next_level(pml4_virt, pml4_index, false, 4);
  if (!pdpt) return false;
  if (pdpt[pdpt_index] & PAGE_FLAG_PS) return true;
  uint64_t *pd = get_next_level(pdpt, pdpt_index, false, 3);
  if (!pd) return false;
  if (pd[pd_index] & PAGE_FLAG_PS) return true;
  uint64_t *pt = get_next_level(pd, pd_index, false, 2);
  return pt && (pt[pt_index] & PAGE_FLAG_PRESENT);
}

// Caller holds vmm_lock. Returns the leaf entry covering virtual_addr, or 0
// when there is none. A 2 MB mapping is returned with PAGE_FLAG_PS still set,
// which is how callers tell that the page is covered by a huge mapping rather
// than by its own 4 KB entry.
static uint64_t vmm_leaf_entry_nolock(uint64_t *pml4, uint64_t virtual_addr) {
  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index = (virtual_addr >> 21) & 0x1FF;
  size_t pt_index = (virtual_addr >> 12) & 0x1FF;

  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t *pdpt = get_next_level(pml4_virt, pml4_index, false, 4);
  if (!pdpt || !(pdpt[pdpt_index] & PAGE_FLAG_PRESENT)) return 0;
  if (pdpt[pdpt_index] & PAGE_FLAG_PS) return pdpt[pdpt_index];
  uint64_t *pd = get_next_level(pdpt, pdpt_index, false, 3);
  if (!pd || !(pd[pd_index] & PAGE_FLAG_PRESENT)) return 0;
  if (pd[pd_index] & PAGE_FLAG_PS) return pd[pd_index];
  uint64_t *pt = get_next_level(pd, pd_index, false, 2);
  if (!pt) return 0;
  return pt[pt_index];
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

uint64_t vmm_debug_cache_flags(uint64_t *pml4, uint64_t addr) {
  uint64_t entries[4]={0};
  vmm_lock_acquire_for(pml4, addr);
  vmm_debug_walk((uint64_t)pml4,addr,entries);
  uint64_t leaf=entries[3];
  bool huge=false;
  if (entries[1]&PAGE_FLAG_PS) { leaf=entries[1]; huge=true; }
  else if (entries[2]&PAGE_FLAG_PS) { leaf=entries[2]; huge=true; }
  uint64_t flags=UINT64_MAX;
  if (leaf&PAGE_FLAG_PRESENT) {
    flags=leaf&(PAGE_FLAG_PWT|PAGE_FLAG_PCD);
    if (leaf&(huge ? (1ULL<<12) : PAGE_FLAG_PAT)) flags|=PAGE_FLAG_PAT;
  }
  vmm_lock_release();
  return flags;
}

bool vmm_map_page(uint64_t *pml4, uint64_t virtual_addr, uint64_t physical_addr,
                  uint64_t flags) {
  vmm_lock_acquire_for(pml4, virtual_addr);
  /*
   * Only *replacing* a present mapping can leave a stale translation behind.
   * This used to be `replacing || (cpu_get_count() > 1)`, which forced a
   * broadcast-and-wait shootdown for every single page installed on any SMP
   * system - and every such shootdown made all other cores flush their entire
   * non-global TLB (see mm/tlb_shootdown.c). Installing a fresh mapping needs
   * no invalidation at all: nothing could have cached a translation for an
   * address that has never been translated.
   *
   * This shows up wherever pages are mapped in volume - process startup,
   * demand paging, and the per-page fb/GEM mmaps - because the acknowledgement
   * spin happens while holding vmm_lock, which the page fault path also needs.
   */
  uint64_t want = (physical_addr & PAGE_MASK) | flags | PAGE_FLAG_PRESENT;
  uint64_t cur = vmm_leaf_entry_nolock(pml4, virtual_addr);

  /* Re-mapping a page to precisely what it already is needs neither a write nor
   * an invalidation: no core can be caching a translation that differs from the
   * one already in the table.  The hardware sets A and D, so those two bits are
   * not a difference.  Without this, every driver that re-maps a BAR or an
   * already-mapped HHDM RAM page on probe paid one broadcast-and-wait shootdown
   * per page - virtio-gpu's 8 MB BAR0 alone is 2048 of them at boot. */
  if ((cur & PAGE_FLAG_PRESENT) && !(cur & PAGE_FLAG_PS) &&
      ((cur ^ want) & ~(PAGE_FLAG_A | PAGE_FLAG_D)) == 0) {
    vmm_lock_release();
    return true;
  }

  bool replacing = (cur & PAGE_FLAG_PRESENT) != 0;
  bool ok = vmm_map_page_nolock(pml4, virtual_addr, physical_addr, flags,
                                replacing);
  vmm_lock_release();
  return ok;
}

/* Update one leaf while the caller already owns vmm_lock.  This is for
 * bounded batches whose caller also protects the owning mm; it avoids a lock
 * acquire/release (and deferred-drain attempt) for every page. */
bool vmm_map_page_locked(uint64_t *pml4, uint64_t virtual_addr,
                         uint64_t physical_addr, uint64_t flags,
                         bool *changed) {
  if (changed)
    *changed = false;
  uint64_t want = (physical_addr & PAGE_MASK) | flags | PAGE_FLAG_PRESENT;
  uint64_t cur = vmm_leaf_entry_nolock(pml4, virtual_addr);
  if ((cur & PAGE_FLAG_PRESENT) && !(cur & PAGE_FLAG_PS) &&
      ((cur ^ want) & ~(PAGE_FLAG_A | PAGE_FLAG_D)) == 0)
    return true;

  bool replacing = (cur & PAGE_FLAG_PRESENT) != 0;
  bool ok = vmm_map_page_nolock(pml4, virtual_addr, physical_addr, flags,
                                replacing);
  if (ok && changed)
    *changed = true;
  return ok;
}

bool vmm_map_fresh_pages_locked(uint64_t *pml4, uint64_t virtual_addr,
                                void **frames, size_t count, uint64_t flags) {
  if (!count || count > 64 || (virtual_addr & (PAGE_SIZE - 1)) ||
      virtual_addr > USER_SPACE_LIMIT ||
      count - 1 > (USER_SPACE_LIMIT - virtual_addr) / PAGE_SIZE)
    return false;

  uint64_t *root = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t propagate = flags & (PAGE_FLAG_USER | PAGE_FLAG_RW);
  bool handled = false;
  size_t i = 0;
  while (i < count) {
    uint64_t va = virtual_addr + i * PAGE_SIZE;
    size_t l4 = (va >> 39) & 511, l3 = (va >> 30) & 511;
    size_t l2 = (va >> 21) & 511, l1 = (va >> 12) & 511;
    uint64_t *pdpt = get_next_level(root, l4, true, 4);
    if (!pdpt) break;
    root[l4] |= propagate;
    /* An existing huge mapping belongs to its current owner. In particular,
     * do not split it merely to install speculative neighbours. */
    if ((pdpt[l3] & (PAGE_FLAG_PRESENT | PAGE_FLAG_PS)) ==
        (PAGE_FLAG_PRESENT | PAGE_FLAG_PS))
      return handled || i == 0;
    uint64_t *pd = get_next_level(pdpt, l3, true, 3);
    if (!pd) break;
    pdpt[l3] |= propagate;
    if ((pd[l2] & (PAGE_FLAG_PRESENT | PAGE_FLAG_PS)) ==
        (PAGE_FLAG_PRESENT | PAGE_FLAG_PS))
      return handled || i == 0;
    uint64_t *pt = get_next_level(pd, l2, true, 2);
    if (!pt) break;
    pd[l2] |= propagate;

    size_t span = 512 - l1;
    if (span > count - i) span = count - i;
    for (size_t j = 0; j < span; j++, i++) {
      /* Only an all-zero slot is fresh: non-present swap entries, shared
       * zero pages and resident CoW pages must all survive this operation. */
      if (!pt[l1 + j] && frames[i]) {
        pt[l1 + j] = ((uint64_t)frames[i] & PAGE_MASK) |
                       flags | PAGE_FLAG_PRESENT;
        frames[i] = NULL;
      }
      if (!i) handled = true;
    }
  }
  /* Only previously empty PTEs changed. No old translation was replaced,
   * so no local invalidation or remote shootdown is needed. */
  return handled;
}

bool vmm_map_page_if_unmapped(uint64_t *pml4, uint64_t virtual_addr,
                             uint64_t physical_addr, uint64_t flags) {
  vmm_lock_acquire_for(pml4, virtual_addr);
  if (vmm_page_present_nolock(pml4, virtual_addr)) {
    vmm_lock_release();
    return false;
  }
  /* Unreachable-by-construction replacement: the check above already returned
     for a present leaf, so this is always a fresh mapping. */
  bool ok = vmm_map_page_nolock(pml4, virtual_addr, physical_addr, flags, false);
  vmm_lock_release();
  return ok;
}

bool vmm_map_huge_page(uint64_t *pml4, uint64_t virtual_addr,
                       uint64_t physical_addr, uint64_t flags) {
  vmm_lock_acquire_for(pml4, virtual_addr);
  bool success = false;

  size_t pml4_index = (virtual_addr >> 39) & 0x1FF;
  size_t pdpt_index = (virtual_addr >> 30) & 0x1FF;
  size_t pd_index   = (virtual_addr >> 21) & 0x1FF;

  uint64_t *pml4_virt      = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t  propagate_flags = flags & (PAGE_FLAG_USER | PAGE_FLAG_RW);

  uint64_t *pdpt_virt = get_next_level(pml4_virt, pml4_index, true, 4);
  if (!pdpt_virt)
    goto unlock;
  pml4_virt[pml4_index] |= propagate_flags;

  uint64_t *pd_virt = get_next_level(pdpt_virt, pdpt_index, true, 3);
  if (!pd_virt)
    goto unlock;
  pdpt_virt[pdpt_index] |= propagate_flags;

  /* Only install over an empty slot. Overwriting a PDE that already points
   * at a page table would leak that table and discard its live 4 KB
   * mappings (e.g. pages faulted before MADV_HUGEPAGE was set); the caller
   * falls back to the 4 KB path instead. A fresh slot needs no TLB
   * invalidation either: no translation for this range could have been
   * cached, mirroring vmm_map_range()'s flush_tlb=false rationale. */
  uint64_t want =
      (physical_addr & PAGE_MASK) | flags | PAGE_FLAG_PRESENT | PAGE_FLAG_PS;
  if (pd_virt[pd_index] & PAGE_FLAG_PRESENT) {
    if ((pd_virt[pd_index] & PAGE_FLAG_PS) &&
        ((pd_virt[pd_index] ^ want) & ~(PAGE_FLAG_A | PAGE_FLAG_D)) == 0) {
      success = true;
    }
    goto unlock;
  }

  pd_virt[pd_index] = want;
  success = true;

unlock:
  vmm_lock_release();
  return success;
}

bool vmm_prepopulate_pml4(uint64_t *pml4, uint64_t start_va, size_t count,
                          uint64_t stride, uint64_t flags) {
  if (!pml4 || count == 0)
    return true;
  vmm_lock_acquire();
  uint64_t *pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  uint64_t propagate_flags = flags & (PAGE_FLAG_USER | PAGE_FLAG_RW);
  bool ok = true;
  for (size_t i = 0; i < count; i++) {
    uint64_t va = start_va + (uint64_t)i * stride;
    size_t pml4_index = (va >> 39) & 0x1FF;
    uint64_t *pdpt_virt = get_next_level(pml4_virt, pml4_index, true, 4);
    if (!pdpt_virt) {
      ok = false;
      break;
    }
    pml4_virt[pml4_index] |= propagate_flags;
  }
  vmm_lock_release();
  return ok;
}

// Map a contiguous range of pages under a single lock acquisition.
//
// Before this fix vmm_map_range called vmm_map_page in a loop, which
// acquired and released vmm_lock once per page.  For a 512-page (2 MB)
// mapping that was 512 lock/unlock round-trips: each one issues CLI+MFENCE
// on acquire and STI+MFENCE on release, flushing the pipeline both times.
//
// Now the lock is taken once, all PTEs are written in the inner loop via
// vmm_map_page_nolock, and the lock is released once at the end.
// The spinlock overhead drops from O(pages) to O(1) regardless of range size.
//
// Additionally, invlpg is suppressed per-page (flush_tlb=false).  Every
// address in the range was previously non-present: the CPU cannot have a
// cached translation for it, so no TLB invalidation is required.  A single
// memory barrier (implicit in the spinlock release MFENCE) is sufficient to
// ensure the new PTEs are visible to this CPU before the caller touches the
// mapped memory.  This saves 40-100 cycles × N pages — roughly 20,000-50,000
// cycles for a typical 512-page (2 MB) mmap region.
bool vmm_map_range(uint64_t *pml4, uint64_t virtual_addr,
                   uint64_t physical_addr, size_t pages, uint64_t flags) {
  if (pages == 0)
    return true;

  vmm_lock_acquire_for(pml4, virtual_addr);

  for (size_t i = 0; i < pages; i++) {
    // flush_tlb=false: these are fresh (non-present → present) mappings.
    // No stale TLB entry can exist for addresses the CPU never translated.
    if (!vmm_map_page_nolock(pml4,
                             virtual_addr  + (i * 4096),
                             physical_addr + (i * 4096),
                             flags, false)) {
      vmm_lock_release();
      return false;
    }
  }

  vmm_lock_release();
  return true;
}
_Static_assert(sizeof(struct vmm_gather) <= PAGE_SIZE,
               "the gather must fit in one page");

struct vmm_gather *vmm_gather_begin(uint64_t *pml4) {
  void *phys = pmm_alloc();
  if (!phys)
    return NULL;
  struct vmm_gather *g = PHYS_TO_VIRT((uint64_t)phys);
  g->pml4 = pml4;
  g->flush = 0;
  g->count = 0;
  return g;
}
