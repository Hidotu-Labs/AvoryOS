#include "sys_mm_internal.h"

/* Pages one mm->lock section may tear down through the general path, whose
 * frames wait in the bounded per-CPU deferred lists. */
#define UNMAP_BATCH_PAGES 128
/* PTEs one mm->lock section may clear into a gather. */
#define UNMAP_GATHER_BUDGET 512
/* Smaller ranges are not worth a gather page. */
#define UNMAP_GATHER_MIN_PAGES 64

/* Unmap [va, end) in short mm->lock sections. The caller has made sure that no
 * fault can repopulate the range meanwhile (PROT_NONE VMAs, or no other thread
 * in this address space) and removes the VMAs afterwards. */
static void unmap_reserved_range(uint64_t *pml4, struct thread *t, uint64_t va,
                                 uint64_t end) {
  struct mm_struct *mm = t->mm;
  struct vmm_gather *g = NULL;
  if (end - va >= UNMAP_GATHER_MIN_PAGES * PAGE_SIZE && hal_irq_enabled())
    g = vmm_gather_begin(pml4);

  while (va < end) {
    bool general = false;
    spinlock_acquire(&mm->lock);
    vmm_lock_acquire_for(pml4, va);
    uint32_t budget = UNMAP_GATHER_BUDGET;
    for (;;) {
      va = vmm_next_populated_locked(pml4, va, end);
      if (va >= end || !budget || (g && vmm_gather_needs_flush(g)))
        break;
      /* Shared mappings (dirty tracking, device frames) and stray PTEs take
       * the general path; so does everything when there is no gather. */
      struct vma *vma = g ? vma_find(&mm->vmas, va) : NULL;
      if (!vma || !(vma->flags & MAP_PRIVATE) || (vma->flags & MAP_SHARED)) {
        general = true;
        break;
      }
      bool owns_huge = (vma->flags & MAP_ANONYMOUS) ||
                       (vma->fd == -1 && !vma->file_node);
      va = vmm_gather_unmap_locked(g, va, vma->end < end ? vma->end : end,
                                   owns_huge, &budget, &general);
      if (general)
        break;
    }
    vmm_lock_release();
    if (general) {
      uint64_t len = (uint64_t)UNMAP_BATCH_PAGES * PAGE_SIZE;
      if (len > end - va)
        len = end - va;
      teardown_range(pml4, t, va, len, true, "unmap");
      va += len;
    }
    spinlock_release(&mm->lock);
    if (general)
      /* The deferred lists are bounded: empty them before the next batch. */
      vmm_drain_deferred_work();
    if (g && vmm_gather_needs_flush(g))
      vmm_gather_flush(g);
  }
  if (g)
    vmm_gather_end(g);
}

// sys_munmap
// Linux ABI: munmap(addr, length)
//   rdi=addr  rsi=length
uint64_t sys_munmap(uint64_t addr, uint64_t length, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  // Validate arguments
  if (addr == 0 || length == 0)
    return E_INVAL;
  if (addr & (PAGE_SIZE - 1))
    return E_INVAL; // addr must be page-aligned (POSIX).
  /* Overflow-safe endpoint check: addr+length-1 itself wraps for
   * huge lengths (addr=0x10000, length=2^64-0x8000 passed the old
   * check with endpoint 0x7fff and inverted the range below). */
  if (!is_user_pointer(addr) || length - 1 > USER_ADDR_MAX - addr)
    return E_INVAL;

  struct thread *current = sched_get_current();
  if (!current)
    return E_INVAL;

  // Linux munmap is permissive: it unmaps whatever is in the range.
  // It does not require a VMA to exist at 'addr'.

  uint64_t aligned_len = PAGE_ALIGN_UP(length);
  uint64_t *pml4 = vmm_get_active_pml4();
  uint64_t end = addr + aligned_len;

  if (__atomic_load_n(&current->mm->ref_count, __ATOMIC_RELAXED) > 1) {
    spinlock_acquire(&current->mm->lock);
    /* Reserve the range as inaccessible before dropping mm->lock.  That stops
     * page faults from reinstalling PTEs and keeps mmap's gap search from reusing
     * the address while teardown runs in bounded batches. */
    vma_mprotect(&current->mm->vmas, addr, end, PROT_NONE);
    spinlock_release(&current->mm->lock);
  }

  unmap_reserved_range(pml4, current, addr, end);

  struct vma_drop_list drops = {0};
  bool more;
  do {
    spinlock_acquire(&current->mm->lock);
    vma_remove_collect(&current->mm->vmas, addr, end, &drops);
    more = drops.more;
    if (!more)
      vma_merge_range(&current->mm->vmas, addr, end);
    spinlock_release(&current->mm->lock);
    vma_drop_list_release(&drops);
  } while (more);
  vmm_drain_deferred_work();

  return 0;
}

