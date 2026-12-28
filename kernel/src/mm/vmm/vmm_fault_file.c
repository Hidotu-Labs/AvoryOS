#include "vmm_fault_internal.h"

/* Device-physical VMAs (fb_dev_mmap) fault in windows of this size: one
 * fault maps the aligned window around it, so a streaming writer takes one
 * fault per window instead of one per 4 KiB page. */
#define MMAP_PHYS_WINDOW_BYTES (64ULL * PAGE_SIZE)

/* Bad user pointers can fault on several worker threads at once.  Printing an
 * entire VMA tree for each one floods and interleaves the serial log; keep a
 * few representative records and retain a suppression count for the rest. */
static volatile uint32_t no_vma_user_log_count;

static inline bool vma_wants_file_huge(uint64_t flags, uint64_t prot,
                                       bool write_fault) {
  if (write_fault || (prot & PROT_WRITE) || vmm_thp_mode() == THP_MODE_NEVER)
    return false;
  if (flags & (MAP_NOHUGEPAGE | MAP_STACK | MAP_GROWSDOWN))
    return false;
  return (flags & MAP_HUGEPAGE) ||
         vmm_thp_mode() == THP_MODE_ALWAYS;
}

/* A fault on a present page: put back the rights its VMA allows. */
int pf_present_page(uint64_t cr2, uint64_t error_code,
                           struct registers *regs, bool user_mode,
                           bool write_fault, bool exec_fault,
                           struct thread *current, uint64_t target_cr3) {
  const char *why = user_mode
                        ? "present page: no VMA covers it, permissions could "
                          "not be recovered"
                        : "present page: ring-0 fault outside any VMA "
                          "(protection violation)";
  uint64_t vma_prot = 0;
uint8_t vma_pkey = 0;
  uint64_t vma_start = 0;
  spinlock_acquire(&current->mm->lock);
  struct vma *v = vma_find(&current->mm->vmas, cr2);
  if (v && v->prot != PROT_NONE) {
    vma_prot = v->prot;
    vma_start = v->start;
    bool allowed = true;
    if (write_fault && !(v->prot & PROT_WRITE)) allowed = false;
    if (exec_fault && !(v->prot & PROT_EXEC)) allowed = false;
    if (!write_fault && !exec_fault && !(v->prot & PROT_READ)) allowed = false;
    if (!allowed)
      why = "present page: VMA permissions forbid this access";

    if (allowed) {
      uint64_t *pml4 = (uint64_t *)PHYS_TO_VIRT(target_cr3);
      uint64_t virt = cr2 & PAGE_MASK;
      if (pml4[(virt >> 39) & 511] & PAGE_FLAG_PRESENT) {
        uint64_t *pdpt = (uint64_t *)PHYS_TO_VIRT(pml4[(virt >> 39) & 511] & PAGE_MASK);
        if ((pdpt[(virt >> 30) & 511] & PAGE_FLAG_PRESENT) && !(pdpt[(virt >> 30) & 511] & PAGE_FLAG_PS)) {
          uint64_t *pd = (uint64_t *)PHYS_TO_VIRT(pdpt[(virt >> 30) & 511] & PAGE_MASK);
          if ((pd[(virt >> 21) & 511] & PAGE_FLAG_PRESENT) && !(pd[(virt >> 21) & 511] & PAGE_FLAG_PS)) {
            uint64_t *pt = (uint64_t *)PHYS_TO_VIRT(pd[(virt >> 21) & 511] & PAGE_MASK);
            uint64_t *pte = &pt[(virt >> 12) & 511];
            vmm_lock_acquire_for(pml4, virt);
            uint64_t old = *pte;
            if (old & PAGE_FLAG_PRESENT) {
              /* mprotect() on another CPU usually fixed the entry already
               * and this fault is only late. Otherwise restore the rights,
               * but never make a page writable that others share: the zero
               * page, a file's cached page, or one shared by fork or KSM. */
              bool usable = (old & PAGE_FLAG_USER) &&
                            (!exec_fault || !(old & PAGE_FLAG_NX)) &&
                            (!write_fault || (old & PAGE_FLAG_RW));
              if (!usable)
                *pte = vmm_entry_with_prot(old, v->prot,
                                           (v->flags & 3) == MAP_PRIVATE) |
                       page_flag_pkey(v->pkey);
              uint64_t flags = *pte;
              pml4[(virt >> 39) & 511] |= (PAGE_FLAG_USER | (flags & PAGE_FLAG_RW));
              pdpt[(virt >> 30) & 511] |= (PAGE_FLAG_USER | (flags & PAGE_FLAG_RW));
              pd[(virt >> 21) & 511] |= (PAGE_FLAG_USER | (flags & PAGE_FLAG_RW));
              vmm_lock_release();
              vmm_flush_tlb(virt);
              spinlock_release(&current->mm->lock);
              return 0; // Recovered PTE permissions from VMA
            }
            vmm_lock_release();
            why = "present page: PTE vanished underneath the permission "
                  "recovery walk";
          } else {
            why = "present page: walk stopped at a missing PD or a huge page";
          }
        } else {
          why = "present page: walk stopped at a missing PDPT or a huge page";
        }
      } else {
        why = "present page: walk stopped at an absent PML4E";
      }
    }
  } else if (v) {
    vma_start = v->start;
    why = "present page: VMA is PROT_NONE";
  }
  spinlock_release(&current->mm->lock);

  /* Programs that handle SIGSEGV on purpose do this thousands of times. */
  if (user_mode && KLOG_RATELIMITED("VMM protection fault"))
    kprintf("[VMM] Protection fault on present page at CR2=0x%016llX RIP=0x%016llX err=0x%016llX\n",
            (unsigned long long)cr2, (unsigned long long)regs->rip,
            (unsigned long long)error_code);
  return PF_REJECT(why, vma_prot, vma_start);
}

