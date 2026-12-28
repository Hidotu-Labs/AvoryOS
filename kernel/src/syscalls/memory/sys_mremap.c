#include "sys_mm_internal.h"

uint64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot,
                             uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return sys_mprotect_common(addr, len, prot, -1);
}

uint64_t sys_pkey_mprotect(uint64_t addr, uint64_t len, uint64_t prot,
                                  uint64_t pkey, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  if (pkey == (uint64_t)-1)
    return sys_mprotect_common(addr, len, prot, -1);
  if (!cpu_has_pku_flag)
    return (uint64_t)-38; // -ENOSYS
  if (pkey > 15)
    return E_INVAL;
  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return E_INVAL;
  spinlock_acquire(&current->mm->lock);
  uint16_t mask = (uint16_t)(current->mm->pkey_alloc_mask | 1U);
  spinlock_release(&current->mm->lock);
  if (!(mask & (1U << pkey)))
    return E_INVAL;
  return sys_mprotect_common(addr, len, prot, (int)pkey);
}

uint64_t sys_pkey_alloc(uint64_t flags, uint64_t init_val, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!cpu_has_pku_flag)
    return (uint64_t)-38; // -ENOSYS
  if (flags != 0 || (init_val & ~3ULL) != 0)
    return E_INVAL;
  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return E_INVAL;

  spinlock_acquire(&current->mm->lock);
  current->mm->pkey_alloc_mask |= 1U; // Key 0 is always reserved
  int found = -1;
  for (int k = 1; k < 16; k++) {
    if (!(current->mm->pkey_alloc_mask & (1U << k))) {
      current->mm->pkey_alloc_mask |= (uint16_t)(1U << k);
      found = k;
      break;
    }
  }
  spinlock_release(&current->mm->lock);
  if (found < 0)
    return (uint64_t)-28; // -ENOSPC

  uint32_t pkru = rdpkru();
  pkru &= ~(3U << (found * 2));
  pkru |= (uint32_t)(init_val & 3U) << (found * 2);
  wrpkru(pkru);
  current->pkru = pkru;
  return (uint64_t)found;
}

uint64_t sys_pkey_free(uint64_t pkey, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!cpu_has_pku_flag)
    return (uint64_t)-38; // -ENOSYS
  if (pkey < 1 || pkey > 15)
    return E_INVAL;
  struct thread *current = sched_get_current();
  if (!current || !current->mm)
    return E_INVAL;

  spinlock_acquire(&current->mm->lock);
  if (!(current->mm->pkey_alloc_mask & (1U << pkey))) {
    spinlock_release(&current->mm->lock);
    return E_INVAL;
  }
  current->mm->pkey_alloc_mask &= (uint16_t)~(1U << pkey);
  spinlock_release(&current->mm->lock);
  return 0;
}

// sys_mremap
// Linux ABI: mremap(old_addr, old_size, new_size, flags, [new_addr])
//   rdi=old_addr  rsi=old_size  rdx=new_size  r10=flags  r8=new_addr
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2

/* Fresh frame for a private anonymous mapping: tagged for AnonPages. */
static void *sys_mm_anon_frame(void) {
  void *phys = pmm_alloc();
  if (phys)
    pmm_mark_anon(phys, 1);
  return phys;
}

/* Move private anonymous memory by moving its page-table entries. A copy would
 * need both blocks in memory at once and read swapped pages back in.
 *
 * Closing the old range first removes its cached translations while the pages
 * still belong to it, so no CPU can reach a page through the old address once
 * the page has moved and may be freed. */
