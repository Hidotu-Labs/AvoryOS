#include "sys_mm_internal.h"
#define MADV_WILLNEED    3
#define MADV_DONTNEED    4
#define MADV_FREE        8
#define MADV_REMOVE      9
#define MADV_HUGEPAGE    14
#define MADV_NOHUGEPAGE  15
#define MADV_COLD        20
#define MADV_PAGEOUT     21

/* MADV_REMOVE: free the memory of a shared file mapping for every program, as
 * Chromium does with the shared memory it can recreate. */
static uint64_t madvise_remove(struct thread *current, uint64_t addr,
                               uint64_t end) {
  while (addr < end) {
    spinlock_acquire(&current->mm->lock);
    struct vma *v = vma_find(&current->mm->vmas, addr);
    int error = 0;
    vfs_node_t *node = NULL;
    uint64_t offset = 0, stop = 0;
    if (!v)
      error = -12;
    else if ((v->flags & MAP_LOCKED) || !(v->flags & MAP_SHARED) ||
             !v->file_node || v->linux_vma)
      error = -22;
    else if (!(v->prot & PROT_WRITE))
      error = -13;
    else {
      node = (vfs_node_t *)v->file_node;
      vfs_node_ref(node);
      offset = v->offset + (addr - v->start);
      stop = v->end < end ? v->end : end;
    }
    spinlock_release(&current->mm->lock);
    if (error)
      return (uint64_t)(int64_t)error;
    if (offset > UINT32_MAX || stop - addr > UINT32_MAX - offset)
      error = -27;
    else
      error = vfs_fallocate(node, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE,
                            (uint32_t)offset, (uint32_t)(stop - addr));
    vfs_close(node);
    if (error)
      return (uint64_t)(int64_t)error;
    addr = stop;
  }
  return 0;
}