/* No VMA covers the address: report it and refuse the access. */
int pf_no_vma(uint64_t cr2, uint64_t error_code,
                     struct registers *regs, bool user_mode,
                     struct thread *current) {
  // No VMA covers this address — genuine segfault.
  if (user_mode) {
    void *handler = (void *)current->signal_handlers[10].sa_handler;
    bool has_custom_handler = (handler != NULL && handler != (void *)1);
    if (!has_custom_handler) {
      uint32_t seen = __atomic_add_fetch(&no_vma_user_log_count, 1,
                                         __ATOMIC_RELAXED);
      if (seen <= 8 || (seen & 0xFFu) == 0) {
        kprintf("%s", ("[VMM] user fault outside VMA cr2="));
        kprintf("0x%016llX", (unsigned long long)(cr2));
        kprintf("%s", (" rip="));
        kprintf("0x%016llX", (unsigned long long)(regs->rip));
        kprintf("%s", (" err="));
        kprintf("0x%016llX", (unsigned long long)(error_code));
        kprintf("%s", (" tid="));
        kprintf("%llu", (unsigned long long)(current->tid));
        kprintf("%s", (" comm='"));
        kprintf("%s", (current->comm));
        kprintf("%s", ("' count="));
        kprintf("%llu", (unsigned long long)(seen));
        kprintf("%s", ("\n"));
        /* Preserve the user register state at the fault. In particular,
         * null reads inside user code need the base/index registers to
         * distinguish a bad pointer from a bad syscall or VMM mapping. */
        kprintf("%s", ("[VMM] user fault regs rax=")); kprintf("0x%016llX", (unsigned long long)(regs->rax));
        kprintf("%s", (" rbx=")); kprintf("0x%016llX", (unsigned long long)(regs->rbx));
        kprintf("%s", (" rcx=")); kprintf("0x%016llX", (unsigned long long)(regs->rcx));
        kprintf("%s", (" rdx=")); kprintf("0x%016llX", (unsigned long long)(regs->rdx));
        kprintf("%s", (" rsi=")); kprintf("0x%016llX", (unsigned long long)(regs->rsi));
        kprintf("%s", (" rdi=")); kprintf("0x%016llX", (unsigned long long)(regs->rdi));
        kprintf("%s", (" rbp=")); kprintf("0x%016llX", (unsigned long long)(regs->rbp));
        kprintf("%s", (" rsp=")); kprintf("0x%016llX", (unsigned long long)(regs->rsp));
        kprintf("%s", ("\n[VMM] user fault regs r8=")); kprintf("0x%016llX", (unsigned long long)(regs->r8));
        kprintf("%s", (" r9=")); kprintf("0x%016llX", (unsigned long long)(regs->r9));
        kprintf("%s", (" r10=")); kprintf("0x%016llX", (unsigned long long)(regs->r10));
        kprintf("%s", (" r11=")); kprintf("0x%016llX", (unsigned long long)(regs->r11));
        kprintf("%s", (" r12=")); kprintf("0x%016llX", (unsigned long long)(regs->r12));
        kprintf("%s", (" r13=")); kprintf("0x%016llX", (unsigned long long)(regs->r13));
        kprintf("%s", (" r14=")); kprintf("0x%016llX", (unsigned long long)(regs->r14));
        kprintf("%s", (" r15=")); kprintf("0x%016llX", (unsigned long long)(regs->r15));
        kprintf("%s", ("\n[VMM] user TLS fs="));
        kprintf("0x%016llX", (unsigned long long)(rdmsr(0xC0000100)));
        kprintf("%s", (" gs="));
        /* isr_common_stub already executed SWAPGS for this user fault. */
        kprintf("0x%016llX", (unsigned long long)(rdmsr(0xC0000102)));
        kprintf("%s", (" tracked_fs=")); kprintf("0x%016llX", (unsigned long long)(current->fs_base));
        kprintf("%s", (" tracked_gs=")); kprintf("0x%016llX", (unsigned long long)(current->gs_base));
        kprintf("%s", ("\n"));
      } else if (seen == 9) {
        kprintf("%s", ("[VMM] repeated user no-VMA faults suppressed; sampling "
                  "every 256th (counter is global)\n"));
      }
    }
    return PF_REJECT("no VMA covers the faulting address", cr2, 0);
  }

  if (!user_mode && cr2 <= USER_SPACE_LIMIT) {
    if (regs && extable_has_entry(regs->rip)) {
      return PF_REJECT("kernel read of a user address at a guarded (extable) "
                       "instruction", cr2, regs->rip);
    }
    /* Capture the unguarded fault before ordinary logging can take locks. */
    kpf_dump_thread_fault(regs, cr2);
    kprintf("%s", ("[VMM] kernel access faulted on user address cr2="));
    kprintf("0x%016llX", (unsigned long long)(cr2));
    kprintf("%s", (" rip="));
    kprintf("0x%016llX", (unsigned long long)(regs->rip));
    kprintf("%s", (" tid="));
    kprintf("%llu", (unsigned long long)(current->tid));
    kprintf("%s", (" comm='"));
    kprintf("%s", ((current->comm[0]) ? current->comm : "?"));
    kprintf("%s", ("' err="));
    kprintf("0x%016llX", (unsigned long long)(regs->err_code));
    kprintf("%s", ("\n"));

    if (current->state == THREAD_DEAD || current->state == THREAD_ZOMBIE) {
      while (1) {
        sched_yield();
      }
    }

    process_do_exit(11); // SIGSEGV
  }
  if (!user_mode || KLOG_RATELIMITED("VMM segmentation fault"))
    kprintf("[VMM] Segmentation fault at CR2=0x%016llX RIP=0x%016llX tid=%llu comm='%s'\n",
            (unsigned long long)cr2, (unsigned long long)regs->rip,
            (unsigned long long)current->tid, current->comm);
  return PF_REJECT(user_mode
                       ? "no VMA covers the faulting address"
                       : "kernel address is not covered by a VMA, so there is "
                         "nothing to demand page (higher-half mapping missing?)",
                   cr2, 0);
}

