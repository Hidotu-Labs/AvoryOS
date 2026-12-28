#include "vmm_fault_internal.h"

/* ---- Why the paging engine refused a fault --------------------------------
 *
 * A -1 is a death sentence for a kernel-mode fault, so every bail-out in
 * vmm_handle_page_fault() annotates itself and page_fault_handler() prints the
 * record through kpf_dump.c while the machine can still talk.
 *
 * Implemented in vmm_fault_check.c.
 */

/* Transparent huge pages. "madvise" (default) only backs VMAs that asked for
 * them (MAP_HUGETLB / MADV_HUGEPAGE). "always" also backs large anonymous
 * private VMAs on a write fault; read faults keep using the shared zero page
 * so an untouched mapping never costs 2 MB. Stacks and MADV_NOHUGEPAGE VMAs
 * are excluded.
 *
 * "madvise" also does this for very large VMAs while plenty of memory is free.
 * Those are the heaps of games and Java, which fill up densely and miss the
 * TLB all the time with 4 KB pages; Java asks for 2 MB pages only with
 * -XX:+UseTransparentHugePages. MAP_NORESERVE marks address space that will be
 * used sparsely and is left out. Ordinary desktop programs stay below the size,
 * so their memory use does not grow. vmm_collapse.c handles large programs that
 * get their memory in small steps. */
#define THP_LARGE_VMA (64ULL << 20)

static int vmm_handle_page_fault_inner(uint64_t cr2, uint64_t error_code,
                                       struct registers *regs);

static inline bool vma_wants_huge(uint64_t flags, uint64_t size,
                                  bool write_fault) {
  if (!(flags & MAP_ANONYMOUS) || vmm_thp_mode() == THP_MODE_NEVER)
    return false;
  if (flags & MAP_HUGEPAGE)
    return true;
  if (!write_fault || !(flags & MAP_PRIVATE) ||
      (flags & (MAP_NOHUGEPAGE | MAP_STACK | MAP_GROWSDOWN | MAP_SYSV_SHM)))
    return false;
  return vmm_thp_mode() == THP_MODE_ALWAYS ||
         (size >= THP_LARGE_VMA && !(flags & MAP_NORESERVE) &&
          vmm_thp_memory_plentiful());
}

/* Accounting wrapper: per-mm fault count and time, no global lock, so it is
 * cheap enough to stay on in every build. */
int vmm_handle_page_fault(uint64_t cr2, uint64_t error_code,
                          struct registers *regs) {
  struct thread *current = sched_get_current();
  struct mm_struct *mm = current ? current->mm : NULL;
  /* Always counted: /proc/PID/stat subtracts the major faults from it. */
  if (mm)
    __atomic_add_fetch(&mm->nr_faults, 1, __ATOMIC_RELAXED);
#ifdef MM_FAULT_PROF
  uint64_t t0 = rdtsc();
  int rc = vmm_handle_page_fault_inner(cr2, error_code, regs);
  if (mm) {
    uint64_t dt = rdtsc() - t0;
    int cls = (error_code & 0x1) ? 2 : (error_code & 0x2) ? 1 : 0;
    __atomic_add_fetch(&mm->fault_cycles, dt, __ATOMIC_RELAXED);
    __atomic_add_fetch(&mm->fault_class_count[cls], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&mm->fault_class_cycles[cls], dt, __ATOMIC_RELAXED);
  }
  return rc;
#else
  return vmm_handle_page_fault_inner(cr2, error_code, regs);
#endif
}