static uint64_t sys_madvise(uint64_t addr, uint64_t len, uint64_t advice,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;

  /* Refuse what is not implemented instead of claiming success: libc probes
   * MADV_GUARD_INSTALL this way and falls back to PROT_NONE guard pages. */
  if (advice > MADV_PAGEOUT || (advice > MADV_DONTNEED && advice < MADV_FREE))
    return (uint64_t)-22; // EINVAL

  if (addr & (PAGE_SIZE - 1))
    return (uint64_t)-22; // EINVAL — must be page-aligned

  if (len == 0)
    return 0;

  uint64_t aligned_len = PAGE_ALIGN_UP(len);
  uint64_t end = addr + aligned_len;

  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return 0;

  if (end < addr || aligned_len < len || end - 1 > USER_SPACE_LIMIT) return (uint64_t)-22;
  if (advice == MADV_COLD) return 0; /* Hint only; never discard contents. */
  /* MADV_FREE is lazy: retain the current contents until memory pressure
   * actually reclaims the page. The zram pager can reclaim it later without
   * turning this advisory hint into an eager DONTNEED/refault cycle. */
  if (advice == MADV_FREE) return 0;
  if (advice == MADV_PAGEOUT) {
    zram_pageout(current->mm, current->cr3, addr, end);
    return 0;
  }
  if (advice == MADV_WILLNEED) {
    struct {
      vfs_node_t *node;
      uint32_t offset;
      uint32_t length;
    } prefetch[16];
    uint64_t page = addr & ~(PAGE_SIZE - 1ULL);
    while (page < end) {
      int count = 0;
      spinlock_acquire(&current->mm->lock);
      while (page < end && count < 16) {
        struct vma *v = vma_find(&current->mm->vmas, page);
        if (!v) {
          page += PAGE_SIZE;
          continue;
        }
        uint64_t seg_end = (v->end < end) ? v->end : end;
        if (!(v->flags & MAP_ANONYMOUS) && v->file_node) {
          vfs_node_t *fn = vfs_backing_node((vfs_node_t *)v->file_node);
          if ((fn->flags & FS_TYPE_MASK) == FS_FILE && fn->read) {
            uint64_t file_off = v->offset + (page - v->start);
            uint64_t file_len = seg_end - page;
            if (file_off < 0xFFFFFFFFULL && file_len > 0) {
              if (file_len > 256 * 1024)
                file_len = 256 * 1024;
              vfs_open(fn);
              prefetch[count].node = fn;
              prefetch[count].offset = (uint32_t)file_off;
              prefetch[count].length = (uint32_t)file_len;
              count++;
            }
          }
        }
        page = seg_end;
      }
      spinlock_release(&current->mm->lock);
      for (int i = 0; i < count; i++) {
        vfs_cache_prefetch_async(prefetch[i].node, prefetch[i].offset,
                                 prefetch[i].length);
        vfs_close(prefetch[i].node);
      }
    }
    return 0;
  }
  if (advice == MADV_REMOVE)
    return madvise_remove(current, addr, end);
  spinlock_acquire(&current->mm->lock);

  // MADV_DONTNEED:
  // Discard physical pages in the address range so that subsequent accesses
  // yield fresh zero-filled pages for anonymous mappings, as required by POSIX/Linux.
  if (advice == MADV_DONTNEED) {
    uint64_t *pml4 = (uint64_t *)current->cr3;
    if (!pml4)
      pml4 = vmm_get_active_pml4();
    spinlock_release(&current->mm->lock);
    /* Keep each chunk bounded so a large reclaim does not hold mm->lock for
     * the full range. The 128-page chunk amortizes the synchronous context
     * shootdown across more reclaimed pages while keeping VMA classification
     * stable during each teardown. */
#define MADVISE_BATCH_PAGES 128
    for (uint64_t b = addr; b < end;) {
      uint64_t be = b + (uint64_t)MADVISE_BATCH_PAGES * PAGE_SIZE;
      if (be < b || be > end)
        be = end;
      spinlock_acquire(&current->mm->lock);
      /* Releasing a whole 2 MB page in one go keeps it from being split. */
      if (!(b & 0x1FFFFFULL) && end - b >= 0x200000ULL &&
          vmm_is_huge_page(pml4, b))
        be = b + 0x200000ULL;
      teardown_range(pml4, current, b, be - b, true,
                     "madvise DONTNEED");
      spinlock_release(&current->mm->lock);
      /* Drain before the next batch so no frames are stranded on deferred
       * queue overflow and remote CPUs can acknowledge between short mm
       * critical sections. */
      vmm_drain_deferred_work();
      b = be;
    }
    tlb_shootdown_poll();
    vmm_drain_deferred_work();
#undef MADVISE_BATCH_PAGES
    return 0;
  }

  if (advice != MADV_HUGEPAGE && advice != MADV_NOHUGEPAGE) {
    spinlock_release(&current->mm->lock);
    return 0; // Silently succeed for other advisory hints
  }

  // Walk the range page-by-page, jumping by VMA end boundaries to avoid
  // redundant tree lookups inside the same VMA.
  uint64_t page = addr & ~(PAGE_SIZE - 1ULL);
  while (page < end) {
    struct vma *v = vma_find(&current->mm->vmas, page);
    if (!v) {
      // Gap in the mapping — skip to the next page and try again.
      page += PAGE_SIZE;
      continue;
    }

    // Only apply to anonymous private mappings.
    if ((v->flags & MAP_ANONYMOUS) && (v->flags & MAP_PRIVATE)) {
      if (advice == MADV_HUGEPAGE) {
        v->flags |= MAP_HUGEPAGE;
        v->flags &= ~MAP_NOHUGEPAGE;
      } else {
        v->flags &= ~MAP_HUGEPAGE;
        v->flags |= MAP_NOHUGEPAGE;
      }
    }

    // Jump to the end of this VMA, clamped to the requested range.
    page = (v->end < end) ? v->end : end;
  }

  spinlock_release(&current->mm->lock);
  return 0;
}

