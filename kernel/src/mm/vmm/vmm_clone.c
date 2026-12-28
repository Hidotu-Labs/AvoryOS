#include <ascension/mm/devframe.h>
#include <ascension/mm/zram.h>
#include "../lib/string.h"
#include "../lock/spinlock.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <stddef.h>
#include <stdint.h>

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

/* Share a private 2 MB huge page via Copy-On-Write without splitting it into
 * 512 4 KB page tables. Marks the huge PDE read-only + COW and increments the
 * PMM refcount on all 512 constituent 4 KB frames. Preserves 2 MB TLB reach
 * and avoids page-table allocations. */
static void clone_share_huge_cow(uint64_t *src_pde, uint64_t *dst_pde,
                                 size_t *cow_count) {
  uint64_t huge_phys = *src_pde & PAGE_MASK;
  uint64_t attrs = *src_pde & ~PAGE_MASK;
  if (attrs & PAGE_FLAG_RW) {
    attrs = (attrs & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
    *src_pde = huge_phys | attrs;
    if (cow_count)
      (*cow_count)++;
  }
  *dst_pde = huge_phys | (attrs & ~PAGE_FLAG_MLOCKED);
  for (size_t p = 0; p < 512; p++)
    pmm_incref((void *)(huge_phys + p * PAGE_SIZE));
}

static uint64_t *clone_table(uint64_t *src_table_phys, int level, size_t start,
                             size_t end) {
  void *new_table_phys = pmm_alloc();
  if (!new_table_phys)
    return NULL;

  uint64_t *new_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_table_phys);
  uint64_t *src_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)src_table_phys);

  for (size_t i = 0; i < 512; i++)
    new_virt[i] = 0;

  for (size_t i = start; i < end; i++) {
    if (level == 1 && zram_pte_slot(src_virt[i])) {
      if (!zram_slot_get(zram_pte_slot(src_virt[i]))) return NULL;
      new_virt[i] = src_virt[i];
      continue;
    }
    if (!(src_virt[i] & PAGE_FLAG_PRESENT))
      continue;
    if (!(src_virt[i] & PAGE_FLAG_USER))
      continue; // skip kernel / Limine mappings

    if (src_virt[i] & PAGE_FLAG_PS) {
      // 2MB huge page at level 2: CoW for managed memory, or copy for unmanaged.
      if (level == 2) {
        if (pmm_is_managed(src_virt[i] & PAGE_MASK)) {
          clone_share_huge_cow(&src_virt[i], &new_virt[i], NULL);
        } else {
          void *new_huge = pmm_alloc_huge_page();
          if (new_huge) {
            pmm_mark_anon(new_huge, 512);
            uint64_t src_huge_phys = src_virt[i] & PAGE_MASK;
            memcpy(PHYS_TO_VIRT((uint64_t)new_huge),
                   PHYS_TO_VIRT(src_huge_phys),
                   2ULL * 1024 * 1024);
            new_virt[i] = ((uint64_t)new_huge & PAGE_MASK) |
                          (src_virt[i] & ~PAGE_MASK & ~PAGE_FLAG_MLOCKED);
          } else {
            void *pt_phys = pmm_alloc();
            if (!pt_phys)
              return NULL;
            uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pt_phys);
            memset(pt_virt, 0, PAGE_SIZE);
            uint64_t src_huge_phys = src_virt[i] & PAGE_MASK;
            uint64_t pte_flags = (src_virt[i] & ~PAGE_MASK &
                                  ~(PAGE_FLAG_PS | PAGE_FLAG_MLOCKED)) |
                                 PAGE_FLAG_PRESENT;
            for (size_t p = 0; p < 512; p++) {
              void *new_p = pmm_alloc();
              if (!new_p)
                return NULL;
              pmm_mark_anon(new_p, 1);
              memcpy(PHYS_TO_VIRT((uint64_t)new_p),
                     PHYS_TO_VIRT(src_huge_phys + p * PAGE_SIZE),
                     PAGE_SIZE);
              pt_virt[p] = ((uint64_t)new_p & PAGE_MASK) | pte_flags;
            }
            new_virt[i] = ((uint64_t)pt_phys & PAGE_MASK) | PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_USER;
          }
        }
      }
      continue;
    }

    if (level == 1) {
      uint64_t phys = src_virt[i] & PAGE_MASK;
      if (vmm_is_vdso_frame(phys)) {
        new_virt[i] = src_virt[i];
        continue;
      }
      // Leaf: allocate a fresh page and copy content.
      void *new_page_phys = pmm_alloc();
      if (!new_page_phys)
        return NULL;
      pmm_mark_anon(new_page_phys, 1);

      uint64_t *dst64 = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_page_phys);
      uint64_t *src64 = (uint64_t *)PHYS_TO_VIRT(phys);
      for (size_t w = 0; w < 512; w++)
        dst64[w] = src64[w];

      new_virt[i] =
          ((uint64_t)new_page_phys & PAGE_MASK) |
          (src_virt[i] & ~PAGE_MASK & ~PAGE_FLAG_MLOCKED);
    } else {
      uint64_t *child_src_phys = (uint64_t *)(src_virt[i] & PAGE_MASK);
      uint64_t *child_new_phys = clone_table(child_src_phys, level - 1, 0, 512);
      if (!child_new_phys)
        return NULL;

      new_virt[i] =
          ((uint64_t)child_new_phys & PAGE_MASK) | (src_virt[i] & ~PAGE_MASK);
    }
  }

  return (uint64_t *)new_table_phys;
}