static uint64_t mremap_move_anon(struct thread *t, uint64_t *pml4,
                                 uint64_t old_addr, uint64_t old_len,
                                 uint64_t new_len, uint64_t prot,
                                 uint64_t vma_flags) {
  struct mm_struct *mm = t->mm;
  uint64_t new_addr = 0;
  bool moved = false;
  if (sys_mprotect_common(old_addr, old_len, PROT_NONE, -1) == 0) {
    spinlock_acquire(&mm->lock);
    /* The lock was dropped: check that the range is still what it was. */
    struct vma *v = vma_find(&mm->vmas, old_addr);
    bool same = v && v->end - old_addr >= old_len && v->prot == PROT_NONE &&
                v->flags == vma_flags && !v->file_node && !v->linux_vma;
    if (same)
      new_addr = mmap_find_gap(mm, new_len);
    if (new_addr && vma_add(&mm->vmas, new_addr, new_addr + new_len, prot,
                            vma_flags, -1, 0, NULL, 0) >= 0) {
      vmm_lock_acquire_for(pml4, old_addr);
      moved = vmm_move_pages_locked(pml4, old_addr, new_addr, old_len, prot);
      vmm_lock_release();
      if (moved)
        vma_remove(&mm->vmas, old_addr, old_addr + old_len);
      else
        vma_remove(&mm->vmas, new_addr, new_addr + new_len);
    }
    if (moved && !mm->compat32 && new_addr + new_len <= MMAP_REGION_LIMIT)
      mm->mmap_next_addr = MAX(mm->mmap_next_addr, new_addr + new_len);
    spinlock_release(&mm->lock);
    vmm_drain_deferred_work();
  }
  if (moved)
    return new_addr;
  (void)sys_mprotect_common(old_addr, old_len, prot, -1);
  return E_NOMEM;
}