// sys_mincore: determine whether pages are resident in memory
static uint64_t sys_mincore(uint64_t addr, uint64_t len, uint64_t vec_ptr,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a4; (void)a5; (void)a6;
  if (addr & (PAGE_SIZE - 1))
    return (uint64_t)-22; // EINVAL
  if (!is_user_pointer(addr) || len > USER_ADDR_MAX - addr + 1)
    return (uint64_t)-12; // ENOMEM: range outside the user address space
  if (len == 0)
    return 0;
  if (!vec_ptr)
    return (uint64_t)-14; // EFAULT

  size_t pages = len / PAGE_SIZE + (len % PAGE_SIZE != 0);
  if (!vmm_is_user_addr_range_writable(vec_ptr, pages))
    return (uint64_t)-14; // EFAULT

  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return (uint64_t)-12;
  uint64_t *pml4 = current->cr3 ? (uint64_t *)current->cr3
                                : vmm_get_active_pml4();

  /* mincore is also used as a mapping probe (Mesa checks native Wayland
   * handles this way). Unmapped holes must return ENOMEM, even though there
   * is no swap. A VMA with a demand-zero page is mapped but not resident.
   * Build small batches under the MM/page-table locks; copyout can fault and
   * must happen after releasing both locks. */
  unsigned char resident[256];
  for (size_t done = 0; done < pages;) {
    size_t count = pages - done;
    if (count > sizeof(resident)) count = sizeof(resident);
    spinlock_acquire(&current->mm->lock);
    vmm_lock_acquire_for(pml4, addr + done * PAGE_SIZE);
    for (size_t i = 0; i < count; i++) {
      uint64_t page = addr + (done + i) * PAGE_SIZE;
      if (!vma_find(&current->mm->vmas, page)) {
        vmm_lock_release();
        spinlock_release(&current->mm->lock);
        return (uint64_t)-12; // ENOMEM: at least one page is unmapped
      }
      resident[i] = vmm_page_present_nolock(pml4, page) ? 1 : 0;
    }
    vmm_lock_release();
    spinlock_release(&current->mm->lock);
    if (copy_to_user((void *)(vec_ptr + done), resident, count) != 0)
      return (uint64_t)-14;
    done += count;
  }
  return 0;
}