// Return the VMA containing `vaddr`, using a one-entry cache.  The page walk
// visits leaf pages in ascending address order, so consecutive pages almost
// always fall in the same VMA; caching the last hit avoids an AVL lookup for
// every single mapped page.
static struct vma *find_vma_cached(struct vma_list *vmas, uint64_t vaddr,
                                   struct vma **cache) {
  if (*cache && vaddr >= (*cache)->start && vaddr < (*cache)->end)
    return *cache;
  struct vma *found = vma_find(vmas, vaddr);
  if (found)
    *cache = found;
  return found;
}

/* Only native, full file-cache pages carry REFAULT. Neither a clear hardware
 * dirty bit nor a file-backed VMA proves this: private copies retain their
 * contents across fork even after mprotect makes them read-only. */
bool vmm_pte_can_refault(uint64_t pte, struct vma *vma, uint64_t vaddr) {
  if (!(pte & PAGE_FLAG_REFAULT) || (pte & PAGE_FLAG_RW) || !vma ||
      !(vma->flags & MAP_PRIVATE) ||
      (vma->flags & (MAP_SHARED | MAP_ANONYMOUS | MAP_SYSV_SHM)) ||
      !vma->file_node || vma->linux_vma || (vma->offset & 0xFFFULL))
    return false;
  uint64_t page_offset = vaddr - vma->start;
  uint64_t file_size = vma->file_size ? vma->file_size : vma->end - vma->start;
  return page_offset < file_size && file_size - page_offset >= 4096;
}

static bool clone_alloc_table(uint64_t **table_phys) {
  if (*table_phys)
    return true;
  *table_phys = pmm_alloc();
  if (!*table_phys)
    return false;
  memset(PHYS_TO_VIRT((uint64_t)*table_phys), 0, 4096);
  return true;
}

/* A writable private page has one reference, its PTE. More means that a driver
 * or another thread's I/O holds the frame, so the parent has to keep it: give
 * the child a copy. Everything else is shared copy-on-write. */
static bool fork_must_copy(uint64_t entry, bool copy_pinned) {
  return copy_pinned && (entry & PAGE_FLAG_RW) &&
         pmm_get_ref((void *)(entry & PAGE_MASK)) > 1;
}

static bool fork_must_copy_huge(uint64_t entry, bool copy_pinned) {
  return copy_pinned && (entry & PAGE_FLAG_RW) &&
         vmm_huge_frames_shared(entry & PAGE_MASK & ~0x1FFFFFULL);
}

/* Share a run of private pages with the child as CoW: neighbouring PTEs of one
 * VMA whose frames are contiguous in either direction (the per-CPU page cache
 * hands frames out in descending order). Takes all the references at once.
 * Returns the number of entries handled; 0 sends the entry to the general path,
 * which also deals with every special kind of page. */