/* Demand paging for System V shared memory. */
int pf_sysv_shm(uint64_t cr2, uint64_t error_code,
                       struct registers *regs, struct thread *current,
                       uint64_t target_cr3, void *vma_linux,
                       uint64_t vma_offset, uint64_t vma_start,
                       uint64_t vma_end) {
  uint64_t fault_page = cr2 & ~0xFFFULL;
  uint64_t seg_offset = vma_offset + (fault_page - vma_start);
  uint32_t shmid = (uint32_t)(seg_offset >> 32);
  uint32_t page_idx = (uint32_t)seg_offset / PAGE_SIZE;

  uint64_t phys = shm_get_or_alloc_page(shmid, page_idx);
  if (!phys) {
    vma_linux_put(vma_linux);
    return PF_REJECT("SHM failed to get or allocate page", vma_start, vma_end);
  }

  spinlock_acquire(&current->mm->lock);
  struct vma *recheck = vma_find(&current->mm->vmas, fault_page);
  if (!recheck || !(recheck->flags & MAP_SYSV_SHM) ||
      fault_page < recheck->start || fault_page >= recheck->end ||
      recheck->offset + (fault_page - recheck->start) != seg_offset) {
    spinlock_release(&current->mm->lock);
    pmm_decref((void *)phys);
    vma_linux_put(vma_linux);
    return 0; // raced with munmap/shmdt, retry
  }

  uint64_t page_flags = dp_build_flags(recheck->prot);

  bool installed = vmm_map_page_if_unmapped((uint64_t *)target_cr3,
                                            fault_page, phys, page_flags);
  if (!installed) {
    pmm_decref((void *)phys);
  }
  spinlock_release(&current->mm->lock);
  vma_linux_put(vma_linux);
  return 0;
}