static uint64_t sys_msync(uint64_t addr, uint64_t len, uint64_t flags,
                          uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a4; (void)a5; (void)a6;
  if (addr & (PAGE_SIZE - 1))
    return (uint64_t)-22; // EINVAL: addr must be page-aligned

  #define MS_ASYNC 1
  #define MS_INVALIDATE 2
  #define MS_SYNC 4

  // Flags must contain either MS_ASYNC or MS_SYNC, but not both
  uint64_t sync_mode = flags & (MS_ASYNC | MS_SYNC);
  if (sync_mode == 0 || sync_mode == (MS_ASYNC | MS_SYNC))
    return (uint64_t)-22; // EINVAL

  // Reject unsupported flag bits
  if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC))
    return (uint64_t)-22; // EINVAL

  if (len == 0)
    return 0;

  if (!is_user_pointer(addr) || addr + len < addr || !is_user_pointer(addr + len))
    return (uint64_t)-14; // EFAULT

  struct thread *thread = sched_get_current();
  if (thread && thread->mm) {
    uint64_t end = addr + len;
    uint64_t cur = addr;
    uint64_t *pml4 = vmm_get_active_pml4();
    while (cur < end) {
      spinlock_acquire(&thread->mm->lock);
      struct vma *area = vma_find_overlap(&thread->mm->vmas, cur, end);
      if (!area) {
        spinlock_release(&thread->mm->lock);
        break;
      }
      uint64_t vma_start = area->start;
      uint64_t vma_end = area->end;
      uint64_t vma_flags = area->flags;
      uint64_t vma_offset = area->offset;
      vfs_node_t *node = (vfs_node_t *)area->file_node;
      bool shared_pc =
          node && ((vma_flags & (MAP_SHARED | MAP_PAGECACHE)) ==
                   (MAP_SHARED | MAP_PAGECACHE));
      bool need_sync =
          node && (vma_flags & MAP_SHARED) &&
          (shared_pc || vfs_backing_node(node)->io64);
      if (need_sync)
        vfs_node_ref(node);
      else
        node = NULL;
      uint64_t seg_start = cur > vma_start ? PAGE_ALIGN_DOWN(cur) : vma_start;
      uint64_t seg_end = end < vma_end ? end : vma_end;
      spinlock_release(&thread->mm->lock);

      if (node && shared_pc && pml4) {
#define MSYNC_BATCH 64
        uint32_t doffs[MSYNC_BATCH];
        uint64_t va = seg_start;
        while (va < seg_end) {
          int nd = 0;
          int flushed = 0;
          uint64_t touched_va = 0;
          spinlock_acquire(&thread->mm->lock);
          struct vma *cur_vma = vma_find(&thread->mm->vmas, va);
          if (!cur_vma || cur_vma->file_node != node ||
              cur_vma->start != vma_start || cur_vma->offset != vma_offset ||
              !(cur_vma->flags & MAP_SHARED)) {
            spinlock_release(&thread->mm->lock);
            break;
          }
          uint64_t stop = cur_vma->end < seg_end ? cur_vma->end : seg_end;
          vmm_lock_acquire_for(pml4, va);
          while (va < stop && nd < MSYNC_BATCH) {
            uint64_t *leaf = vmm_get_leaf_entry_ptr(pml4, va);
            if (leaf && (*leaf & PAGE_FLAG_PRESENT) &&
                !(*leaf & PAGE_FLAG_PS) && (*leaf & PAGE_FLAG_D)) {
              uint64_t foff = vma_offset + (va - vma_start);
              if (foff <= UINT32_MAX) {
                __atomic_fetch_and(leaf, ~(uint64_t)PAGE_FLAG_D, __ATOMIC_ACQ_REL);
                doffs[nd++] = (uint32_t)foff;
                touched_va = va;
                flushed++;
              }
            }
            va += PAGE_SIZE;
          }
          __kpi_preempt_disable();
          if (flushed == 1)
            tlb_flush_deferred(touched_va, (uint64_t)pml4);
          else if (flushed > 1)
            tlb_flush_deferred_context((uint64_t)pml4);
          vmm_lock_release();
          spinlock_release(&thread->mm->lock);
          if (flushed > 0)
            (void)tlb_flush_deferred_drain();
          __kpi_preempt_enable();

          vfs_node_t *backing = vfs_backing_node(node);
          for (int i = 0; i < nd; i++)
            vfs_cache_mark_dirty(backing, doffs[i]);
        }
#undef MSYNC_BATCH
      }

      if (node) {
        if (sync_mode == MS_SYNC)
          vfs_cache_sync(vfs_backing_node(node));
        vfs_close(node);
      }
      cur = seg_end;
      if (cur <= seg_start)
        cur = vma_end;
    }
  }
  return 0;
}

// Linux NUMA memory policy constants
#define MPOL_DEFAULT    0
#define MPOL_PREFERRED  1
#define MPOL_BIND       2
#define MPOL_INTERLEAVE 3
#define MPOL_LOCAL      4
#define MPOL_MAX        5

#define MPOL_F_NODE         (1 << 0)
#define MPOL_F_ADDR         (1 << 1)
#define MPOL_F_MEMS_ALLOWED (1 << 2)

#define MPOL_F_STATIC_NODES   (1 << 15)
#define MPOL_F_RELATIVE_NODES (1 << 14)
#define MPOL_MODE_FLAGS       (MPOL_F_STATIC_NODES | MPOL_F_RELATIVE_NODES)