static size_t clone_private_run(uint64_t *src, size_t i, size_t end,
                                uint64_t base_addr, struct vma_list *vmas,
                                struct vma **vma_cache, bool copy_pinned,
                                size_t *cow_count, uint64_t **new_table_out) {
  const uint64_t need = PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
  const uint64_t test = need | PAGE_FLAG_PS | PAGE_FLAG_REFAULT;
  uint64_t pte = src[i];
  if ((pte & test) != need)
    return 0;
  uint64_t first = pte & PAGE_MASK;
  if (vmm_is_vdso_frame(first) || !pmm_is_managed(first))
    return 0;
  struct vma *vma = find_vma_cached(vmas, base_addr | (i << 12), vma_cache);
  if (!vma || (vma->flags & MAP_SHARED))
    return 0;
  uint64_t vma_last = (vma->end - base_addr) >> 12;
  if (vma_last < end)
    end = vma_last;

  if (fork_must_copy(pte, copy_pinned))
    return 0;

  size_t n = 1;
  uint64_t step = 0;
  for (; i + n < end; n++) {
    uint64_t next = src[i + n];
    uint64_t phys = next & PAGE_MASK;
    if ((next & test) != need || vmm_is_vdso_frame(phys) ||
        !pmm_is_managed(phys) || fork_must_copy(next, copy_pinned))
      break;
    uint64_t delta = phys - (src[i + n - 1] & PAGE_MASK);
    if (n == 1 && (delta == PAGE_SIZE || delta == -(uint64_t)PAGE_SIZE))
      step = delta;
    if (!step || delta != step)
      break;
  }

  if (!clone_alloc_table(new_table_out))
    return 0;
  uint64_t lowest = step == -(uint64_t)PAGE_SIZE
                        ? first - (n - 1) * PAGE_SIZE : first;
  if (!pmm_incref_range(lowest, n))
    return 0;
  uint64_t *dst = PHYS_TO_VIRT((uint64_t)*new_table_out);
  for (size_t k = i; k < i + n; k++) {
    uint64_t entry = src[k];
    if (entry & PAGE_FLAG_RW) {
      entry = (entry & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
      src[k] = entry;
      if (cow_count)
        (*cow_count)++;
    }
    dst[k] = entry & ~PAGE_FLAG_MLOCKED;
  }
  return n;
}

static bool clone_table_vma(uint64_t *src_table_phys, int level,
                            size_t start, size_t end,
                            struct vma_list *vmas, uint64_t base_addr,
                            size_t *cow_count, struct vma **vma_cache,
                            bool copy_pinned, uint64_t **new_table_out) {
  *new_table_out = NULL;
  /* Leaf tables are allocated only for the first retained PTE. A table of
   * entirely reconstructible file pages costs no child table or frame refs. */
  if (level != 1 && !clone_alloc_table(new_table_out))
    return false;

  uint64_t *new_virt = *new_table_out
                           ? PHYS_TO_VIRT((uint64_t)*new_table_out) : NULL;
  uint64_t *src_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)src_table_phys);

  for (size_t i = start; i < end; i++) {
    if (level == 1) {
      size_t run = clone_private_run(src_virt, i, end, base_addr, vmas,
                                     vma_cache, copy_pinned, cow_count,
                                     new_table_out);
      if (run) {
        i += run - 1;
        continue;
      }
    }
    if (level == 1 && zram_pte_slot(src_virt[i])) {
      if (!clone_alloc_table(new_table_out)) return false;
      new_virt = PHYS_TO_VIRT((uint64_t)*new_table_out);
      if (!zram_slot_get(zram_pte_slot(src_virt[i]))) return false;
      new_virt[i] = src_virt[i];
      continue;
    }
    if (!(src_virt[i] & PAGE_FLAG_PRESENT))
      continue;
    if (!(src_virt[i] & PAGE_FLAG_USER))
      continue;

    if (src_virt[i] & PAGE_FLAG_PS) {
      if (level == 2) {
        uint64_t child_base = base_addr | ((uint64_t)i << 21);
        struct vma *hv = find_vma_cached(vmas, child_base, vma_cache);
        if (hv && (hv->flags & MAP_SHARED)) {
          new_virt[i] = src_virt[i] & ~PAGE_FLAG_MLOCKED;
        } else if (pmm_is_managed(src_virt[i] & PAGE_MASK) &&
                   !fork_must_copy_huge(src_virt[i], copy_pinned)) {
          clone_share_huge_cow(&src_virt[i], &new_virt[i], cow_count);
        } else {
          void *new_huge = pmm_alloc_huge_page();
          if (new_huge) {
            pmm_mark_anon(new_huge, 512);
            uint64_t src_huge_phys = src_virt[i] & PAGE_MASK;
            memcpy(PHYS_TO_VIRT((uint64_t)new_huge),
                   PHYS_TO_VIRT(src_huge_phys),
                   2ULL * 1024 * 1024);
            new_virt[i] = ((uint64_t)new_huge & PAGE_MASK) |
                          (src_virt[i] & ~PAGE_MASK & ~PAGE_FLAG_MLOCKED);
          } else {
            void *pt_phys = pmm_alloc();
            if (!pt_phys)
              return false;
            uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pt_phys);
            memset(pt_virt, 0, PAGE_SIZE);
            new_virt[i] = ((uint64_t)pt_phys & PAGE_MASK) |
                          PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_USER;
            uint64_t src_huge_phys = src_virt[i] & PAGE_MASK;
            uint64_t pte_flags = (src_virt[i] & ~PAGE_MASK &
                                  ~(PAGE_FLAG_PS | PAGE_FLAG_MLOCKED)) |
                                 PAGE_FLAG_PRESENT;
            for (size_t p = 0; p < 512; p++) {
              void *new_p = pmm_alloc();
              if (!new_p)
                return false;
              memcpy(PHYS_TO_VIRT((uint64_t)new_p),
                     PHYS_TO_VIRT(src_huge_phys + p * PAGE_SIZE),
                     PAGE_SIZE);
              pt_virt[p] = ((uint64_t)new_p & PAGE_MASK) | pte_flags;
            }
          }
        }
      }
      continue;
    }

    if (level == 1) {
      uint64_t page_vaddr = base_addr | (i << 12);
      uint64_t phys = src_virt[i] & PAGE_MASK;

      struct vma *pvma = find_vma_cached(vmas, page_vaddr, vma_cache);
      bool shared = pvma && (pvma->flags & MAP_SHARED);

      if (!vmm_is_vdso_frame(phys) &&
          vmm_pte_can_refault(src_virt[i], pvma, page_vaddr))
        continue;
      if (!clone_alloc_table(new_table_out))
        return false;
      new_virt = PHYS_TO_VIRT((uint64_t)*new_table_out);

      if (vmm_is_vdso_frame(phys) || shared) {
        // Shared/vDSO: alias the physical frame.  Cache-backed and direct
        // file-backed shared mappings carry one PMM reference per PTE, so the
        // child's copy needs its own; device-backed frames are owned by their
        // backing object.
        bool shared_refs = shared && (pvma->flags & (MAP_PAGECACHE | MAP_SYSV_SHM));
        if (shared && !shared_refs) {
          vfs_node_t *fnode = (vfs_node_t *)pvma->file_node;
          shared_refs = fnode && fnode->mmap_shared_pmm_refs &&
                        !pvma->linux_vma;
        }
        if (shared_refs && pmm_is_managed(phys))
          pmm_incref((void *)phys);
        new_virt[i] = src_virt[i] & ~PAGE_FLAG_MLOCKED;
        devframe_pte_install(page_vaddr, phys);
      } else if (pmm_is_managed(phys) &&
                 fork_must_copy(src_virt[i], copy_pinned)) {
        void *copy = pmm_alloc();
        if (!copy)
          return false;
        pmm_mark_anon(copy, 1);
        memcpy(PHYS_TO_VIRT((uint64_t)copy), PHYS_TO_VIRT(phys), PAGE_SIZE);
        new_virt[i] = ((uint64_t)copy & PAGE_MASK) |
                      (src_virt[i] & ~(PAGE_MASK | PAGE_FLAG_MLOCKED |
                                       PAGE_FLAG_COW | PAGE_FLAG_REFAULT));
      } else {
        // Private: CoW — mark both sides read-only and bump the refcount.
        if (pmm_is_managed(phys)) {
          if (src_virt[i] & PAGE_FLAG_RW) {
            src_virt[i] &= ~PAGE_FLAG_RW;
            src_virt[i] |= PAGE_FLAG_COW;
            if (cow_count)
              (*cow_count)++;
          }
          pmm_incref((void *)phys);
        }
        new_virt[i] = src_virt[i] & ~PAGE_FLAG_MLOCKED;
        devframe_pte_install(page_vaddr, phys);
      }
    } else {
      int shift = 12 + 9 * (level - 1);
      uint64_t child_base = base_addr | ((uint64_t)i << shift);

      uint64_t *child_src_phys = (uint64_t *)(src_virt[i] & PAGE_MASK);
      uint64_t *child_new_phys = NULL;
      bool child_ok = clone_table_vma(
          child_src_phys, level - 1, 0, 512, vmas, child_base, cow_count,
          vma_cache, copy_pinned, &child_new_phys);
      if (child_new_phys) {
        new_virt[i] = ((uint64_t)child_new_phys & PAGE_MASK) |
                      (src_virt[i] & ~PAGE_MASK);
      }
      if (!child_ok)
        return false;
    }
  }

  return true;
}