uint64_t sys_mremap(uint64_t old_addr, uint64_t old_size,
                           uint64_t new_size, uint64_t flags,
                           uint64_t new_addr_hint, uint64_t a5) {
  (void)new_addr_hint;
  (void)a5;

  if (old_addr == 0 || old_size == 0 || new_size == 0)
    return E_INVAL;
  if (old_addr & (PAGE_SIZE - 1))
    return E_INVAL;
  if (!is_user_pointer(old_addr))
    return E_INVAL;

  // We only support MREMAP_MAYMOVE for now (the common musl realloc path).
  // MREMAP_FIXED is rarely used and complex to implement.
  if (flags & MREMAP_FIXED)
    return E_INVAL;

  struct thread *current = sched_get_current();
  if (!current)
    return E_INVAL;

  if (old_size > USER_ADDR_MAX || new_size > USER_ADDR_MAX)
    return E_NOMEM;

  uint64_t aligned_old = PAGE_ALIGN_UP(old_size);
  uint64_t aligned_new = PAGE_ALIGN_UP(new_size);
  if (!aligned_old || !aligned_new || aligned_old > USER_ADDR_MAX ||
      aligned_new > USER_ADDR_MAX ||
      old_addr > USER_ADDR_MAX - (aligned_old > aligned_new ? aligned_old : aligned_new))
    return E_NOMEM;
  uint64_t *pml4 = vmm_get_active_pml4();

  spinlock_acquire(&current->mm->lock);

  /* Upstream rejects any mremap of a VM_DONTEXPAND VMA (GEM and dma-buf
   * mappings set it).  The native tree has no such flag, so ask the bridge
   * wrapper; this also keeps those mappings out of the remove/re-add paths
   * below, exactly like upstream. */
  struct vma *orig_vma = vma_find(&current->mm->vmas, old_addr);
  if (orig_vma && orig_vma->linux_vma) {
    extern bool linuxkpi_vma_no_expand(void *) __attribute__((weak));
    if (linuxkpi_vma_no_expand && linuxkpi_vma_no_expand(orig_vma->linux_vma)) {
      spinlock_release(&current->mm->lock);
      return E_INVAL;
    }
  }
  if (!orig_vma || orig_vma->start > old_addr ||
      aligned_old > orig_vma->end - old_addr) {
    spinlock_release(&current->mm->lock);
    return E_INVAL;
  }

  /* A segment cannot grow, and a move would lose its attach count. */
  if ((orig_vma->flags & MAP_SYSV_SHM) && aligned_new > aligned_old) {
    spinlock_release(&current->mm->lock);
    return E_INVAL;
  }

  uint64_t prot = orig_vma->prot;
  uint64_t vma_flags = orig_vma->flags;
  int vma_fd = orig_vma->fd;
  uint64_t vma_offset = orig_vma->offset + (old_addr - orig_vma->start);
  vfs_node_t *vma_file = (vfs_node_t *)orig_vma->file_node;
  uint64_t orig_file_size = orig_vma->file_size;
  /* Private memory with no file: its pages can move, and new ones can wait for
   * their first access. Locked memory has to be resident at once. */
  bool plain_anon = (vma_flags & MAP_PRIVATE) &&
                    !(vma_flags & (MAP_SHARED | MAP_SYSV_SHM | MAP_LOCKED)) &&
                    !vma_file && vma_fd == -1 && !orig_vma->linux_vma &&
                    !current->mm->mlockall_future;
  if (aligned_new > aligned_old && vma_file && (vma_flags & MAP_PAGECACHE)) {
    vfs_node_t *backing = vfs_backing_node(vma_file);
    bool wide = backing && backing->io64 != NULL;
    if (wide &&
        (vma_offset > UINT32_MAX || aligned_new > UINT32_MAX - vma_offset)) {
      spinlock_release(&current->mm->lock);
      return (uint64_t)-75; /* EOVERFLOW */
    }
  }

  // Shrink: just unmap the tail pages and update the VMA.
  if (aligned_new <= aligned_old) {
    if (aligned_new < aligned_old) {
      uint64_t trim_base = old_addr + aligned_new;
      uint64_t trim_len = aligned_old - aligned_new;
      teardown_range(pml4, current, trim_base, trim_len, true,
                     "mremap shrink");
      vma_remove(&current->mm->vmas, trim_base, trim_base + trim_len);
    }
    spinlock_release(&current->mm->lock);
    return old_addr;
  }

  // Grow: try in-place first — check if pages right after old region are free.
  uint64_t grow_base = old_addr + aligned_old;
  uint64_t grow_len = aligned_new - aligned_old;
  bool can_grow_inplace = true;

  // Check that the expansion area doesn't overlap any existing VMA.
  if (vma_find_overlap(&current->mm->vmas, grow_base, grow_base + grow_len)) {
    can_grow_inplace = false;
  }

  // Also verify no existing page mappings in the expansion zone.
  if (can_grow_inplace) {
    for (uint64_t va = grow_base; va < grow_base + grow_len; va += PAGE_SIZE) {
      if (vmm_virt_to_phys(pml4, va) != 0) {
        can_grow_inplace = false;
        break;
      }
    }
  }

  uint64_t page_flags = build_page_flags(prot);

  /* A Linux f_op->mmap() call leaves its bridge wrapper pending on this
   * thread; the remove/re-add paths below must attach it to the new native
   * VMA, or vm_ops->close() is never tied to this mapping (P2 gap). */
  extern void *linuxkpi_vma_take_pending(void) __attribute__((weak));
  extern void linuxkpi_vma_unref(void *) __attribute__((weak));
  extern void linuxkpi_vma_rebase(void *, unsigned long, unsigned long,
                                  unsigned long) __attribute__((weak));

  if (can_grow_inplace) {
    /* Preserve the backing object when a shared file mapping grows.
     * wl_shm_pool.resize() relies on the new pages viewing the same memfd;
     * anonymous zero pages here make every buffer beyond the old size blank. */
    if ((vma_flags & MAP_SHARED) && vma_file && vma_file->mmap) {
      uint64_t mapped =
          vma_file->mmap(vma_file, grow_base, grow_len, prot,
                         vma_flags | MAP_FIXED, vma_offset + aligned_old);
      if (mapped != grow_base) {
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }

      /* The f_op->mmap() above created a wrapper covering only the new
       * pages; make the re-added node own it and rebase it onto the whole
       * mapping so fault-time pgoff stays at vma_offset. */
      void *new_lvma =
          linuxkpi_vma_take_pending ? linuxkpi_vma_take_pending() : NULL;

      /* Keep the file alive while replacing the old VMA reference. */
      vfs_node_ref(vma_file);
      vma_remove(&current->mm->vmas, old_addr, old_addr + aligned_old);
      int add_ret =
          vma_add(&current->mm->vmas, old_addr, old_addr + aligned_new, prot,
                  vma_flags, vma_fd, vma_offset, vma_file, orig_file_size);
      if (add_ret == 0 && new_lvma) {
        if (linuxkpi_vma_rebase)
          linuxkpi_vma_rebase(new_lvma, old_addr, old_addr + aligned_new,
                              vma_offset);
        vma_attach_linux(&current->mm->vmas, old_addr, new_lvma);
      }
      if (new_lvma && linuxkpi_vma_unref)
        linuxkpi_vma_unref(new_lvma);
      vfs_close(vma_file);
      if (add_ret < 0) {
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }

      spinlock_release(&current->mm->lock);
      return old_addr;
    }

    if (vma_file && (vma_flags & MAP_PAGECACHE)) {
      /* Page-cache file mappings demand-fault their backing pages; extend the
       * VMA while preserving file_node, fd, and file offset. */
      vfs_node_ref(vma_file);
      void *keep_lvma = orig_vma->linux_vma;
      vma_linux_get(keep_lvma);
      vma_remove(&current->mm->vmas, old_addr, old_addr + aligned_old);
      int add_ret =
          vma_add(&current->mm->vmas, old_addr, old_addr + aligned_new, prot,
                  vma_flags, vma_fd, vma_offset, vma_file, orig_file_size);
      if (add_ret == 0 && keep_lvma) {
        if (linuxkpi_vma_rebase)
          linuxkpi_vma_rebase(keep_lvma, old_addr, old_addr + aligned_new,
                              vma_offset);
        vma_attach_linux(&current->mm->vmas, old_addr, keep_lvma);
      }
      vma_linux_put(keep_lvma);
      vfs_close(vma_file);
      spinlock_release(&current->mm->lock);
      return add_ret < 0 ? E_NOMEM : old_addr;
    }

    // Allocate and map the new pages, unless they can be faulted in.
    for (uint64_t va = grow_base; !plain_anon && va < grow_base + grow_len;
         va += PAGE_SIZE) {
      void *phys = sys_mm_anon_frame();
      if (!phys) {
        spinlock_release(&current->mm->lock);
        return E_NOMEM; // OOM — leave partial state; not ideal but safe.
      }
      if (!vmm_map_page(pml4, va, (uint64_t)phys, page_flags)) {
        pmm_free(phys);
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }
      void *kva = (void *)((uint64_t)phys + HHDM_OFFSET);
      memset(kva, 0, PAGE_SIZE);
    }
    // Extend the VMA to cover the new range, keeping any bridge wrapper.
    void *keep_lvma = orig_vma->linux_vma;
    vma_linux_get(keep_lvma);
    vma_remove(&current->mm->vmas, old_addr, old_addr + aligned_old);
    vma_add(&current->mm->vmas, old_addr, old_addr + aligned_new, prot,
            vma_flags, -1, 0, NULL, 0);
    if (keep_lvma && linuxkpi_vma_rebase)
      linuxkpi_vma_rebase(keep_lvma, old_addr, old_addr + aligned_new,
                          vma_offset);
    vma_attach_linux(&current->mm->vmas, old_addr, keep_lvma);
    vma_linux_put(keep_lvma);
    spinlock_release(&current->mm->lock);
    return old_addr;
  }

  // Cannot grow in-place.  If MAYMOVE is allowed, allocate a new region,
  // copy old data, and unmap the old region.
  if (!(flags & MREMAP_MAYMOVE)) {
    spinlock_release(&current->mm->lock);
    return E_NOMEM; // Actually Linux returns ENOMEM here if it can't grow in-place and MAYMOVE not set.
  }

  uint64_t new_addr = mmap_find_gap(current->mm, aligned_new);
  if (new_addr == 0) {
    spinlock_release(&current->mm->lock);
    return E_NOMEM;
  }

  if (plain_anon) {
    spinlock_release(&current->mm->lock);
    return mremap_move_anon(current, pml4, old_addr, aligned_old, aligned_new,
                            prot, vma_flags);
  }

  /* A moved shared file mapping must remain a view of the same file, not
   * become an anonymous copy. This is the relocation path for a Wayland SHM
   * pool which cannot expand at its current virtual address. */
  if ((vma_flags & MAP_SHARED) && vma_file && vma_file->mmap) {
    uint64_t mapped =
        vma_file->mmap(vma_file, new_addr, aligned_new, prot,
                       vma_flags | MAP_FIXED, vma_offset);
    if (mapped != new_addr) {
      spinlock_release(&current->mm->lock);
      return E_NOMEM;
    }

    /* The f_op->mmap() above created the wrapper for the new address; the
     * re-added node owns it (the old wrapper closes with the removed node). */
    void *new_lvma =
        linuxkpi_vma_take_pending ? linuxkpi_vma_take_pending() : NULL;

    vfs_node_ref(vma_file);
    teardown_range(pml4, current, old_addr, aligned_old, true,
                   "mremap file move");
    vma_remove(&current->mm->vmas, old_addr, old_addr + aligned_old);
    int add_ret =
        vma_add(&current->mm->vmas, new_addr, new_addr + aligned_new, prot,
                vma_flags, vma_fd, vma_offset, vma_file, orig_file_size);
    if (add_ret == 0 && new_lvma) {
      if (linuxkpi_vma_rebase)
        linuxkpi_vma_rebase(new_lvma, new_addr, new_addr + aligned_new,
                            vma_offset);
      vma_attach_linux(&current->mm->vmas, new_addr, new_lvma);
    }
    if (new_lvma && linuxkpi_vma_unref)
      linuxkpi_vma_unref(new_lvma);
    vfs_close(vma_file);
    if (add_ret < 0) {
      spinlock_release(&current->mm->lock);
      return E_NOMEM;
    }

    current->mm->mmap_next_addr =
        MAX(current->mm->mmap_next_addr, new_addr + aligned_new);
    spinlock_release(&current->mm->lock);
    return new_addr;
  }

  if ((vma_flags & MAP_SHARED) && vma_file && (vma_flags & MAP_PAGECACHE)) {
    vfs_node_ref(vma_file);
    void *keep_lvma = orig_vma->linux_vma;
    vma_linux_get(keep_lvma);
    teardown_range(pml4, current, old_addr, aligned_old, true,
                   "mremap file move");
    vma_remove(&current->mm->vmas, old_addr, old_addr + aligned_old);
    int add_ret =
        vma_add(&current->mm->vmas, new_addr, new_addr + aligned_new, prot,
                vma_flags, vma_fd, vma_offset, vma_file, orig_file_size);
    if (add_ret == 0 && keep_lvma) {
      if (linuxkpi_vma_rebase)
        linuxkpi_vma_rebase(keep_lvma, new_addr, new_addr + aligned_new,
                            vma_offset);
      vma_attach_linux(&current->mm->vmas, new_addr, keep_lvma);
    }
    vma_linux_put(keep_lvma);
    vfs_close(vma_file);
    if (add_ret < 0) {
      spinlock_release(&current->mm->lock);
      return E_NOMEM;
    }
    current->mm->mmap_next_addr =
        MAX(current->mm->mmap_next_addr, new_addr + aligned_new);
    spinlock_release(&current->mm->lock);
    return new_addr;
  }

  bool private_pc = vma_file && (vma_flags & MAP_PAGECACHE);
  if (private_pc) {
    /* Copy only already-faulted or swapped pages from [0, aligned_old);
     * unfaulted holes and grown tail pages demand-fault from vma_file. */
    for (uint64_t off = 0; off < aligned_old; off += PAGE_SIZE) {
      uint64_t old_phys = vmm_virt_to_phys(pml4, old_addr + off);
      vmm_lock_acquire_for(pml4, old_addr + off);
      uint64_t *old_leaf = vmm_get_leaf_entry_ptr(pml4, old_addr + off);
      bool has_pte = old_leaf && (*old_leaf != 0);
      vmm_lock_release();
      if (!old_phys && !has_pte)
        continue;
      void *phys = sys_mm_anon_frame();
      if (!phys) {
        teardown_range(pml4, current, new_addr, off, true, "mremap oom");
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }
      void *kva = (void *)((uint64_t)phys + HHDM_OFFSET);
      memset(kva, 0, PAGE_SIZE);
      if (old_phys) {
        void *src = (void *)(PAGE_ALIGN_DOWN(old_phys) + HHDM_OFFSET);
        memcpy(kva, src, PAGE_SIZE);
      } else {
        int swapped = zram_copy_swapped(pml4, old_addr + off, kva);
        if (swapped < 0) {
          pmm_free(phys);
          teardown_range(pml4, current, new_addr, off, true, "mremap oom");
          spinlock_release(&current->mm->lock);
          return E_NOMEM;
        }
      }
      if (!vmm_map_page(pml4, new_addr + off, (uint64_t)phys, page_flags)) {
        pmm_free(phys);
        teardown_range(pml4, current, new_addr, off, true, "mremap oom");
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }
    }
  } else {
    // Allocate and map new pages.
    for (uint64_t i = 0; i < aligned_new / PAGE_SIZE; i++) {
      void *phys = sys_mm_anon_frame();
      if (!phys) {
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }
      if (!vmm_map_page(pml4, new_addr + i * PAGE_SIZE, (uint64_t)phys,
                        page_flags)) {
        pmm_free(phys);
        spinlock_release(&current->mm->lock);
        return E_NOMEM;
      }
      void *kva = (void *)((uint64_t)phys + HHDM_OFFSET);
      memset(kva, 0, PAGE_SIZE);
    }

    // Copy old data to new location (page by page through HHDM).
    for (uint64_t off = 0; off < aligned_old; off += PAGE_SIZE) {
      uint64_t old_phys = vmm_virt_to_phys(pml4, old_addr + off);
      uint64_t new_phys = vmm_virt_to_phys(pml4, new_addr + off);
      if (!old_phys && new_phys) {
        int swapped = zram_copy_swapped(pml4, old_addr + off,
                          (void *)(PAGE_ALIGN_DOWN(new_phys) + HHDM_OFFSET));
        if (swapped < 0) {
          spinlock_release(&current->mm->lock);
          return E_NOMEM;
        }
      }
      if (old_phys && new_phys) {
        void *src = (void *)(PAGE_ALIGN_DOWN(old_phys) + HHDM_OFFSET);
        void *dst = (void *)(PAGE_ALIGN_DOWN(new_phys) + HHDM_OFFSET);
        memcpy(dst, src, PAGE_SIZE);
      }
    }
  }

  /* mremap(MAYMOVE) allocates new PTEs and copies contents. Carry page lock
   * state to the destination before the old mappings are torn down. */
  for (uint64_t off = 0; off < aligned_old; off += PAGE_SIZE) {
    uint64_t old_va = old_addr + off;
    uint64_t new_va = new_addr + off;
    vmm_lock_acquire_for(pml4, old_va);
    uint64_t *old_leaf = vmm_get_leaf_entry_ptr(pml4, old_va);
    bool was_mlocked = old_leaf && (*old_leaf & PAGE_FLAG_MLOCKED);
    vmm_lock_release();
    if (!was_mlocked)
      continue;
    vmm_lock_acquire_for(pml4, new_va);
    uint64_t *new_leaf = vmm_get_leaf_entry_ptr(pml4, new_va);
    if (new_leaf && (*new_leaf & PAGE_FLAG_PRESENT))
      *new_leaf |= PAGE_FLAG_MLOCKED;
    vmm_lock_release();
  }

  // Tear down old mapping, keeping any bridge wrapper for the new node.
  void *keep_lvma = orig_vma->linux_vma;
  vma_linux_get(keep_lvma);
  if (private_pc)
    vfs_node_ref(vma_file);
  teardown_range(pml4, current, old_addr, aligned_old, true, "mremap move");
  vma_remove(&current->mm->vmas, old_addr, old_addr + aligned_old);

  // Register new VMA and hand it the preserved wrapper.
  int add_ret =
      private_pc
          ? vma_add(&current->mm->vmas, new_addr, new_addr + aligned_new, prot,
                    vma_flags, vma_fd, vma_offset, vma_file, orig_file_size)
          : vma_add(&current->mm->vmas, new_addr, new_addr + aligned_new, prot,
                    vma_flags, -1, 0, NULL, 0);
  if (private_pc)
    vfs_close(vma_file);
  if (add_ret < 0) {
    vma_linux_put(keep_lvma);
    spinlock_release(&current->mm->lock);
    return E_NOMEM;
  }
  if (keep_lvma && linuxkpi_vma_rebase)
    linuxkpi_vma_rebase(keep_lvma, new_addr, new_addr + aligned_new,
                        vma_offset);
  vma_attach_linux(&current->mm->vmas, new_addr, keep_lvma);
  vma_linux_put(keep_lvma);

  current->mm->mmap_next_addr =
      MAX(current->mm->mmap_next_addr, new_addr + aligned_new);

  spinlock_release(&current->mm->lock);
  return new_addr;
}

// Linux madvise advice values
#define MADV_NORMAL      0
#define MADV_RANDOM      1
#define MADV_SEQUENTIAL  2
#define MADV_DONTFORK    10
#define MADV_DOFORK      11
#define MADV_MERGEABLE   12
#define MADV_UNMERGEABLE 13
#define MADV_DONTDUMP    16
#define MADV_DODUMP      17
#define MADV_WIPEONFORK  18
#define MADV_KEEPONFORK  19