// sys_brk
// Linux ABI: brk(addr)  —  rdi=addr
// Returns the current/new program break.
uint64_t sys_brk(uint64_t addr, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *current = sched_get_current();
  if (!current)
    return 0;

  // Linux ABI: brk(0) returns current break.
  spinlock_acquire(&current->mm->lock);
  if (addr == 0) {
    uint64_t ret = current->mm->brk_current;
    spinlock_release(&current->mm->lock);
    return ret;
  }

  // Check bounds.
  if (!is_user_pointer(addr) ||
      (current->mm->compat32 && addr >= ELF32_USER_LIMIT)) {
    uint64_t ret = current->mm->brk_current;
    spinlock_release(&current->mm->lock);
    return ret;
  }

  uint64_t *pml4 = vmm_get_active_pml4();

  if (addr > current->mm->brk_current) {
    uint64_t old_end = PAGE_ALIGN_UP(current->mm->brk_current);
    uint64_t new_end = PAGE_ALIGN_UP(addr);

    if (new_end > old_end) {
      if (vma_find_overlap(&current->mm->vmas, old_end, new_end)) {
        spinlock_release(&current->mm->lock);
        return current->mm->brk_current; // Overlap with existing VMA
      }
      if (vma_add(&current->mm->vmas, old_end, new_end, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, NULL, 0) < 0) {
        spinlock_release(&current->mm->lock);
        return current->mm->brk_current;
      }
    }

    current->mm->brk_current = addr;

  } else if (addr < current->mm->brk_current && addr >= current->mm->brk_base) {
    uint64_t old_end = PAGE_ALIGN_UP(current->mm->brk_current);
    uint64_t new_end = PAGE_ALIGN_UP(addr);

    /* Tearing down the shrunk range follows the sys_munmap pattern:
     * reserve it PROT_NONE so concurrent faults cannot reinstall PTEs, then
     * unmap in bounded batches with mm->lock dropped and drain the per-CPU
     * deferred queues between batches.  Unmapping every page under one held
     * spinlock used to make each drain run with interrupts masked, so remote
     * acknowledgements never completed and the faulted-in frames stayed
     * parked (or were dropped from the overflowed 64-entry queues) instead
     * of being returned to the PMM. */
    if (new_end < old_end) {
      spinlock_release(&current->mm->lock);

      spinlock_acquire(&current->mm->lock);
      vma_mprotect(&current->mm->vmas, new_end, old_end, PROT_NONE);
      spinlock_release(&current->mm->lock);

      unmap_reserved_range(pml4, current, new_end, old_end);

      spinlock_acquire(&current->mm->lock);
    }

    vma_remove(&current->mm->vmas, new_end, old_end);
    current->mm->brk_current = addr;
  }

  uint64_t ret = current->mm->brk_current;
  spinlock_release(&current->mm->lock);

  return ret;
}