uint64_t vmm_clone_user_mappings(uint64_t *src_pml4_phys) {
  vmm_lock_acquire_for(src_pml4_phys, 0);

  void *new_pml4_phys = pmm_alloc();
  if (!new_pml4_phys) {
    vmm_lock_release();
    return 0;
  }

  uint64_t *new_pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_pml4_phys);
  uint64_t *src_pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)src_pml4_phys);

  for (size_t i = 0; i < 512; i++)
    new_pml4_virt[i] = 0;

  // Deep-copy user half (0-255).
  for (size_t i = 0; i < 256; i++) {
    if (!(src_pml4_virt[i] & PAGE_FLAG_PRESENT))
      continue;
    if (!(src_pml4_virt[i] & PAGE_FLAG_USER))
      continue;

    uint64_t *child_src_phys = (uint64_t *)(src_pml4_virt[i] & PAGE_MASK);
    uint64_t *child_new_phys = clone_table(child_src_phys, 3, 0, 512);
    if (!child_new_phys) {
      vmm_lock_release();
      return 0;
    }

    new_pml4_virt[i] = ((uint64_t)child_new_phys & PAGE_MASK) |
                       (src_pml4_virt[i] & ~PAGE_MASK);
  }

  // Shallow-copy the canonical kernel half (256-511), rather than copying it
  // from the parent.  A parent with a missing higher-half root entry (for
  // example, the HHDM slot used by xAPIC EOI) must not propagate that hole to
  // every child forked from it.
  uint64_t *kernel_pml4_virt =
      (uint64_t *)PHYS_TO_VIRT((uint64_t)vmm_get_kernel_pml4());
  for (size_t i = 256; i < 512; i++)
    new_pml4_virt[i] = __atomic_load_n(&kernel_pml4_virt[i], __ATOMIC_ACQUIRE);

  tlb_flush_deferred_context((uint64_t)src_pml4_phys);
  vmm_lock_release();
  return (uint64_t)new_pml4_phys;
}

