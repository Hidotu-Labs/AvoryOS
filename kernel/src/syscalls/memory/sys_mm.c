#include "sys_mm_internal.h"
/* Linux user-space pthread stack hint, stored verbatim in vma.flags. */
#define MAP_STACK 0x20000
#define PML4_PHYS_TO_VIRT(p) ((uint64_t *)(((uint64_t)(p)) + HHDM_OFFSET))

uint64_t build_page_flags(uint64_t prot) {
  // PROT_NONE → no flags at all (page must stay non-present).
  // On x86-64 there is no "read disable" bit; PRESENT alone grants reads.
  if ((prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == PROT_NONE)
    return 0;

  uint64_t flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
  if (prot & PROT_WRITE)
    flags |= PAGE_FLAG_RW;
  if (!(prot & PROT_EXEC))
    flags |= PAGE_FLAG_NX;
  return flags;
}

/* Lowest free range of the mmap area, or 0. An i386 program that has filled it
 * also gets the space above its heap, less 64 MiB for brk() to grow into.
 * Caller holds mm->lock. */
uint64_t mmap_find_gap(struct mm_struct *mm, uint64_t len) {
  uint64_t va = vma_find_gap(&mm->vmas, len, MMAP_REGION_BASE,
                             MMAP_REGION_LIMIT);
  if (!va && mm->compat32)
    va = vma_find_gap(&mm->vmas, len,
                      PAGE_ALIGN_UP(mm->brk_current) + 0x4000000ULL,
                      ELF32_MMAP_BASE);
  return va;
}

// INTERNAL HELPERS

static void safe_unmap_and_free(uint64_t *pml4, uint64_t va, uint64_t phys,
                                bool free_phys, const char *ctx) {
  (void)ctx;
  // Step 1: remove the PTE.  After this the frame is unreachable via this VA.
  vmm_unmap_page(pml4, va);

  /* Step 2: wait for every CPU that could have cached the old translation
   * before recycling the frame.  vmm_unmap_page() queues its shootdown while
   * interrupts are masked; its lock-release drain can therefore do only the
   * local invalidation and leave remote acknowledgements pending.  In that
   * case keep the frame allocated.  Leaking it is safer than letting another
   * CPU continue writing through a stale TLB entry after the PMM reuses it. */
  bool shootdown_complete = tlb_flush_deferred_drain();
  if (free_phys && phys != 0) {
    if (vmm_virt_to_phys(pml4, va) == 0) {
      if (shootdown_complete)
        pmm_free((void *)phys);
      else
        vmm_defer_frame_free((void *)phys, 1);
    }
  }
}

/* Does this process own the frame at @va (anonymous private mapping)?
 *
 * @mm_locked says whether the caller already holds mm->lock.  The VMA tree is
 * walked under that lock because another thread's mmap()/mprotect() can free
 * the very node we are reading; callers that hold the lock must not have it
 * taken again (these locks are not recursive), and callers that do not hold it
 * must not have it skipped. */
static bool range_page_is_ours(struct thread *t, uint64_t va, bool mm_locked) {
  if (!t || !t->mm)
    return false;

  bool ours;
  if (mm_locked) {
    struct vma *v = vma_find(&t->mm->vmas, va);
    ours = (v && v->fd == -1 && (v->flags & MAP_PRIVATE) &&
            (v->flags & MAP_ANONYMOUS));
  } else {
    spinlock_acquire(&t->mm->lock);
    struct vma *v = vma_find(&t->mm->vmas, va);
    ours = (v && v->fd == -1 && (v->flags & MAP_PRIVATE) &&
            (v->flags & MAP_ANONYMOUS));
    spinlock_release(&t->mm->lock);
  }
  return ours;
}

/* Generic cache views and direct private/shared views own a reference per
 * PTE (see the vfs_node flags); device-backed shared views retain the backing
 * object's ownership convention. */
static bool vma_has_file_page_refs(struct vma *v) {
  if (!v)
    return false;
  if (v->flags & (MAP_PAGECACHE | MAP_SYSV_SHM))
    return true;
  /* Linux f_op->mmap() inserts frames without PMM references, even when the
   * native node (e.g. a DRM client, for PRIME) pins its own mappings. */
  if (v->linux_vma)
    return false;
  vfs_node_t *node = (vfs_node_t *)v->file_node;
  if (!node)
    return false;
  if (v->flags & MAP_SHARED)
    return node->mmap_shared_pmm_refs;
  return (v->flags & MAP_PRIVATE) && node->mmap_private_pmm_refs;
}

static bool range_page_is_pagecache(struct thread *t, uint64_t va,
                                    bool mm_locked) {
  if (!t || !t->mm)
    return false;

  bool ours;
  if (mm_locked) {
    struct vma *v = vma_find(&t->mm->vmas, va);
    ours = vma_has_file_page_refs(v);
  } else {
    spinlock_acquire(&t->mm->lock);
    struct vma *v = vma_find(&t->mm->vmas, va);
    ours = vma_has_file_page_refs(v);
    spinlock_release(&t->mm->lock);
  }
  return ours;
}

// teardown_range:
//   Unmap [base, base+len) and free anonymous private frames.
//   Used by both MAP_FIXED pre-teardown and munmap proper.
//   Does NOT touch the VMA list — callers manage that themselves.
//
//   @mm_locked: true when the caller holds t->mm->lock. The locked path is
//   batched (VMA ownership hoisted per interval; the locked path drains after
//   each caller chunk or 128 collected frames); the unlocked path
//   keeps the old per-page behavior for callers that cannot hold mm->lock.

// Frames collected under vmm_lock; released after the deferred drain.
#define TEARDOWN_COLLECT 128

static void teardown_release_collected(uint64_t *phys, uint16_t *npages,
                                       int n) {
  bool complete = tlb_flush_deferred_drain();
  for (int i = 0; i < n; i++) {
    if (complete) {
      if (npages[i] == 1)
        pmm_free_page((void *)phys[i]);
      else
        pmm_free_pages((void *)phys[i], npages[i]);
    } else {
      vmm_defer_frame_free((void *)phys[i], npages[i]);
    }
  }
}

static void teardown_mark_dirty(vfs_node_t **nodes, uint32_t *offs, int n) {
  for (int i = 0; i < n; i++)
    vfs_cache_mark_dirty(nodes[i], offs[i]);
}

// Locked, batched teardown. Caller holds t->mm->lock (VMA tree stable).
static void teardown_range_locked(uint64_t *pml4, struct thread *t,
                                  uint64_t base, uint64_t len,
                                  bool preserve_locked) {
  uint64_t end = base + len;
  uint64_t va = base;

  uint64_t fphys[TEARDOWN_COLLECT];
  uint16_t fnpages[TEARDOWN_COLLECT];
  int nf = 0;
  vfs_node_t *dnodes[TEARDOWN_COLLECT];
  uint32_t doffs[TEARDOWN_COLLECT];
  int nd = 0;

  // Empty-table sweep ledger: at most one sweep per touched PT.
  uint64_t sweep_pt = ~(uint64_t)0; // va>>21 key of the open PT
  bool pt_dirty = false;
  uint64_t sweep_rep = 0; // representative VA inside the open PT

  // VMA ownership cache: one lookup per interval instead of two per page.
  struct vma *cv = NULL;
  uint64_t cv_end = base;
  bool ours = false, pagecache = false, shared_pc = false;

  vmm_lock_acquire_for(pml4, base);
  // Flush collected frames + sweep the open PT. Drops and re-takes vmm_lock
  // around the drain (the drain must run off-lock).
  while (va < end) {
    if (va >= cv_end) {
      cv = vma_find(&t->mm->vmas, va);
      if (cv) {
        cv_end = cv->end;
        ours = ((cv->flags & MAP_PRIVATE) &&
                ((cv->flags & MAP_ANONYMOUS) || (cv->fd == -1 && !cv->file_node)));
        pagecache = vma_has_file_page_refs(cv) || (cv->flags & MAP_PRIVATE);
        shared_pc = ((cv->flags & (MAP_PAGECACHE | MAP_SHARED)) ==
                     (MAP_PAGECACHE | MAP_SHARED)) &&
                    cv->file_node != NULL;
      } else {
        // Gap: unmap without freeing; re-evaluate on the next page. Gaps
        // are rare in teardown ranges, so one lookup per gap page is fine.
        cv_end = va + PAGE_SIZE;
        ours = false;
        pagecache = false;
        shared_pc = false;
      }
    }

    /* MADV_DONTNEED cannot discard pages protected by mlock or MAP_LOCKED.
     * Keep their PTEs and backing references intact. munmap still tears them
     * down normally because it passes preserve_locked=false. */
    uint64_t *leaf_entry = (preserve_locked || shared_pc)
                               ? vmm_get_leaf_entry_ptr(pml4, va)
                               : NULL;
    if (preserve_locked &&
        ((cv && (cv->flags & MAP_LOCKED)) ||
         (leaf_entry && (*leaf_entry & PAGE_FLAG_MLOCKED)))) {
      va += PAGE_SIZE;
      continue;
    }

    vfs_node_t *dirty_node = NULL;
    uint32_t dirty_off = 0;
    if (shared_pc && leaf_entry && (*leaf_entry & PAGE_FLAG_PRESENT) &&
        !(*leaf_entry & PAGE_FLAG_PS) && (*leaf_entry & PAGE_FLAG_D)) {
      vfs_node_t *backing = vfs_backing_node((vfs_node_t *)cv->file_node);
      if (backing && vfs_node_is_alive(backing)) {
        uint64_t foff = cv->offset + (va - cv->start);
        if (foff <= UINT32_MAX) {
          dirty_node = backing;
          dirty_off = (uint32_t)foff;
        }
      }
    }

    uint64_t frame = 0;
    vmm_unmap_kind_t kind = vmm_unmap_page_locked(pml4, va, &frame);
    if (kind == VMM_UNMAP_4K) {
      if (dirty_node) {
        dnodes[nd] = dirty_node;
        doffs[nd] = dirty_off;
        nd++;
      }
      uint64_t ptk = va >> 21;
      if (ptk != sweep_pt) {
        if (pt_dirty)
          vmm_free_empty_tables(pml4, sweep_rep);
        sweep_pt = ptk;
        pt_dirty = false;
      }
      pt_dirty = true;
      sweep_rep = va;
      if ((ours || pagecache) && frame != 0 && pmm_is_managed(frame)) {
        fphys[nf] = frame;
        fnpages[nf] = 1;
        nf++;
      }
      va += PAGE_SIZE;
    } else if (kind == VMM_UNMAP_HOLE) {
      /* Jump over the rest of the hole instead of walking all four levels
       * again for every 4 KB of it: a loader's MAP_FIXED over a 165 MB
       * reservation, or its munmap, was ~40k walks of absent tables. */
      va = vmm_next_populated_locked(pml4, va + PAGE_SIZE, end);
    } else {
      // 2 MB PDE. Bulk-release only the whole-block-owned case inline (the
      // same rule as the old per-page path); anything else is rare enough
      // for the slow path below.
#define HUGE_2MB (2ULL * 1024 * 1024)
      uint64_t block = va & ~(HUGE_2MB - 1);
      uint64_t block_end = block + HUGE_2MB;
#undef HUGE_2MB
      if (va == block && block_end <= end && ours) {
        uint64_t huge_base = 0;
        vmm_unmap_huge_locked(pml4, va, &huge_base);
        if (pt_dirty) {
          vmm_free_empty_tables(pml4, sweep_rep);
          pt_dirty = false;
        }
        sweep_pt = ~(uint64_t)0;
        if (huge_base != 0) {
          fphys[nf] = huge_base;
          fnpages[nf] = 512;
          nf++;
        }
        va = block_end;
        // Fall through to the capacity check below.
      } else {
        // Partial/shared huge mapping: split it on the slow path, then
        // resume the batch on 4 KB granularity.
        if (pt_dirty) {
          vmm_free_empty_tables(pml4, sweep_rep);
          pt_dirty = false;
        }
        sweep_pt = ~(uint64_t)0;
        vmm_lock_release();
        teardown_mark_dirty(dnodes, doffs, nd);
        nd = 0;
        teardown_release_collected(fphys, fnpages, nf);
        nf = 0;
        vmm_drain_deferred_work();
        if (!vmm_split_huge_page(pml4, va)) {
          // OOM: keep the mapping intact rather than free live frames.
          va += PAGE_SIZE;
        }
        // Re-resolve the VMA interval (split does not touch VMAs, but the
        // lock was dropped and another thread may have edited the tree).
        cv_end = va;
        vmm_lock_acquire_for(pml4, va);
        continue;
      }
    }

    if (nf >= TEARDOWN_COLLECT || nd >= TEARDOWN_COLLECT) {
      if (pt_dirty) {
        vmm_free_empty_tables(pml4, sweep_rep);
        pt_dirty = false;
      }
      sweep_pt = ~(uint64_t)0;
      vmm_lock_release();
      teardown_mark_dirty(dnodes, doffs, nd);
      nd = 0;
      teardown_release_collected(fphys, fnpages, nf);
      nf = 0;
      vmm_drain_deferred_work();
      // VMA tree may have changed while mm->lock was... (it wasn't: the
      // caller holds mm->lock throughout. Only vmm_lock was dropped, so
      // the interval cache stays valid.)
      vmm_lock_acquire_for(pml4, va);
    }
  }
  if (pt_dirty)
    vmm_free_empty_tables(pml4, sweep_rep);
  vmm_lock_release();

  teardown_mark_dirty(dnodes, doffs, nd);
  teardown_release_collected(fphys, fnpages, nf);
  // Release page-table frames parked by the sweep above.
  vmm_drain_deferred_work();
}
void teardown_range(uint64_t *pml4, struct thread *t, uint64_t base,
                           uint64_t len, bool mm_locked, const char *ctx) {
  (void)ctx;
  if (len == 0)
    return;
  if (mm_locked) {
    teardown_range_locked(pml4, t, base, len,
                          ctx && strcmp(ctx, "madvise DONTNEED") == 0);
    return;
  }
  uint64_t end = base + len;

  for (uint64_t va = base; va < end; va += PAGE_SIZE) {
    uint64_t phys = vmm_virt_to_phys(pml4, va);
    if (phys == 0)
      continue; // Already unmapped, nothing to do.

    phys = PAGE_ALIGN_DOWN(phys); // Strip low flag bits VMM may leave set.

    // Detect a 2 MB PS-bit huge page: the VA is 2MB-aligned and phys is
    // the base of the huge block (no intra-page offset).
#define HUGE_2MB (2ULL * 1024 * 1024)
    if (vmm_is_huge_page(pml4, va)) {
      uint64_t block = va & ~(HUGE_2MB - 1);
      uint64_t block_end = block + HUGE_2MB;

      /* Bulk release only when the whole 2 MB block is going away *and* we own
       * the frames in it.  vmm_unmap_page() releases all 512 frames without
       * asking anybody, so a file-backed or MAP_SHARED huge mapping has to go
       * down the split path below and be released page by page with
       * free_phys == false. */
      if (va == block && block_end <= end &&
          range_page_is_ours(t, va, mm_locked)) {
        // vmm_unmap_page clears the PDE and frees all 512 constituent frames
        // via pmm_free_pages in one shot.  Skip forward past the sub-page VAs
        // we just released.
        vmm_unmap_page(pml4, va);
        va = block_end - PAGE_SIZE;
        continue;
      }

      /* Only part of the huge mapping is inside [base, end).  Clearing the PDE
       * here would release frames the caller still owns - munmap(base + 0x1000,
       * 0x1000) used to hand 2 MB back to the PMM while the process kept using
       * it, and those frames were then handed to somebody else.  Split the
       * block into 4 KB pages and let the per-page path below free just the
       * requested ones. */
      if (!vmm_split_huge_page(pml4, va))
        continue; // OOM: keep the mapping intact rather than free live frames
    }
#undef HUGE_2MB

    vfs_node_t *dirty_node = NULL;
    uint32_t dirty_off = 0;
    if (t && t->mm) {
      spinlock_acquire(&t->mm->lock);
      struct vma *v = vma_find(&t->mm->vmas, va);
      if (v && ((v->flags & (MAP_PAGECACHE | MAP_SHARED)) ==
                (MAP_PAGECACHE | MAP_SHARED)) &&
          v->file_node) {
        uint64_t foff = v->offset + (va - v->start);
        vfs_node_t *backing = vfs_backing_node((vfs_node_t *)v->file_node);
        if (foff <= UINT32_MAX && backing && vfs_node_is_alive(backing)) {
          vmm_lock_acquire_for(pml4, va);
          uint64_t *leaf = vmm_get_leaf_entry_ptr(pml4, va);
          if (leaf && (*leaf & PAGE_FLAG_PRESENT) &&
              !(*leaf & PAGE_FLAG_PS) && (*leaf & PAGE_FLAG_D)) {
            vfs_node_ref(backing);
            dirty_node = backing;
            dirty_off = (uint32_t)foff;
          }
          vmm_lock_release();
        }
      }
      spinlock_release(&t->mm->lock);
    }
    if (dirty_node) {
      vfs_cache_mark_dirty(dirty_node, dirty_off);
      vfs_close(dirty_node);
    }

    // Only free frames we own: anonymous private mappings, plus page-cache
    // file frames (pmm_free_page() is a decref for those).
    bool free_phys = range_page_is_ours(t, va, mm_locked) ||
                     range_page_is_pagecache(t, va, mm_locked);

    safe_unmap_and_free(pml4, va, phys, free_phys, ctx);
  }
}