// sys_get_mempolicy(int *mode, unsigned long *nodemask, unsigned long maxnode,
//                   unsigned long addr, unsigned long flags)
// Retrieves the NUMA memory policy for the calling thread or for a specific address.
// AvoryOS is a single-node system (node 0).
static uint64_t sys_get_mempolicy(uint64_t mode_ptr, uint64_t nodemask_ptr,
                                  uint64_t maxnode, uint64_t addr,
                                  uint64_t flags, uint64_t a5) {
  (void)a5;

  if (flags & ~(MPOL_F_NODE | MPOL_F_ADDR | MPOL_F_MEMS_ALLOWED))
    return (uint64_t)-22; // EINVAL

  if ((flags & MPOL_F_MEMS_ALLOWED) && (flags & (MPOL_F_ADDR | MPOL_F_NODE)))
    return (uint64_t)-22; // EINVAL

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  uint32_t active_nodes = numa_node_count();
  uint64_t online_mask = 0;
  for (uint32_t i = 0; i < active_nodes && i < MAX_NUMA_NODES; i++) {
    struct numa_node *n = numa_get_node(i);
    if (n && n->online)
      online_mask |= (1ULL << i);
  }
  if (online_mask == 0) online_mask = 1ULL;

  if (flags & MPOL_F_MEMS_ALLOWED) {
    if (nodemask_ptr) {
      if (maxnode < 1) return (uint64_t)-22;
      unsigned long mask = (unsigned long)online_mask;
      if (copy_to_user((void *)nodemask_ptr, &mask, sizeof(mask)) != 0)
        return (uint64_t)-14;
    }
    return 0;
  }

  if (flags & MPOL_F_ADDR) {
    if (!addr || !is_user_pointer(addr))
      return (uint64_t)-14; // EFAULT

    if (flags & MPOL_F_NODE) {
      uint64_t cr3 = (current->cr3 != 0) ? current->cr3 : (uint64_t)vmm_get_active_pml4();
      uint64_t *pte_ptr = vmm_get_pte_ptr((uint64_t *)cr3, addr);
      int node = 0;
      if (pte_ptr && (*pte_ptr & PAGE_FLAG_PRESENT)) {
        node = numa_phys_to_node(*pte_ptr & PAGE_MASK);
      }
      if (mode_ptr) {
        if (copy_to_user((void *)mode_ptr, &node, sizeof(node)) != 0)
          return (uint64_t)-14;
      }
      return 0;
    }

    spinlock_acquire(&current->mm->lock);
    struct vma *v = vma_find(&current->mm->vmas, addr);
    int pol = (v && v->numa_policy != 0) ? v->numa_policy : current->numa_policy.mode;
    unsigned long mask = (v && v->numa_nodemask != 0) ? (unsigned long)v->numa_nodemask : (unsigned long)current->numa_policy.nodemask;
    spinlock_release(&current->mm->lock);

    if (mode_ptr) {
      if (copy_to_user((void *)mode_ptr, &pol, sizeof(pol)) != 0)
        return (uint64_t)-14;
    }
    if (nodemask_ptr && maxnode > 0) {
      if (copy_to_user((void *)nodemask_ptr, &mask, sizeof(mask)) != 0)
        return (uint64_t)-14;
    }
    return 0;
  }

  // Default query: current thread's policy and nodemask
  if (mode_ptr) {
    int pol = current->numa_policy.mode;
    if (copy_to_user((void *)mode_ptr, &pol, sizeof(pol)) != 0)
      return (uint64_t)-14;
  }
  if (nodemask_ptr && maxnode > 0) {
    unsigned long mask = (unsigned long)current->numa_policy.nodemask;
    if (copy_to_user((void *)nodemask_ptr, &mask, sizeof(mask)) != 0)
      return (uint64_t)-14;
  }
  return 0;
}