/* Map a window of device pages around the fault. */
int pf_device_window(uint64_t cr2, uint64_t error_code,
                            struct registers *regs, struct thread *current,
                            uint64_t target_cr3, void *vma_linux,
                            vfs_node_t *dev_node) {
  uint64_t fault_page = cr2 & ~0xFFFULL;
  uint64_t win_start = fault_page & ~((uint64_t)MMAP_PHYS_WINDOW_BYTES - 1);
  uint64_t win_end = win_start + MMAP_PHYS_WINDOW_BYTES;
  bool faulted = false;

  spinlock_acquire(&current->mm->lock);
  struct vma *recheck = vma_find(&current->mm->vmas, fault_page);
  if (!recheck || recheck->file_node != (void *)dev_node ||
      fault_page < recheck->start || fault_page >= recheck->end) {
    spinlock_release(&current->mm->lock);
    vma_linux_put(vma_linux);
    return 0; // raced with munmap, retry
  }
  uint64_t lo = win_start > recheck->start ? win_start : recheck->start;
  uint64_t hi = win_end < recheck->end ? win_end : recheck->end;
  for (uint64_t va = lo; va < hi; va += PAGE_SIZE) {
    uint64_t phys = dev_node->ops->mmap_phys_fault(
        dev_node, recheck->offset + (va - recheck->start));
    if (!phys) {
      break;
    }
    vmm_map_page_if_unmapped((uint64_t *)target_cr3, va, phys,
                             dev_node->mmap_phys_pte_flags);
    if (va == fault_page)
      faulted = true;
  }
  spinlock_release(&current->mm->lock);
  vma_linux_put(vma_linux);
  if (!faulted)
    return PF_REJECT("device mapping has no physical page at the faulting "
                     "address", cr2, 0);
  return 0;
}