static int vmm_handle_page_fault_inner(uint64_t cr2, uint64_t error_code,
                                       struct registers *regs) {
  bool user_mode = (error_code & 0x4) != 0;
  bool write_fault = (error_code & 0x2) != 0;
  bool present_bit = (error_code & 0x1) != 0;
  bool exec_fault = (error_code & 0x10) != 0;

  struct thread *current = sched_get_current();
  if (!user_mode && present_bit && cpu_has_smap_flag &&
      cr2 <= USER_SPACE_LIMIT && regs && !(regs->rflags & (1ULL << 18))) {
    return PF_REJECT("SMAP violation: supervisor access to user memory with AC=0",
                     0, 0);
  }
  if (!current)
    return PF_REJECT("no current thread - fault outside any thread context", 0,
                     0);

  /* A kernel thread has no address space, so there is nothing to demand page
   * and no VMA to recover permissions from. Checked here because every path
   * below reaches through current->mm->lock, which would fault again inside
   * the fault handler and turn this reportable #PF into a double fault. */
  if (!current->mm)
    return PF_REJECT("thread has no address space (kernel thread)", 0, 0);

  uint64_t target_cr3 = current->cr3;
  if (target_cr3 == 0) {
    __asm__ volatile("mov %%cr3, %0" : "=r"(target_cr3));
    target_cr3 &= 0xFFFFFFFFFFFFF000ULL;
  }

  /* User demand paging keeps its own headroom: drop clean cache before the
   * allocator reaches zero (see vmm_fault_watermark_reclaim()). */
  if (user_mode)
    vmm_fault_watermark_reclaim();

  if (user_mode && !present_bit &&
      __atomic_load_n(&current->cgroup, __ATOMIC_RELAXED)) {
    bool irq_state = pf_enable_irqs_for_wait();
    int cg_rc = cgroupfs_mem_try_charge(current, PAGE_SIZE);
    pf_restore_irqs_after_wait(irq_state);
    if (cg_rc < 0)
      return 0; /* SIGKILL already queued by cgroup OOM killer */
  }

  /* Stop short of the last free page, see vmm_oom.c. */
  if (user_mode && (!present_bit || write_fault)) {
    static uint32_t reserve_tick[MAX_CPUS][16];
    struct cpu_info *rcpu = cpu_get_current();
    uint32_t rcid = (rcpu && rcpu->cpu_id < MAX_CPUS) ? rcpu->cpu_id : 0;
    if ((++reserve_tick[rcid][0] & 7u) == 0 &&
        pmm_get_free_pages() < vmm_oom_reserve_pages())
      vmm_fault_oom(current);
  }

  /* Swap faults must precede anonymous zero-fill/fault-around: a
   * compressed non-present PTE is data, never an empty mapping. */
  if (user_mode) {
    static uint32_t zram_press_tick[MAX_CPUS][16];
    struct cpu_info *zcpu = cpu_get_current();
    uint32_t zcid = (zcpu && zcpu->cpu_id < MAX_CPUS) ? zcpu->cpu_id : 0;
    if ((++zram_press_tick[zcid][0] & 63u) == 0 && zram_under_pressure()) {
      bool irq_state = pf_enable_irqs_for_wait();
      zram_balance();
      pf_restore_irqs_after_wait(irq_state);
    }
  }
  if (!present_bit && zram_has_stored_pages()) {
    bool irq_state = pf_enable_irqs_for_wait();
    int swapped = zram_fault(current->mm, target_cr3, cr2, write_fault, exec_fault);
    if (user_mode && swapped == -12) {
      vmm_fault_reclaim_on_failure();
      swapped = zram_fault(current->mm, target_cr3, cr2, write_fault, exec_fault);
    }
    pf_restore_irqs_after_wait(irq_state);
    if (swapped > 0) return 0;
    if (user_mode && swapped == -12) {
      kprintf("[VMM] OOM restoring a compressed page tid=%u\n", current->tid);
      vmm_fault_oom(current);
      return 0;
    }
    if (swapped < 0) return PF_REJECT("compressed swap fault failed", -swapped, cr2);
  }

  // Protection Key (PKU) violation (error code bit 5 = PK). Must run before
  // the CoW fast-path so a writable PTE with a disabled key isn't retried.
  if (error_code & 0x20)
    return PF_REJECT("protection key violation", cr2, error_code);

  if (present_bit && write_fault) {
    int handled = pf_write_to_present(cr2, error_code, regs, user_mode, current, target_cr3);
    if (handled != PF_CONTINUE)
      return handled;
  }

  // If we reach here for a PRESENT page, check if the VMA permissions allow this
  // access (e.g. if the page was previously PROT_NONE or missing USER/RW bits).
  if (present_bit) {
    return pf_present_page(cr2, error_code, regs, user_mode, write_fault, exec_fault, current, target_cr3);
  }

  // ---- VMA-based demand paging --------------------------------------------

  spinlock_acquire(&current->mm->lock);

  struct vma *vma = vma_find(&current->mm->vmas, cr2);

  if (!vma) {
    vma = pf_grow_stack(current, cr2);
  }

  uint64_t vma_prot = 0;
  uint8_t vma_pkey = 0;
  uint64_t vma_flags = 0;
  int vma_fd = -1;
  uint64_t vma_offset = 0;
  uint64_t vma_file_size = 0;
  uint64_t vma_start = 0;
  uint64_t vma_end = 0;
  vfs_node_t *shmem_pin __attribute__((cleanup(pf_shmem_put))) = NULL;
  void *vma_file_node = NULL;
  void *vma_linux = NULL;
  int vma_numa_policy = 0;
  uint64_t vma_numa_nodemask = 0;
  int vma_numa_preferred_node = 0;
  if (vma) {
    vma_prot = vma->prot;
    vma_flags = vma->flags;
    vma_fd = vma->fd;
    (void)vma_fd; // captured for future use (e.g. close-on-exec logic)
    vma_offset = vma->offset;
    vma_file_size = vma->file_size;
    vma_start = vma->start;
    vma_end = vma->end;
    vma_file_node = vma->file_node;
    if (tmpfs_is_shmem((vfs_node_t *)vma_file_node)) {
      shmem_pin = vma_file_node;
      vfs_node_ref(shmem_pin);
    }
    vma_numa_policy = vma->numa_policy;
    vma_numa_nodemask = vma->numa_nodemask;
    vma_numa_preferred_node = vma->numa_preferred_node;
    vma_pkey = vma->pkey;

    /* The Linux-facing bridge wrapper can go away the moment a concurrent
     * munmap removes this native VMA, and the imported driver's ->close
     * callback (TTM's clears vma->vm_private_data) would then run while a
     * fault on this CPU is still in flight - the fault reloads
     * vm_private_data and dereferences NULL.  The fault can also sleep
     * (TTM waits on a dma-fence), so mm->lock cannot be held across it
     * either.  Take a reference while the VMA is still pinned by mm->lock
     * and hold it until the fault returns: ->close only runs when the last
     * reference drops. */
    vma_linux = vma->linux_vma;
    if (vma_linux)
      vma_linux_get(vma_linux);
  }
  spinlock_release(&current->mm->lock);

  /* Imported Linux drivers can handle the fault themselves through
   * vm_ops->fault(); the bridge builds a struct vm_fault and installs PTEs
   * on their behalf if they ask for it. */
  if (vma_linux) {
    extern int linuxkpi_vma_fault(void *, unsigned long, unsigned long)
        __attribute__((weak));

    bool irq_state = pf_enable_irqs_for_wait();
    int driver_fault_result =
        linuxkpi_vma_fault ? linuxkpi_vma_fault(vma_linux, cr2, error_code)
                           : -1;
    pf_restore_irqs_after_wait(irq_state);
    if (linuxkpi_vma_fault && driver_fault_result == 0) {
      /* The driver fault can sleep (TTM waits on a dma-fence) and another
       * thread may have unmapped this range meanwhile.  A PTE it installed
       * then outlives the buffer object whose mapping is gone, so validate
       * the VMA again under mm->lock and drop the translation if it is no
       * longer the same mapping.  mm->lock -> vmm_lock is the established
       * order (see vmm_map_file_cluster()). */
      spinlock_acquire(&current->mm->lock);
      struct vma *still = vma_find(&current->mm->vmas, cr2);
      bool same_mapping = still && still->linux_vma == vma_linux;
      spinlock_release(&current->mm->lock);
      /* Tear the translation down before dropping the last reference: the
       * put may run ->close and free the buffer object behind it. */
      if (!same_mapping)
        vmm_unmap_page((uint64_t *)target_cr3, cr2 & ~0xFFFULL);
      vma_linux_put(vma_linux);
      if (!same_mapping)
        return PF_REJECT("driver mapping disappeared while the fault was in "
                         "flight (racing munmap)", cr2, 0);
      if (!user_mode &&
          vmm_virt_to_phys((uint64_t *)target_cr3, cr2 & ~0xFFFULL) == 0)
        return PF_REJECT("driver fault returned without mapping PTE in kernel mode",
                         cr2, 0);
      return 0;
    }
    vma_linux_put(vma_linux);
    /* A driver-owned VMA has no generic backing. Falling through here can
     * map fresh anonymous RAM after a GEM/TTM fault failed, so CPU uploads
     * and GPU accesses silently refer to different physical pages. */
    return PF_REJECT("driver rejected the fault in its own mapping", cr2,
                     (uint64_t)(int64_t)driver_fault_result);
  }

  if (!vma) {
    return pf_no_vma(cr2, error_code, regs, user_mode, current);
  }

  // PROT_NONE enforcement — reserves address space but forbids all access.
  if (vma_prot == PROT_NONE) {
    return PF_REJECT("VMA covering the address is PROT_NONE", vma_start,
                     vma_end);
  }

  // Write to read-only VMA.
  if (write_fault && !(vma_prot & PROT_WRITE)) {
    return PF_REJECT("write to a read-only VMA", vma_prot, vma_start);
  }

  // SysV Shared Memory demand-paging
  if (vma_flags & MAP_SYSV_SHM) {
    return pf_sysv_shm(cr2, error_code, regs, current, target_cr3, vma_linux, vma_offset, vma_start, vma_end);
  }

  // Device-physical mapping (framebuffer): map a window of pages around the
  // fault instead of the whole range at mmap() time.  Same lock order as the
  // SHM branch: mm->lock, then the PTE lock inside vmm_map_page_if_unmapped().
  vfs_node_t *dev_node = (vfs_node_t *)vma_file_node;
  if (dev_node && dev_node->mmap_phys_pte_flags && VFS_OP(dev_node, mmap_phys_fault)) {
    return pf_device_window(cr2, error_code, regs, current, target_cr3, vma_linux, dev_node);
  }

  void *frame = NULL;
  bool cow_mapping = false;
  bool refault_mapping = false;
  vfs_node_t *node = (vfs_node_t *)vma_file_node;
  /* A private mount namespace maps files through view nodes. The pages belong
   * to the file behind them: with a cache per view, each process copied the
   * libraries it mapped, and what it wrote to a shared mapping was lost,
   * because writeback looks for the dirty page in the file's own cache. */
  vfs_node_t *cache_node = vfs_backing_node(node);
  uint64_t shmem_offset = UINT64_MAX; /* set if the frame is the file's own */
  if (shmem_pin) {
    bool no_memory = false;
    uint64_t page_offset = (cr2 & ~0xFFFULL) - vma_start;
    uint64_t file_offset = vma_offset + page_offset;
    uint64_t file_bytes = vma_file_size;
    bool private_tail = (vma_flags & MAP_ELF_LOAD) &&
                        (vma_flags & 3) == MAP_PRIVATE &&
                        (page_offset >= file_bytes ||
                         file_bytes - page_offset < PAGE_SIZE);
    if (private_tail) {
      /* ELF p_filesz can end inside a tmpfs storage page, before section
       * headers or other file contents. The remainder belongs to BSS, not
       * to the file: copying the whole storage page poisons global pointers.
       * Pure BSS pages must also work beyond the file's EOF. Never zero the
       * storage page itself, since other mappings still expose those bytes. */
      frame = vmm_alloc_page_numa(vma_numa_policy, vma_numa_nodemask,
                                 vma_numa_preferred_node, cr2);
      if (!frame) {
        if (user_mode)
          goto wait_for_memory;
        return PF_REJECT("PMM out of memory for private shmem tail", page_offset, file_bytes);
      }
      page_zero(PHYS_TO_VIRT((uint64_t)frame));
      if (page_offset < file_bytes) {
        void *storage = (void *)tmpfs_fault_page(node, file_offset, &no_memory);
        if (!storage) {
          pmm_decref(frame);
          if (user_mode && no_memory)
            goto wait_for_memory;
          return PF_REJECT("shmem tail unavailable or past EOF", file_offset, node->length);
        }
        memcpy(PHYS_TO_VIRT((uint64_t)frame),
               PHYS_TO_VIRT((uint64_t)storage), file_bytes - page_offset);
        pmm_decref(storage);
      }
    } else {
      frame = (void *)tmpfs_fault_page(node, file_offset, &no_memory);
      if (!frame) {
        if (user_mode && no_memory)
          goto wait_for_memory;
        return PF_REJECT("shmem page unavailable or past EOF", file_offset, node->length);
      }
      cow_mapping = (vma_flags & 3) == MAP_PRIVATE;
      shmem_offset = file_offset;

      // Proactively cluster adjacent already-cached tmpfs pages
      vmm_map_tmpfs_cluster((uint64_t *)target_cr3, cr2, node, current->mm,
                            vma_start, vma_end, vma_offset, vma_file_size,
                            vma_flags, vma_prot, vma_linux);
    }
  } else if (node && (node->flags & FS_TYPE_MASK) == FS_FILE) {
    struct pf_area area = {
        .driver_vma = vma_linux,
        .offset = vma_offset,
        .start = vma_start,
        .end = vma_end,
        .flags = vma_flags,
        .prot = vma_prot,
        .file_size = vma_file_size,
        .numa_policy = vma_numa_policy,
        .numa_nodemask = vma_numa_nodemask,
        .numa_preferred_node = vma_numa_preferred_node,
    };
    struct pf_frame out;
    int handled = pf_file_page(&area, &out, cr2, error_code, regs, user_mode, write_fault, current, target_cr3, node, cache_node);
    if (handled == PF_WAIT_FOR_MEMORY)
      goto wait_for_memory;
    if (handled == PF_RETRY_INSTRUCTION)
      goto retry_instruction;
    if (handled != PF_CONTINUE)
      return handled;
    frame = out.frame;
    cow_mapping = out.cow;
    refault_mapping = out.refault;
  } else {
    // ---- Anonymous zero-fill-on-demand -------------------------------------

    // Try to satisfy the fault with a 2 MB huge page when the VMA requests it.
    // All four conditions must hold for a huge page to be installed:
    //   1. VMA is flagged MAP_HUGEPAGE (set by madvise or MAP_HUGETLB)
    //   2. The 2 MB-aligned base of the fault address falls inside the VMA
    //   3. The VMA covers the entire 2 MB region starting at that base
    //   4. PMM can hand us a 2 MB-aligned physical block (order-9 buddy)
    //
    // If any condition fails we fall through to the ordinary 4 KB path.
    if (vma_wants_huge(vma_flags, vma_end - vma_start, write_fault)) {
#define HUGE_PAGE_SIZE (2ULL * 1024 * 1024)
      uint64_t hp_base = cr2 & ~(HUGE_PAGE_SIZE - 1ULL); // 2 MB-align down
      /* Skip the 2 MB allocate+zero when a page table already covers the
       * range (earlier 4 KB faults, a split): vmm_map_huge_page() would
       * refuse it and every later fault here would repeat the waste. */
      /* When memory is short, 2 MB for one touched byte only adds swapping. */
      if (hp_base >= vma_start && hp_base + HUGE_PAGE_SIZE <= vma_end &&
          !zram_under_pressure() &&
          vmm_huge_slot_free((uint64_t *)target_cr3, hp_base)) {
        void *huge_phys = vmm_alloc_huge_page_numa(vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
        if (huge_phys) {
          // Zero the entire 2 MB frame.
          page_zero_huge((void *)((uint64_t)huge_phys + pmm_get_hhdm_offset()));

          /* Allocation/zeroing ran without mm->lock. Revalidate before
           * publishing, just like the ordinary 4 KB fault path: a peer may
           * have replaced this range with a file or driver mapping. */
          spinlock_acquire(&current->mm->lock);
          struct vma *w = vma_find(&current->mm->vmas, cr2);
          bool valid = w &&
                       !w->file_node &&
                       !w->linux_vma && w->prot == vma_prot &&
                       w->flags == vma_flags && hp_base >= w->start &&
                       hp_base + HUGE_PAGE_SIZE <= w->end;
          bool installed = valid &&
              vmm_map_huge_page((uint64_t *)target_cr3, hp_base,
                                (uint64_t)huge_phys, dp_build_flags(w->prot));
          spinlock_release(&current->mm->lock);
          if (installed) {
            // Success — the whole 2 MB region is now mapped.
            return 0;
          }
          // Map failed (e.g. OOM for intermediate page table) — free and
          // fall through to the 4 KB path below.
          pmm_free_pages(huge_phys, 512);
          if (!valid)
            return 0; // Retry against the replacement VMA.
        }
        // PMM OOM for 2 MB block — fall through to 4 KB allocation.
      }
#undef HUGE_PAGE_SIZE
    }

    /* A nearly full region of a large program becomes one 2 MB page.
     * Keep synchronous collapse off the default THP_MODE_MADVISE fault path
     * so startup heap growth does not stall faulting threads with inline 2 MB
     * copies and full-address-space walks. */
    if (vmm_thp_mode() == THP_MODE_ALWAYS && write_fault && user_mode &&
        (vma_flags & MAP_PRIVATE) && (vma_flags & MAP_ANONYMOUS)) {
      bool irq_state = pf_enable_irqs_for_wait();
      bool collapsed = false;
      if (hal_irq_enabled()) {
        sched_hold_enter();
        collapsed = vmm_collapse_on_fault(current->mm, target_cr3, cr2);
        sched_hold_exit();
      }
      pf_restore_irqs_after_wait(irq_state);
      if (collapsed)
        return 0;
    }

    // Zero-Page Sharing: a read fault on a private anonymous mapping shares
    // the global zero page (read-only + COW) instead of allocating a frame.
    // The first write to the page breaks CoW via the dedicated zero-page path
    // above (fresh zeroed frame, never a write to the shared page). This is
    // the standard demand-paging tradeoff: read-mostly pages cost one light
    // fault with no allocation or zeroing, while read-then-write pages pay a
    // second (CoW-break) fault. Write faults skip this and allocate directly.
    //
    // Fault-around: the faulting page is ~370 ns of fixed cost (entry/exit,
    // two mm->lock sections, two VMA lookups) even with nothing to allocate,
    // so mapping one page per fault caps a 4 MB scan at ~380 us. Like Linux
    // (fault_around_bytes = 64K), one fault maps up to the next 16 pages in
    // the same VMA. Zero pages consume no frames, so over-mapping is free —
    // and every eliminated fault saves the whole fixed cost.
#define FAULT_AROUND_PAGES 16
    if (!write_fault && (vma_flags & MAP_PRIVATE) &&
        (vma_flags & MAP_ANONYMOUS)) {
      uint64_t zp = pmm_get_zero_page_phys();
      if (zp) {
        uint64_t fault_page = cr2 & ~0xFFFULL;
        /* One lock hold per 16 pages, not one per page: the per-page
         * vmm_lock round-trip (CLI/STI + MFENCE + drain attempt) was
         * ~130 ns x 16, most of the fault-around cost. Lock order
         * mm->lock -> vmm_lock matches the CoW path above, and the window
         * is clamped to the VMA found under the same hold, so a racing
         * munmap/mprotect cannot leave zero pages outside the VMA. */
        spinlock_acquire(&current->mm->lock);
        struct vma *w = vma_find(&current->mm->vmas, fault_page);
        if (w && (w->flags & MAP_PRIVATE) &&
            (w->flags & MAP_ANONYMOUS) && !w->file_node && !w->linux_vma &&
            w->prot == vma_prot && w->flags == vma_flags) {
          uint64_t flags =
              (dp_build_flags(w->prot) & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
          uint64_t win_end = fault_page + (uint64_t)FAULT_AROUND_PAGES * PAGE_SIZE;
          if (win_end < fault_page || win_end > w->end)
            win_end = w->end;
          vmm_lock_acquire_for((uint64_t *)target_cr3, fault_page);
          for (uint64_t va2 = fault_page; va2 < win_end;
               va2 += PAGE_SIZE) {
            if (!vmm_page_present_nolock((uint64_t *)target_cr3, va2)) {
              bool changed = false;
              vmm_map_page_locked((uint64_t *)target_cr3, va2, zp, flags,
                                  &changed);
            }
          }
          vmm_lock_release();
          spinlock_release(&current->mm->lock);
          return 0;
        }
        spinlock_release(&current->mm->lock);
        /* Never fall back to an unlocked install using the old VMA's
         * permissions. Retry the instruction against its current mapping. */
        return 0;
      }
    }
#undef FAULT_AROUND_PAGES

    // 4 KB fallback (always correct, also handles non-huge VMAs).
    if (write_fault && !vma_file_node && !vma_linux && vma_numa_policy == MPOL_DEFAULT &&
        vmm_anon_write_cluster(current, target_cr3, cr2 & PAGE_MASK,
                               vma_start, vma_end, vma_prot, vma_flags))
      return 0;

    // Prefer an idle-zeroed frame; fall back to alloc+zero inline.
    bool pre_zeroed = false;
    frame = vmm_zero_pool_usable(vma_numa_policy) ? vmm_anon_zeroed_page()
                                                  : NULL;
    if (frame) {
      pre_zeroed = true;
    } else {
      frame = vmm_alloc_page_numa(vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
    }

    if (!frame) {
      // Reclaim before giving up: deferred frees may be parked on the drain
      // queue and clean file-cache pages are droppable. pmm_pcp_drain_all()
      // returns the zero pool plus every CPU's parked frames to the buddy
      // lists — a fault allocation can otherwise fail while those frames
      // still count as free. Failing here kills a userspace thread, so one
      // bounded recovery pass is worth it.
      vmm_drain_deferred_work();
      pmm_pcp_drain_all();
      mm_file_cache_reclaim(64);
      frame = vmm_alloc_page_numa(vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
    }

    if (!frame) {
      /* Escalated pass: the first pass only returns parked frames and the
       * current mm's file cache. Under desktop pressure the bulk of the
       * reclaimable memory sits elsewhere (TTM/driver pools, empty kernel
       * slabs, files no longer mapped in this mm), so ask every subsystem
       * that can hand pages back before declaring OOM. IRQs are opened
       * around the reclaim: none of it runs from a nested hard-IRQ fault,
       * and shrinkers may wait on locks held by interrupt handlers. */
      vmm_fault_reclaim_on_failure();
      frame = vmm_alloc_page_numa(vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
    }

    if (!frame) {
      size_t free_buddy = pmm_get_free_pages();
      size_t free_all = pmm_get_free_pages_including_pcp();
      kprintf("[VMM] OOM demand-page alloc=4KB cr2=%016llx page=%016llx "
            "rip=%016llx rsp=%016llx err=%016llx vma=[%016llx-%016llx) "
            "prot=%llx flags=%llx huge=%u free_pages=%llu free_pages_pcp=%llu "
            "tid=%u comm='%s' mode=%s\n",
            (unsigned long long)cr2,
            (unsigned long long)(cr2 & ~0xFFFULL),
            (unsigned long long)(regs ? regs->rip : 0),
            (unsigned long long)(regs ? regs->rsp : 0),
            (unsigned long long)error_code,
            (unsigned long long)vma_start,
            (unsigned long long)vma_end,
            (unsigned long long)vma_prot,
            (unsigned long long)vma_flags,
            (vma_flags & MAP_HUGEPAGE) ? 1U : 0U,
            (unsigned long long)free_buddy,
            (unsigned long long)free_all,
            current ? current->tid : 0,
            (current && current->comm[0]) ? current->comm : "?",
            user_mode ? "user" : "kernel");
      if (user_mode) {
        /* Kill the whole process, not just the faulting thread. A lone dead
         * thread leaves every lock it held and every sibling in an
         * undefined state (2026-10-16: a dead KDE TaskController thread and
         * a Firefox content process kept running around the corpse), and
         * the address space's memory is not released until a thread that
         * does not exist finishes exiting. This matches the fatal-signal
         * default action and Linux's fault-path OOM handling. */
        vmm_fault_oom(current);
        return 0;
      }
      return PF_REJECT("PMM out of memory while demand paging a 4KB page",
                       vma_start, vma_end);
    }
    if (!pre_zeroed)
      page_zero(PHYS_TO_VIRT((uint64_t)frame));
  }

  // ---- Map the faulting page ----------------------------------------------

  // The frame was prepared without mm->lock (file I/O is slow). Another
  // thread may have munmapped and reused this range meanwhile. Merely checking
  // that *some* VMA still covers the address is insufficient: it could now be
  // a different anonymous/file mapping, and installing this frame would
  // silently corrupt the new mapping (including allocator metadata).
  bool reclaimed_pt = false;
retry_demand_map:
  spinlock_acquire(&current->mm->lock);
  struct vma *recheck = vma_find(&current->mm->vmas, cr2);
  uint64_t page_vaddr = cr2 & PAGE_MASK;
  uint64_t original_page_offset =
      vma_offset + (page_vaddr >= vma_start ? page_vaddr - vma_start : 0);
  uint64_t current_page_offset =
      recheck && page_vaddr >= recheck->start
          ? recheck->offset + (page_vaddr - recheck->start)
          : UINT64_MAX;
  bool same_mapping =
      recheck && recheck->prot == vma_prot && recheck->flags == vma_flags &&
      recheck->fd == vma_fd && current_page_offset == original_page_offset &&
      recheck->file_size == vma_file_size &&
      recheck->file_node == vma_file_node && recheck->linux_vma == vma_linux;
  /* A truncate or hole punch may have taken the page out of the file since. It
   * unmaps under mm->lock, so a page still in the file here is found there. */
  if (same_mapping && shmem_offset != UINT64_MAX)
    same_mapping = tmpfs_page_is_current(node, shmem_offset, (uint64_t)frame);
  if (!same_mapping) {
    spinlock_release(&current->mm->lock);
    if (!node) {
      pmm_free_page(frame);
    } else {
      pmm_decref((void *)frame);
    }
    /* The fault raced with munmap/mmap/mprotect while the frame was being
     * prepared.  Do not turn that transient race into SIGSEGV: retry the
     * instruction so the page-fault path resolves the address against the
     * current VMA (or rejects it if it is really unmapped/protected). */
    vma_linux_put(vma_linux);
    return 0;
  }

  uint64_t flags = dp_build_flags(vma_prot) | page_flag_pkey(vma_pkey);
  if (cow_mapping)
    flags = (flags & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
  if (refault_mapping)
    flags |= PAGE_FLAG_REFAULT;
  if (write_fault && (flags & PAGE_FLAG_RW))
    flags |= PAGE_FLAG_D;
  uint64_t vpage = cr2 & ~0xFFFULL;
  bool mapped = vmm_map_page_if_unmapped((uint64_t *)target_cr3, vpage,
                                         (uint64_t)frame, flags);
  uint64_t existing_phys =
      mapped ? 0 : vmm_virt_to_phys((uint64_t *)target_cr3, vpage);
  bool swapped_while_preparing = false;
  if (!mapped && !existing_phys && vpage <= USER_SPACE_LIMIT) {
    vmm_lock_acquire_for((uint64_t *)target_cr3, vpage);
    uint64_t *pte = vmm_get_pte_ptr((uint64_t *)target_cr3, vpage);
    swapped_while_preparing = pte && zram_pte_slot(*pte);
    vmm_lock_release();
  }
  spinlock_release(&current->mm->lock);
  if (!mapped) {
    // If another thread already mapped this page while we prepared the frame:
    if (existing_phys || swapped_while_preparing) {
      if (!node) {
        pmm_free_page(frame);
      } else {
        pmm_decref((void *)frame);
      }
      return 0; // Handled concurrently by another thread!
    }

    if (user_mode && !reclaimed_pt) {
      reclaimed_pt = true;
      vmm_fault_reclaim_on_failure();
      goto retry_demand_map;
    }

    if (!node) {
      pmm_free_page(frame);
    } else {
      pmm_decref((void *)frame);
    }
    kprintf("%s", ("[VMM] Fatal PT alloc failure in paging engine\n"));
    if (user_mode) {
      vmm_fault_oom(current);
      return 0;
    }
    return PF_REJECT("no memory left for an intermediate page table", vpage,
                     flags);
  }

  return 0;

  /* The address is valid, only memory or a slow disk is missing. That is not
   * an access error: wait, then let the program run the instruction again. */
wait_for_memory:
  vmm_fault_oom(current);
retry_instruction:
  vma_linux_put(vma_linux);
  return 0;
}