static uint64_t sys_set_mempolicy(uint64_t mode_raw, uint64_t nodemask_ptr,
                                  uint64_t maxnode, uint64_t a3,
                                  uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  int mode = (int)(mode_raw & ~MPOL_MODE_FLAGS);
  if (mode < 0 || mode >= MPOL_MAX)
    return (uint64_t)-22; // EINVAL

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  unsigned long mask = 0;
  if (nodemask_ptr && maxnode > 0) {
    if (copy_from_user(&mask, (const void *)nodemask_ptr, sizeof(mask)) != 0)
      return (uint64_t)-14; // EFAULT
  }

  if (mode == MPOL_DEFAULT) {
    current->numa_policy.mode = MPOL_DEFAULT;
    current->numa_policy.nodemask = 1ULL;
    current->numa_policy.preferred_node = 0;
    return 0;
  }

  uint32_t active_nodes = numa_node_count();
  uint64_t online_mask = 0;
  for (uint32_t i = 0; i < active_nodes && i < MAX_NUMA_NODES; i++) {
    struct numa_node *n = numa_get_node(i);
    if (n && n->online)
      online_mask |= (1ULL << i);
  }

  if (mode == MPOL_BIND || mode == MPOL_INTERLEAVE) {
    if ((mask & online_mask) == 0)
      return (uint64_t)-22; // EINVAL
  }

  current->numa_policy.mode = mode;
  current->numa_policy.nodemask = mask & online_mask;
  if (mode == MPOL_PREFERRED) {
    for (int i = 0; i < MAX_NUMA_NODES; i++) {
      if (mask & (1ULL << i)) {
        current->numa_policy.preferred_node = i;
        break;
      }
    }
  }
  return 0;
}

static uint64_t sys_mbind(uint64_t addr, uint64_t len, uint64_t mode_raw,
                          uint64_t nodemask_ptr, uint64_t maxnode,
                          uint64_t flags) {
  if (!addr || !is_user_pointer(addr) || (addr & (PAGE_SIZE - 1)))
    return (uint64_t)-22; // EINVAL
  if (len == 0)
    return 0;
  /* addr+len must stay inside the user address space (same check as
   * sys_mincore): without it the end computation below wraps and a
   * huge non-wrapping len walks page-by-page under mm->lock. */
  if (len > USER_ADDR_MAX - addr + 1)
    return (uint64_t)-12; // ENOMEM: range outside the user address space

  int mode = (int)(mode_raw & ~MPOL_MODE_FLAGS);
  if (mode < 0 || mode >= MPOL_MAX)
    return (uint64_t)-22; // EINVAL

  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return (uint64_t)-1;

  unsigned long mask = 0;
  if (nodemask_ptr && maxnode > 0) {
    if (copy_from_user(&mask, (const void *)nodemask_ptr, sizeof(mask)) != 0)
      return (uint64_t)-14; // EFAULT
  }

  uint64_t end = (addr + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

  /* Iterate overlapping VMAs only: the work is bounded by the number
   * of mappings in the range, not by its (possibly huge) span, and
   * gaps between VMAs are skipped in O(log n) instead of per page. */
  spinlock_acquire(&current->mm->lock);
  for (uint64_t va = addr; va < end;) {
    struct vma *v = vma_find_overlap(&current->mm->vmas, va, end);
    if (!v)
      break;
    v->numa_policy = mode;
    v->numa_nodemask = mask;
    if (mode == MPOL_PREFERRED) {
      for (int i = 0; i < MAX_NUMA_NODES; i++) {
        if (mask & (1ULL << i)) {
          v->numa_preferred_node = i;
          break;
        }
      }
    }
    va = v->end;
  }
  spinlock_release(&current->mm->lock);

  if (flags & (MPOL_MF_MOVE | MPOL_MF_MOVE_ALL)) {
    int target_node = 0;
    for (int i = 0; i < MAX_NUMA_NODES; i++) {
      if (mask & (1ULL << i)) {
        target_node = i;
        break;
      }
    }
    /* Migrate only mapped pages, in bounded batches of VMA segments
     * collected under mm->lock (migration itself runs unlocked). */
    for (uint64_t va = addr; va < end;) {
      struct {
        uint64_t start, end;
      } segs[64];
      int nsegs = 0;
      spinlock_acquire(&current->mm->lock);
      while (va < end && nsegs < 64) {
        struct vma *v = vma_find_overlap(&current->mm->vmas, va, end);
        if (!v) {
          va = end;
          break;
        }
        segs[nsegs].start = v->start > va ? v->start : va;
        segs[nsegs].end = v->end < end ? v->end : end;
        va = segs[nsegs].end;
        nsegs++;
      }
      spinlock_release(&current->mm->lock);
      for (int i = 0; i < nsegs; i++)
        for (uint64_t p = segs[i].start; p < segs[i].end; p += PAGE_SIZE)
          numa_migrate_page(current, p, target_node);
    }
  }

  return 0;
}

// Public API

/* Write-watch via userfaultfd needs a fault-event fd and UFFDIO operations.
 * Keep the optional probe explicitly unsupported until those exist; Wine
 * uses its normal memory protection path when this returns ENOSYS. */
static uint64_t sys_userfaultfd(uint64_t flags, uint64_t a1, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)flags; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (uint64_t)-38;
}