/* Grow a stack VMA down to the faulting address. mm->lock is held. */
struct vma *pf_grow_stack(struct thread *current, uint64_t cr2) {
  // Try automatic stack growth (GROWSDOWN VMA within 8 MB).
  struct vma *vma = vma_find_growdown(&current->mm->vmas, cr2, 8 * 1024 * 1024);
  if (vma) {
    uint64_t old_start = vma->start;
    uint64_t old_end = vma->end;
    uint64_t new_start = cr2 & ~0xFFFULL;
    uint64_t prot = vma->prot;
    uint64_t flags = vma->flags;
    int fd = vma->fd;
    uint64_t offset = vma->offset;
    /* Stack VMAs are anonymous, but a MAP_GROWSDOWN file mapping can carry
     * a bridge wrapper; keep it across the remove/re-add (P2 gap). */
    void *keep_lvma = vma->linux_vma;

    vma_linux_get(keep_lvma);
    vma_remove(&current->mm->vmas, old_start, old_end);
    if (vma_add(&current->mm->vmas, new_start, old_end, prot, flags, fd,
                offset, NULL, 0) != 0) {
      kprintf("%s", ("[VMM] Stack expansion failed (overlap?) for CR2="));
      kprintf("0x%016llX", (unsigned long long)(cr2));
      kprintf("%s", ("\n"));
      if (vma_add(&current->mm->vmas, old_start, old_end, prot, flags, fd,
                  offset, NULL, 0) == 0)
        vma_attach_linux(&current->mm->vmas, old_start, keep_lvma);
      vma = NULL;
    } else {
      vma_attach_linux(&current->mm->vmas, new_start, keep_lvma);
      vma = vma_find(&current->mm->vmas, cr2);
    }
    vma_linux_put(keep_lvma);
  } else {
    struct vma *potential =
        vma_find_growdown(&current->mm->vmas, cr2, 1024ULL * 1024 * 1024);
    if (potential) {
      kprintf("%s", ("[VMM] Rejected stack growth: CR2="));
      kprintf("0x%016llX", (unsigned long long)(cr2));
      kprintf("%s", (" is too far below VMA "));
      kprintf("0x%016llX", (unsigned long long)(potential->start));
      kprintf("%s", ("\n"));
    }
  }
  return vma;
}

