#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>

#define PMD_BYTES (1ULL << 21)
#define MOVE_FREE_TABLES 128u

/* mprotect(PROT_NONE) leaves a page mapped without user access. Give it back
 * the rights of `prot`; a page that others may share is copied on write. */
uint64_t vmm_entry_with_prot(uint64_t old, uint64_t prot, bool private_map) {
  uint64_t keep = PAGE_MASK | PAGE_FLAG_PRESENT | PAGE_FLAG_A | PAGE_FLAG_D |
                  PAGE_FLAG_PWT | PAGE_FLAG_PCD | PAGE_FLAG_PAT |
                  PAGE_FLAG_MLOCKED | PAGE_FLAG_REFAULT;
  uint64_t entry = old & keep;
  if (!(prot & PROT_EXEC))
    entry |= PAGE_FLAG_NX;
  if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC)))
    return entry;
  entry |= PAGE_FLAG_USER;
  if (prot & PROT_WRITE) {
    uint64_t frame = old & PAGE_MASK;
    bool shared = private_map &&
                  (frame == pmm_get_zero_page_phys() ||
                   !pmm_is_managed(frame) || pmm_get_ref((void *)frame) > 1);
    entry |= shared ? PAGE_FLAG_COW : PAGE_FLAG_RW;
  }
  return entry;
}

bool vmm_move_pages_locked(uint64_t *pml4, uint64_t from, uint64_t to,
                           uint64_t len, uint64_t prot) {
  uint64_t end = from + len;
  /* Everything that can fail comes first, so a move is all or nothing. */
  uint64_t ready = ~0ULL;
  for (uint64_t va = vmm_next_populated_locked(pml4, from, end); va < end;
       va = vmm_next_populated_locked(pml4, va + PAGE_SIZE, end)) {
    uint64_t dst = to + (va - from);
    if (!vmm_get_pte_ptr(pml4, va))
      return false;
    if (dst / PMD_BYTES != ready) {
      if (!vmm_ensure_table_locked(pml4, dst))
        return false;
      ready = dst / PMD_BYTES;
    }
    if (*vmm_get_pte_ptr(pml4, dst))
      return false;
  }

  bool any = false;
  for (uint64_t va = vmm_next_populated_locked(pml4, from, end); va < end;
       va = vmm_next_populated_locked(pml4, va + PAGE_SIZE, end)) {
    uint64_t *src = vmm_get_pte_ptr(pml4, va);
    uint64_t *dst = vmm_get_pte_ptr(pml4, to + (va - from));
    /* A swap entry owns its slot wherever it is, so it moves unchanged. */
    *dst = zram_pte_slot(*src) ? *src
                                : vmm_entry_with_prot(*src, prot, true);
    *src = 0;
    any = true;
  }
  if (any) {
    /* Only now: the two ranges can share a table. The list of tables waiting
     * for the flush is bounded, so a very large range keeps some empty ones. */
    uint64_t va = from & ~(PMD_BYTES - 1);
    for (unsigned n = 0; va < end && n < MOVE_FREE_TABLES; n++, va += PMD_BYTES)
      vmm_free_empty_tables(pml4, va);
    tlb_flush_deferred_context((uint64_t)pml4);
  }
  return true;
}