uint64_t vmm_clone_user_mappings_vma(uint64_t *src_pml4_phys,
                                     struct vma_list *vmas) {
  return vmm_clone_for_fork(src_pml4_phys, vmas, false);
}

uint64_t vmm_clone_for_fork(uint64_t *src_pml4_phys, struct vma_list *vmas,
                            bool copy_pinned) {
  vmm_lock_acquire_for(src_pml4_phys, 0);

  void *new_pml4_phys = pmm_alloc();
  if (!new_pml4_phys) {
    vmm_lock_release();
    return 0;
  }

  uint64_t *new_pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_pml4_phys);
  uint64_t *src_pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)src_pml4_phys);

  for (size_t i = 0; i < 512; i++)
    new_pml4_virt[i] = 0;

  size_t cow_count = 0;
  struct vma *vma_cache = NULL;

  // Clone user half with VMA awareness. Keep partial child tables linked to
  // the new PML4 so an allocation failure can unwind the entire tree.
  bool clone_ok = true;
  for (size_t i = 0; i < 256; i++) {
    if (!(src_pml4_virt[i] & PAGE_FLAG_PRESENT))
      continue;
    if (!(src_pml4_virt[i] & PAGE_FLAG_USER))
      continue;

    uint64_t base_addr = (uint64_t)i << 39;
    // Sign-extend if bit 47 is set (canonical address).
    if (base_addr & (1ULL << 47))
      base_addr |= 0xFFFF000000000000ULL;

    uint64_t *child_src_phys = (uint64_t *)(src_pml4_virt[i] & PAGE_MASK);
    uint64_t *child_new_phys = NULL;
    bool child_ok = clone_table_vma(
        child_src_phys, 3, 0, 512, vmas, base_addr, &cow_count, &vma_cache,
        copy_pinned, &child_new_phys);
    if (child_new_phys)
      new_pml4_virt[i] = ((uint64_t)child_new_phys & PAGE_MASK) |
                         (src_pml4_virt[i] & ~PAGE_MASK);
    if (!child_ok) {
      clone_ok = false;
      break;
    }
  }

  if (!clone_ok) {
    /* The partial tree is linked to this PML4, so teardown can release every
     * table, private-page reference, and shared page-cache reference acquired
     * so far. Flush the parent's CoW context before returning as well. */
    if (cow_count > 0)
      tlb_flush_deferred_context((uint64_t)src_pml4_phys);
    vmm_lock_release();
    vmm_free_user_pages_vma((uint64_t)new_pml4_phys, vmas);
    return 0;
  }

  // Keep the kernel half anchored to the canonical kernel page table so a
  // missing parent entry cannot be inherited by the child.
  uint64_t *kernel_pml4_virt =
      (uint64_t *)PHYS_TO_VIRT((uint64_t)vmm_get_kernel_pml4());
  for (size_t i = 256; i < 512; i++)
    new_pml4_virt[i] = __atomic_load_n(&kernel_pml4_virt[i], __ATOMIC_ACQUIRE);

  // If any pages were converted to CoW, invalidate the parent's address-space
  // context once instead of sending thousands of per-page IPIs or flushing
  // unrelated address spaces on every CPU.
  if (cow_count > 0) {
    /* Requested, not waited for: vmm_lock is still held here, and every target
     * reaches its page fault handler through that lock.  The context flush is
     * issued from vmm_lock_release(), a few instructions later on this core. */
    tlb_flush_deferred_context((uint64_t)src_pml4_phys);
  }

  vmm_lock_release();
  return (uint64_t)new_pml4_phys;
}