// sys_mprotect
// Linux ABI: mprotect(addr, len, prot)
/* Bound lock hold time while halving context shootdowns for large ranges. */
#define MPROTECT_BATCH_PAGES 128
uint64_t sys_mprotect_common(uint64_t addr, uint64_t len, uint64_t prot,
                                    int pkey) {

  if (addr == 0 || (addr & (PAGE_SIZE - 1)))
    return (addr == 0) ? E_NOMEM : E_INVAL;
  if (len == 0)
    return 0;

  uint64_t aligned_len = PAGE_ALIGN_UP(len);
  if (addr + aligned_len < addr || !is_user_pointer(addr) ||
      !is_user_pointer(addr + aligned_len - 1))
    return E_NOMEM;

  uint64_t *pml4 = vmm_get_active_pml4();

  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return E_INVAL;

  uint64_t end = addr + aligned_len;
  uint64_t max_batch_bytes = (uint64_t)MPROTECT_BATCH_PAGES * PAGE_SIZE;
  if (end - addr > max_batch_bytes) {
    spinlock_acquire(&current->mm->lock);
    for (uint64_t cursor = addr; cursor < end;) {
      struct vma *area = vma_find(&current->mm->vmas, cursor);
      if (!area) { spinlock_release(&current->mm->lock); return E_NOMEM; }
      if (((prot & PROT_WRITE) && (area->flags & MAP_DENY_SHARED_WRITE)) ||
          ((prot & PROT_EXEC) && (area->flags & MAP_DENY_EXEC))) {
        spinlock_release(&current->mm->lock);
        return (uint64_t)-13;
      }
      cursor = area->end;
    }
    spinlock_release(&current->mm->lock);
  }
  uint64_t *pml4_virt = PHYS_TO_VIRT((uint64_t)pml4 & PAGE_MASK);
  for (uint64_t batch_start = addr; batch_start < end;) {
    uint64_t batch_end = batch_start + max_batch_bytes;
    if (batch_end < batch_start || batch_end > end)
      batch_end = end;

    spinlock_acquire(&current->mm->lock);
    /* Another thread can replace mappings between batches. Recheck while
     * holding the same lock that protects the PTE update below. */
    for (uint64_t cursor = batch_start; cursor < batch_end;) {
      struct vma *area = vma_find(&current->mm->vmas, cursor);
      if (!area) { spinlock_release(&current->mm->lock); return E_NOMEM; }
      if (((prot & PROT_WRITE) && (area->flags & MAP_DENY_SHARED_WRITE)) ||
          ((prot & PROT_EXEC) && (area->flags & MAP_DENY_EXEC))) {
        spinlock_release(&current->mm->lock);
        return (uint64_t)-13;
      }
      cursor = area->end;
    }
    vmm_lock_acquire_for(pml4, batch_start);
    bool ok = true;
    uint32_t touched_pages = 0;
    uint64_t touched_va = 0;
    struct vma *page_vma = NULL;
    uint64_t page_vma_end = batch_start;
    uint64_t *pt_virt = NULL;
    uint64_t pt_base_va = ~(uint64_t)0;
    bool pt_is_huge = false;

    for (uint64_t va = batch_start; va < batch_end;) {
      uint64_t pt_key = va & ~((1ULL << 21) - 1);
      if (pt_key != pt_base_va) {
        size_t pml4_idx = (va >> 39) & 0x1FF;
        uint64_t pml4e = pml4_virt[pml4_idx];
        if (!(pml4e & PAGE_FLAG_PRESENT)) {
          uint64_t next_va = ((va >> 39) + 1ULL) << 39;
          va = (next_va > va && next_va < batch_end) ? next_va : batch_end;
          continue;
        }
        uint64_t *pdpt = PHYS_TO_VIRT(pml4e & PAGE_MASK);
        size_t pdpt_idx = (va >> 30) & 0x1FF;
        uint64_t pdpte = pdpt[pdpt_idx];
        if (!(pdpte & PAGE_FLAG_PRESENT)) {
          uint64_t next_va = ((va >> 30) + 1ULL) << 30;
          va = (next_va > va && next_va < batch_end) ? next_va : batch_end;
          continue;
        }
        if (pdpte & PAGE_FLAG_PS) {
          pt_virt = &pdpt[pdpt_idx];
          pt_is_huge = true;
          pt_base_va = pt_key;
        } else {
          uint64_t *pd = PHYS_TO_VIRT(pdpte & PAGE_MASK);
          size_t pd_idx = (va >> 21) & 0x1FF;
          uint64_t pde = pd[pd_idx];
          if (!(pde & PAGE_FLAG_PRESENT)) {
            uint64_t next_va = ((va >> 21) + 1ULL) << 21;
            va = (next_va > va && next_va < batch_end) ? next_va : batch_end;
            continue;
          }
          if (pde & PAGE_FLAG_PS) {
            pt_virt = &pd[pd_idx];
            pt_is_huge = true;
          } else {
            pt_virt = PHYS_TO_VIRT(pde & PAGE_MASK);
            pt_is_huge = false;
          }
          pt_base_va = pt_key;
        }
      }
      uint64_t *old_leaf = pt_is_huge ? pt_virt : &pt_virt[(va >> 12) & 0x1FF];
      uint64_t old_entry = *old_leaf;
      if (!(old_entry & PAGE_FLAG_PRESENT)) {
        va += PAGE_SIZE;
        continue;
      }

      /* Bit 7 is PAT in a 4 KB PTE and PS in a huge leaf, so use the old
       * translation helper on that uncommon path rather than guessing. */
      bool special_leaf = pt_is_huge;
      uint64_t phys = special_leaf ? vmm_virt_to_phys(pml4, va)
                                   : (old_entry & PAGE_MASK);
      if (phys == 0) {
        va += PAGE_SIZE;
        continue;
      }

      uint64_t new_flags = build_page_flags(prot);
      /* The lock bit is software PTE state, independent of access rights.
       * Preserve it when mprotect rebuilds the hardware permission bits. */
      bool was_mlocked = (old_entry & PAGE_FLAG_MLOCKED) != 0;
      bool was_refault = (old_entry & PAGE_FLAG_REFAULT) != 0;
      if (prot == PROT_NONE) {
        // Keep the PTE present so teardown_range / vmm_virt_to_phys can still
        // find this physical frame at munmap time. Omitting PAGE_FLAG_USER
        // gives ring 3 the expected protection fault.
        new_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_NX;
      } else if (prot & PROT_WRITE) {
        if (va >= page_vma_end) {
          page_vma = vma_find(&current->mm->vmas, va);
          page_vma_end = page_vma ? page_vma->end : va + PAGE_SIZE;
        }
        uint64_t frame = PAGE_ALIGN_DOWN(phys);
        bool private_view = page_vma && (page_vma->flags & MAP_PRIVATE);
        bool shared_private_frame = private_view && pmm_is_managed(frame) &&
                                    pmm_get_ref((void *)frame) > 1;
        if (frame == pmm_get_zero_page_phys() || shared_private_frame ||
            (private_view && page_vma->file_node != NULL)) {
          /* Anonymous pages shared with a fork child need CoW too. Merely
           * making them writable here lets either process overwrite the
           * other's allocator state without taking a copy-on-write fault.
           * Recheck references even after a prior PROT_NONE/READ transition,
           * which may have removed the PTE's old CoW marker. */
          new_flags = (new_flags & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
        }
      }
      if (was_mlocked)
        new_flags |= PAGE_FLAG_MLOCKED;
      if (was_refault)
        new_flags |= PAGE_FLAG_REFAULT;
      if (pkey >= 0)
        new_flags |= page_flag_pkey((uint8_t)pkey);
      else
        new_flags |= (old_entry & PAGE_FLAG_PKEY_MASK);

      if (!special_leaf) {
        /* Existing 4 KB leaves already have permissive parent entries from
         * their original map, so update in place. Keep cache attributes and
         * hardware A/D state while changing only the requested protections. */
        uint64_t new_entry = (old_entry & PAGE_MASK) | new_flags |
                             PAGE_FLAG_PRESENT |
                             (old_entry & (PAGE_FLAG_A | PAGE_FLAG_D |
                                           PAGE_FLAG_PWT | PAGE_FLAG_PCD |
                                           PAGE_FLAG_PAT));
        if (((old_entry ^ new_entry) & ~(PAGE_FLAG_A | PAGE_FLAG_D)) != 0) {
          *old_leaf = new_entry;
          if (touched_pages++ == 0)
            touched_va = va;
        }
        va += PAGE_SIZE;
        continue;
      }

      bool changed = false;
      if (!vmm_map_page_locked(pml4, va, PAGE_ALIGN_DOWN(phys), new_flags,
                               &changed)) {
        ok = false;
        break;
      }
      if (changed && touched_pages++ == 0)
        touched_va = va;
      va += PAGE_SIZE;
    }

    if (ok) {
      // Publish each bounded range's VMA permissions while the same mm lock
      // still excludes concurrent faults and mapping changes.
      vma_mprotect_pkey(&current->mm->vmas, batch_start, batch_end, prot, pkey);
      vma_merge_range(&current->mm->vmas, batch_start, batch_end);
    }

    // Deferred requests live in a per-CPU queue. Pin this thread across the
    // unlock-to-drain window so a timer tick cannot migrate it and strand the
    // queue on the CPU that performed the page-table writes.
    __kpi_preempt_disable();
    if (touched_pages == 1)
      tlb_flush_deferred(touched_va, (uint64_t)pml4);
    else if (touched_pages > 1)
      tlb_flush_deferred_context((uint64_t)pml4);
    vmm_lock_release();
    spinlock_release(&current->mm->lock);

    // The VMM lock's automatic drain sees IF=0 while mm->lock is held and
    // deliberately defers remote waits. Drain now that peers can take IPIs;
    // one address-space flush covers the whole batch's changed PTEs.
    if (touched_pages != 0)
      (void)tlb_flush_deferred_drain();
    __kpi_preempt_enable();
    if (!ok)
      return E_NOMEM;

    batch_start = batch_end;
  }

  return 0;
}