/* Get the frame for a page of a mapped file. PF_CONTINUE: *out holds it. */
int pf_file_page(const struct pf_area *area, struct pf_frame *out,
                        uint64_t cr2, uint64_t error_code,
                        struct registers *regs, bool user_mode,
                        bool write_fault, struct thread *current,
                        uint64_t target_cr3, vfs_node_t *node,
                        vfs_node_t *cache_node) {
  void *vma_linux = area->driver_vma;
  uint64_t vma_offset = area->offset;
  uint64_t vma_start = area->start;
  uint64_t vma_end = area->end;
  uint64_t vma_flags = area->flags;
  uint64_t vma_prot = area->prot;
  uint64_t vma_file_size = area->file_size;
  int vma_numa_policy = area->numa_policy;
  uint64_t vma_numa_nodemask = area->numa_nodemask;
  int vma_numa_preferred_node = area->numa_preferred_node;
  void *frame = NULL;
  bool cow_mapping = false;
  bool refault_mapping = false;
  uint64_t page_offset = (cr2 & ~0xFFFULL) - vma_start;
  uint64_t eff_file_size = (vma_file_size > 0 || (vma_flags & MAP_ELF_LOAD))
                               ? vma_file_size : (vma_end - vma_start);

  if (page_offset >= eff_file_size) {
    // 1. Pure BSS page (past eff_file_size) — share the global zero page on
    // read (CoW) instead of allocating a dedicated physical frame.
    if (!write_fault && (vma_flags & MAP_PRIVATE)) {
      uint64_t zp = pmm_get_zero_page_phys();
      if (zp) {
        uint64_t fault_page = cr2 & ~0xFFFULL;
        spinlock_acquire(&current->mm->lock);
        struct vma *w = vma_find(&current->mm->vmas, fault_page);
        if (w && (w->flags & MAP_PRIVATE) && w->file_node == node &&
            w->prot == vma_prot && w->flags == vma_flags) {
          uint64_t flags =
              (dp_build_flags(w->prot) & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;
          uint64_t win_end = fault_page + 16 * PAGE_SIZE;
          if (win_end < fault_page || win_end > w->end)
            win_end = w->end;
          vmm_lock_acquire_for((uint64_t *)target_cr3, fault_page);
          for (uint64_t va2 = fault_page; va2 < win_end; va2 += PAGE_SIZE) {
            uint64_t po = va2 - w->start;
            if (po >= eff_file_size &&
                !vmm_page_present_nolock((uint64_t *)target_cr3, va2)) {
              bool changed = false;
              vmm_map_page_locked((uint64_t *)target_cr3, va2, zp, flags,
                                  &changed);
            }
          }
          vmm_lock_release();
          spinlock_release(&current->mm->lock);
          vma_linux_put(vma_linux);
          return 0;
        }
        spinlock_release(&current->mm->lock);
        vma_linux_put(vma_linux);
        return 0;
      }
    }

    // Write fault: allocate a dedicated zero-filled page.
    frame = vmm_zero_pool_usable(vma_numa_policy) ? vmm_anon_zeroed_page()
                                                  : NULL;
    if (!frame) {
      frame = vmm_alloc_page_numa(vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
      if (!frame) {
        if (user_mode)
          return PF_WAIT_FOR_MEMORY;
        return PF_REJECT("PMM out of memory for a BSS page", page_offset,
                         eff_file_size);
      }
      page_zero(PHYS_TO_VIRT((uint64_t)frame));
    }
  } else if ((vma_flags & MAP_PRIVATE) && (vma_prot & PROT_WRITE)) {
    // 2. Private Writable file mapping (e.g. ELF .data / .got / partial BSS)
    //
    //    A read fault maps the shared page-cache frame read-only with the CoW
    //    bit set instead of copying it.  The frame is then shared by every
    //    process mapping the same library, and the existing write-fault CoW
    //    path copies it on the first actual write.  A write fault takes the
    //    private copy immediately so the page is not faulted twice.
    //
    //    The page must lie entirely inside the segment's file-backed range:
    //    on a partial last page the cache frame holds the bytes that follow
    //    the segment in the file, while the mapping must expose zeros there,
    //    so those keep the copy-now path.
    /* The page cache is keyed by u32 offsets: past 4 GiB the
     * truncated offset would alias a different file page. Reject
     * the fault instead of serving the wrong page. */
    if (vma_offset + page_offset > UINT32_MAX)
      return PF_REJECT("private file mapping: offset beyond page-cache range",
                       vma_offset + page_offset, page_offset);
    uint32_t file_offset = (uint32_t)(vma_offset + page_offset);
    vfs_page_t *cached = vfs_cache_lookup(cache_node, file_offset);
    int fill_err = 0;
    bool irq_state = pf_enable_irqs_for_wait();
    if (cached) {
      // Fast path: verify page is ready without redundant lookup cycle
      bool ready = (!__atomic_load_n(&cached->loading, __ATOMIC_ACQUIRE) &&
                    cached->uptodate && cached->frame_phys);
      if (__builtin_expect(!ready, 0)) {
        spinlock_acquire(&cache_node->pages_lock);
        ready = (!cached->loading && cached->uptodate && cached->frame_phys);
        spinlock_release(&cache_node->pages_lock);
      }

      if (!ready) {
        vfs_cache_put(cache_node, cached);
        cached = vfs_cache_get_or_create_err(cache_node, file_offset, &fill_err);
      }
    } else {
      /* On-demand readahead: prefetch 128 KB window ahead of cold write/read fault */
      vfs_cache_fault_readahead(cache_node, file_offset);
      uint64_t cold_n = __atomic_add_fetch(&current->mm->maj_flt, 1, __ATOMIC_RELAXED);
      cached = vfs_cache_get_or_create_err(cache_node, file_offset, &fill_err);
      vfs_exec_profile_note_cold(cache_node, file_offset, current->exe_path, cold_n);
    }
    for (int attempt = 0; !cached && user_mode && attempt < 2; attempt++) {
      vmm_fault_reclaim_on_failure();
      cached = vfs_cache_get_or_create_err(cache_node, file_offset, &fill_err);
    }
    pf_restore_irqs_after_wait(irq_state);

    if (!cached || !cached->frame_phys) {
      if (cached)
        vfs_cache_put(cache_node, cached);
      if (user_mode && fill_err == -12)
        return PF_WAIT_FOR_MEMORY;
      if (user_mode && fill_err == -11)
        return PF_RETRY_INSTRUCTION;
      kprintf("[VMM] File cache read failure for VMA [%016llx-%016llx] off=%u free=%llu pcp=%llu\n",
            (unsigned long long)vma_start, (unsigned long long)vma_end,
            file_offset,
            (unsigned long long)pmm_get_free_pages(),
            (unsigned long long)pmm_get_free_pages_including_pcp());
      return PF_REJECT("private file mapping: page cache could not supply the "
                       "page", file_offset, page_offset);
    }

    bool whole_page_in_file = (page_offset + PAGE_SIZE) <= eff_file_size;
    if (!write_fault && whole_page_in_file) {
      // Share the cached frame: read-only + CoW, no private frame, no memcpy.
      frame = (void *)cached->frame_phys;
      pmm_incref(frame);
      cow_mapping = true;
      refault_mapping = true;
    } else {
      // The page is about to be dirtied (or is the partial tail of the
      // segment): take the private copy now without redundant zeroing.
      frame = vmm_alloc_page_numa(vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
      if (!frame) {
        vfs_cache_put(cache_node, cached);
        if (user_mode)
          return PF_WAIT_FOR_MEMORY;
        return PF_REJECT("PMM out of memory for a private file page",
                         page_offset, eff_file_size);
      }
      void *priv_virt = PHYS_TO_VIRT((uint64_t)frame);
      uint32_t valid_bytes = 4096;
      if (page_offset + 4096 > eff_file_size)
        valid_bytes = (uint32_t)(eff_file_size - page_offset);

      if (valid_bytes == PAGE_SIZE) {
        page_copy(priv_virt, PHYS_TO_VIRT(cached->frame_phys));
      } else {
        memcpy(priv_virt, PHYS_TO_VIRT(cached->frame_phys), valid_bytes);
        memset((uint8_t *)priv_virt + valid_bytes, 0, PAGE_SIZE - valid_bytes);
      }
    }
    vfs_cache_put(cache_node, cached);

    // Map already-cached neighbours read-only + CoW so adjacent .data/.got
    // pages do not each take a separate fault (even on write faults).
    vmm_map_file_cluster((uint64_t *)target_cr3, cr2, node, current->mm,
                         vma_start, vma_end, vma_offset, true);
  } else {
    // 3. Shared or Read-Only file mapping (e.g. ELF .text / .rodata)
    //    Try a 2 MB huge page when a full 2 MB file-backed window fits.
    if (vma_wants_file_huge(vma_flags, vma_prot, write_fault)) {
#define FILE_HUGE_PAGE_SIZE (2ULL * 1024 * 1024)
      uint64_t hp_base = cr2 & ~(FILE_HUGE_PAGE_SIZE - 1ULL);
      uint64_t hp_page_off = hp_base - vma_start;
      uint64_t hp_file_off = vma_offset + hp_page_off;
      if (hp_base >= vma_start && hp_base + FILE_HUGE_PAGE_SIZE <= vma_end &&
          hp_page_off + FILE_HUGE_PAGE_SIZE <= eff_file_size &&
          hp_file_off <= UINT32_MAX - FILE_HUGE_PAGE_SIZE &&
          hp_file_off + FILE_HUGE_PAGE_SIZE <= node->length &&
          vmm_huge_slot_free((uint64_t *)target_cr3, hp_base)) {
        void *huge_phys = vmm_alloc_huge_page_numa(
            vma_numa_policy, vma_numa_nodemask, vma_numa_preferred_node, cr2);
        if (huge_phys) {
          uint8_t *dst = (uint8_t *)((uint64_t)huge_phys + pmm_get_hhdm_offset());
          bool hp_irq = pf_enable_irqs_for_wait();
          uint32_t got = vfs_read(node, (uint32_t)hp_file_off,
                                  (uint32_t)FILE_HUGE_PAGE_SIZE, dst);
          pf_restore_irqs_after_wait(hp_irq);
          if (got == FILE_HUGE_PAGE_SIZE) {
            spinlock_acquire(&current->mm->lock);
            struct vma *w = vma_find(&current->mm->vmas, cr2);
            uint64_t w_file_size =
                w ? ((w->file_size > 0 || (w->flags & MAP_ELF_LOAD))
                         ? w->file_size
                         : (w->end - w->start))
                  : 0;
            bool valid = w && w->file_node == node && !w->linux_vma &&
                         w->prot == vma_prot && w->flags == vma_flags &&
                         hp_base >= w->start &&
                         hp_base + FILE_HUGE_PAGE_SIZE <= w->end &&
                         (hp_base - w->start) + FILE_HUGE_PAGE_SIZE <= w_file_size &&
                         w->offset + (hp_base - w->start) == hp_file_off;
            bool installed = valid &&
                vmm_map_huge_page((uint64_t *)target_cr3, hp_base,
                                  (uint64_t)huge_phys,
                                  dp_build_flags(w->prot) & ~PAGE_FLAG_RW);
            spinlock_release(&current->mm->lock);
            if (installed)
              return 0;
            pmm_free_pages(huge_phys, 512);
            if (!valid)
              return 0;
          } else {
            pmm_free_pages(huge_phys, 512);
          }
        }
      }
#undef FILE_HUGE_PAGE_SIZE
    }
    //    Use shared VFS page-cache frame directly.
    if (vma_offset + page_offset > UINT32_MAX)
      return PF_REJECT("shared file mapping: offset beyond page-cache range",
                       vma_offset + page_offset, page_offset);
    uint32_t file_offset = (uint32_t)(vma_offset + page_offset);
    vfs_page_t *cached = vfs_cache_lookup(cache_node, file_offset);
    int fill_err = 0;
    bool irq_state = pf_enable_irqs_for_wait();
    if (cached) {
      // Fast path: verify page is ready without redundant lookup cycle
      bool ready = (!__atomic_load_n(&cached->loading, __ATOMIC_ACQUIRE) &&
                    cached->uptodate && cached->frame_phys);
      if (__builtin_expect(!ready, 0)) {
        spinlock_acquire(&cache_node->pages_lock);
        ready = (!cached->loading && cached->uptodate && cached->frame_phys);
        spinlock_release(&cache_node->pages_lock);
      }

      if (!ready) {
        vfs_cache_put(cache_node, cached);
        cached = vfs_cache_get_or_create_err(cache_node, file_offset, &fill_err);
      }
    } else {
      /* On-demand readahead: prefetch 128 KB window ahead of cold execution/read fault */
      vfs_cache_fault_readahead(cache_node, file_offset);
      uint64_t cold_n = __atomic_add_fetch(&current->mm->maj_flt, 1, __ATOMIC_RELAXED);
      cached = vfs_cache_get_or_create_err(cache_node, file_offset, &fill_err);
      vfs_exec_profile_note_cold(cache_node, file_offset, current->exe_path, cold_n);
    }
    for (int attempt = 0; !cached && user_mode && attempt < 2; attempt++) {
      vmm_fault_reclaim_on_failure();
      cached = vfs_cache_get_or_create_err(cache_node, file_offset, &fill_err);
    }
    pf_restore_irqs_after_wait(irq_state);

    if (cached && cached->frame_phys) {
      frame = (void *)cached->frame_phys;
      pmm_incref(frame);
      refault_mapping = (vma_flags & MAP_PRIVATE) &&
                        page_offset + PAGE_SIZE <= eff_file_size;
      vfs_cache_put(cache_node, cached);
    } else {
      if (cached)
        vfs_cache_put(cache_node, cached);
      if (user_mode && fill_err == -12)
        return PF_WAIT_FOR_MEMORY;
      if (user_mode && fill_err == -11)
        return PF_RETRY_INSTRUCTION;
      kprintf("[VMM] File cache read failure for ro VMA [%016llx-%016llx] off=%u page_off=%llu eff_size=%llu vma_off=%llu file='%s' comm='%s' tid=%u rip=%016llx free=%llu pcp=%llu\n",
            (unsigned long long)vma_start, (unsigned long long)vma_end, file_offset,
            (unsigned long long)page_offset, (unsigned long long)eff_file_size,
            (unsigned long long)vma_offset,
            (node && node->name[0]) ? node->name : "?",
            (current && current->comm[0]) ? current->comm : "?",
            current ? current->tid : 0,
            (unsigned long long)(regs ? regs->rip : 0),
            (unsigned long long)pmm_get_free_pages(),
            (unsigned long long)pmm_get_free_pages_including_pcp());
      return PF_REJECT("shared/read-only file mapping: page cache could not "
                       "supply the page", file_offset, page_offset);
    }

    // Map cached neighbours too, to avoid dozens of redundant faults during
    // library / binary startup.
    vmm_map_file_cluster((uint64_t *)target_cr3, cr2, node, current->mm,
                         vma_start, vma_end, vma_offset, false);
  }

  out->frame = frame;
  out->cow = cow_mapping;
  out->refault = refault_mapping;
  return PF_CONTINUE;
}