uint64_t *vmm_create_pml4(void) {
  // Lock-free: the new table is invisible to every other CPU until the caller
  // switches CR3 to it, so there is nothing to serialize against.  Taking
  // vmm_lock here used to cost 40-60 us per execve (TSC execve_pml4_create):
  // not the sub-microsecond alloc+copy, but spinning behind the fault storm
  // on other cores plus the deferred-shootdown drain vmm_lock_release()
  // performs.  pmm_alloc() is independently thread-safe (the fault path
  // allocates outside vmm_lock too).
  //
  // The kernel half (256..511) is copied with atomic loads.  Each entry read
  // is a single 8-byte load, so a concurrent kernel-half writer (which always
  // holds vmm_lock) cannot tear an entry; at worst this snapshot misses a
  // mapping installed concurrently.  In practice the kernel half is stable
  // after boot (fb_map_wc() runs before APs/userland exist), and every
  // runtime driver mapping goes through process VMAs, not the kernel half.
  void *new_pml4_phys = pmm_alloc();
  if (!new_pml4_phys)
    return NULL;

  uint64_t *new_pml4_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)new_pml4_phys);

  // Blank user half.
  for (size_t i = 0; i < 256; i++)
    new_pml4_virt[i] = 0;

  // Shared kernel half.
  uint64_t *src_pml4_virt =
      (uint64_t *)PHYS_TO_VIRT((uint64_t)vmm_get_kernel_pml4());
  if (!src_pml4_virt) {
    pmm_free(new_pml4_phys);
    return NULL;
  }
  for (size_t i = 256; i < 512; i++)
    new_pml4_virt[i] = __atomic_load_n(&src_pml4_virt[i], __ATOMIC_ACQUIRE);

  return (uint64_t *)new_pml4_phys;
}