void syscall_register_mm(void) {
  syscall_register(SYS_USERFAULTFD, sys_userfaultfd);
  syscall_register(SYS_MMAP, sys_mmap);
  syscall_register(SYS_MUNMAP, sys_munmap);
  syscall_register(SYS_MREMAP, sys_mremap);
  syscall_register(SYS_MSYNC, sys_msync);
  syscall_register(SYS_MINCORE, sys_mincore);
  syscall_register(SYS_MADVISE, sys_madvise);
  syscall_register(SYS_BRK, sys_brk);
  syscall_register(SYS_MPROTECT, sys_mprotect);
  syscall_register(SYS_PKEY_MPROTECT, sys_pkey_mprotect);
  syscall_register(SYS_PKEY_ALLOC, sys_pkey_alloc);
  syscall_register(SYS_PKEY_FREE, sys_pkey_free);
  syscall_register(SYS_MBIND, sys_mbind);
  syscall_register(SYS_SET_MEMPOLICY, sys_set_mempolicy);
  syscall_register(SYS_GET_MEMPOLICY, sys_get_mempolicy);
  syscall_register(SYS_MOVE_PAGES, sys_move_pages);
  syscall_register(SYS_MIGRATE_PAGES, sys_migrate_pages);
}
// Called from process_exec when loading a new process image.
void mm_reset_mmap_state(struct thread *t) {
  if (!t || !t->mm)
    return;
  t->mm->mmap_next_addr = MMAP_REGION_BASE;
  /* A new program inherits the address space bookkeeping but not the identity
   * of the old one: until build_user_stack() records the new argv, /proc must
   * report no command line rather than the previous program's. */
  t->mm->cmdline_len = 0;
  t->mm->arg_start   = 0;
  t->mm->arg_end     = 0;
}

// Allocate a virtual address range from the mmap region for device mmap
// handlers (e.g. framebuffer, DMA).  Returns the base VA, or 0 on failure.
uint64_t mm_alloc_mmap_region(uint64_t length) {
  if (length == 0)
    return 0;

  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return 0;

  uint64_t aligned_len = PAGE_ALIGN_UP(length);
  spinlock_acquire(&current->mm->lock);
  if (current->mm->compat32) { /* no cursor, see sys_mmap() */
    uint64_t gap = mmap_find_gap(current->mm, aligned_len);
    spinlock_release(&current->mm->lock);
    return gap;
  }
  if (current->mm->mmap_next_addr + aligned_len > MMAP_REGION_LIMIT) {
    spinlock_release(&current->mm->lock);
    return 0;
  }

  uint64_t vaddr = current->mm->mmap_next_addr;
  current->mm->mmap_next_addr += aligned_len;
  spinlock_release(&current->mm->lock);
  return vaddr;
}
