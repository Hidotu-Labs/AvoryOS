#include "sys_mm_internal.h"
#define MAP_32BIT 0x40 /* x86-64: place non-fixed mappings below 2 GiB */
#define MAP_FIXED_NOREPLACE 0x100000 /* Linux: fail with EEXIST if range busy */
#define MAP_HUGETLB 0x40000         /* Linux user-space: request huge pages */

#define MAP_FAILED ((uint64_t)-1)
#define E_BADF ((uint64_t)-9)
#define E_EXIST ((uint64_t)-17)

/* Release the placeholder VMA sys_mmap installs when it has to reuse an
 * interior arena gap: the file-backed handler runs after mm->lock is
 * dropped, so the gap is published as a PROT_NONE VMA until the real one
 * replaces it.  Every failure path must give the range back, or a rejected
 * mmap would strand address space below the monotonic cursor. */
static void mmap_gap_release(struct mm_struct *mm, uint64_t start,
                             uint64_t length) {
  if (!mm || !length)
    return;
  spinlock_acquire(&mm->lock);
  vma_remove(&mm->vmas, start, start + length);
  spinlock_release(&mm->lock);
}

// sys_mmap
// Linux ABI: mmap(addr, length, prot, flags, fd, offset)
//   rdi=addr  rsi=length  rdx=prot  r10=flags  r8=fd  r9=offset
uint64_t sys_mmap(uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags,
                  uint64_t fd, uint64_t offset) {
  /* Linux's fd lookup consumes an unsigned int. Syscall registers can retain
   * unrelated high bits: Chromium's shared-memory mapper passes an FDPair in
   * a 64-bit register and forwards its low int to libc without clearing the
   * other descriptor in the upper half. Rejecting that raw value as >=
   * MAX_FDS turns valid shared-memory mappings into EBADF. */
  fd = (uint32_t)fd;

  /*
    kprintf("[MMAP] addr=%llu len=%llu prot=0x%llu flags=0x%llu\n",
            (unsigned long long)addr, (unsigned long long)length,
            (unsigned long long)prot, (unsigned long long)flags);
  */

  // Validate prot and flags
  if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC | PROT_NONE | 0x01000000 | 0x02000000)) != 0) {
    return E_INVAL;
  }

  uint32_t map_type = (uint32_t)(flags & 0x0F);
  if (map_type != MAP_SHARED && map_type != MAP_PRIVATE && map_type != 0x03 /* MAP_SHARED_VALIDATE */) {
    return E_INVAL;
  }

  /* Kernel-internal VMA bits are never accepted from user space. */
  flags &= ~MAP_PAGECACHE;

  if (length == 0) {
    return E_INVAL;
  }

  // Determine virtual address
  uint64_t aligned_len = PAGE_ALIGN_UP(length);
  if (aligned_len == 0 || aligned_len - 1 > USER_ADDR_MAX)
    return E_NOMEM;
  struct thread *current_thread = sched_get_current();

  if (mm_compat32() &&
      (addr >= ELF32_USER_LIMIT || aligned_len > ELF32_USER_LIMIT - addr))
    return E_NOMEM;

  /* Shared anonymous memory needs an owner that outlives any one address space:
   * pages first touched after fork() must still be common to every process that
   * inherited the mapping. Back it with an unlinked shmem file, as Linux does,
   * and map that. Created before MAP_FIXED tears anything down, so running out
   * of memory leaves the old mapping alone. tmpfs sizes are 32-bit; a larger
   * mapping keeps the plain anonymous VMA, which shares only pages that were
   * present at fork(). */
  vfs_node_t *shared_node __attribute__((cleanup(fd_node_put))) = NULL;
  if ((flags & MAP_ANONYMOUS) && (flags & MAP_SHARED) &&
      aligned_len < (UINT32_MAX & ~(uint64_t)(PAGE_SIZE - 1))) {
    shared_node = tmpfs_create_memfd("dev/zero (deleted)");
    if (!shared_node)
      return E_NOMEM;
    shared_node->length = (uint32_t)aligned_len;
    if (current_thread) {
      shared_node->uid = current_thread->fsuid;
      shared_node->gid = current_thread->fsgid;
    }
    flags = (flags & ~(uint64_t)(MAP_ANONYMOUS | MAP_PRIVATE | MAP_HUGETLB)) |
            MAP_SHARED;
    fd = (uint64_t)-1;
    offset = 0;
  }

  uint64_t *pml4 = vmm_get_active_pml4();
  uint64_t vaddr = 0;
  /* True while an interior arena gap is held by a placeholder VMA (see the
   * file-backed fallback below). */
  bool gap_reserved = false;

  bool fixed_noreplace = (flags & MAP_FIXED_NOREPLACE) != 0;
  bool fixed = (flags & MAP_FIXED) != 0;
  if (fixed && fixed_noreplace)
    return E_INVAL;

  bool compat32 = mm_compat32();
  bool low_mapping = !compat32 && (flags & MAP_32BIT) &&
                     !fixed && !fixed_noreplace;
  uint64_t allocation_limit = low_mapping ? 0x80000000ULL : MMAP_REGION_LIMIT;

  if (fixed || fixed_noreplace) {
    if (addr == 0 || (addr & (PAGE_SIZE - 1))) {
      return E_INVAL;
    }
    if (!is_user_pointer(addr) || aligned_len - 1 > USER_ADDR_MAX - addr) {
      return E_NOMEM;
    }
    vaddr = addr;

    if (current_thread && current_thread->mm) {
      spinlock_acquire(&current_thread->mm->lock);
      if (fixed_noreplace &&
          vma_find_overlap(&current_thread->mm->vmas, vaddr,
                           vaddr + aligned_len)) {
        spinlock_release(&current_thread->mm->lock);
        return E_EXIST;
      }
      /* Serialize the PTE teardown with demand faults and remove the old VMA
       * before dropping mm->lock.  TLB waits are deferred while this lock
       * masks interrupts, then drained below after faults can run again. */
      teardown_range(pml4, current_thread, vaddr, aligned_len, true,
                     "MAP_FIXED teardown");
      struct vma_drop_list drops = {0};
      bool more;
      do {
        vma_remove_collect(&current_thread->mm->vmas, vaddr,
                           vaddr + aligned_len, &drops);
        more = drops.more;
        if (more) {
          spinlock_release(&current_thread->mm->lock);
          vma_drop_list_release(&drops);
          spinlock_acquire(&current_thread->mm->lock);
        }
      } while (more);
      if (flags & MAP_ANONYMOUS) {
        /* Install fixed anonymous mappings atomically with the overlap check
         * and teardown.  The VMA itself reserves the range; moving the normal
         * mmap cursor here would discard every free gap below a high fixed
         * reservation (Wine reserves the top of user space this way). */
        uint64_t vma_flags = flags;
        if (flags & MAP_HUGETLB)
          vma_flags |= MAP_HUGEPAGE;
        int result = vma_add(&current_thread->mm->vmas, vaddr,
                             vaddr + aligned_len, prot, vma_flags,
                             -1, 0, NULL, 0);
        spinlock_release(&current_thread->mm->lock);
        vma_drop_list_release(&drops);
        vmm_drain_deferred_work();
        if (result < 0)
          return E_NOMEM;
        return vaddr;
      }
      /* Reserve the torn-down MAP_FIXED range with a PROT_NONE placeholder while
       * mm->lock is dropped for the file-backed mmap handler, matching the
       * non-fixed path so concurrent threads cannot claim the gap. */
      if (vma_add(&current_thread->mm->vmas, vaddr, vaddr + aligned_len,
                  PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, NULL, 0) == 0)
        gap_reserved = true;
      else {
        struct vma *pov = vma_find_overlap(&current_thread->mm->vmas, vaddr,
                                           vaddr + aligned_len);
        kprintf("[MMAP-DIAG] MAP_FIXED placeholder vma_add failed addr=0x%llx len=0x%llx drops=%u pov=[0x%llx,0x%llx)\n",
              (unsigned long long)vaddr, (unsigned long long)aligned_len,
              drops.count, (unsigned long long)(pov ? pov->start : 0),
              (unsigned long long)(pov ? pov->end : 0));
      }

      /* Keep non-fixed mmap reservations above this range while a
       * file-backed MAP_FIXED operation finishes outside mm->lock. */
      if (vaddr < MMAP_REGION_LIMIT &&
          vaddr + aligned_len > MMAP_REGION_BASE) {
        uint64_t reservation_end = vaddr + aligned_len;
        if (reservation_end > MMAP_REGION_LIMIT)
          reservation_end = MMAP_REGION_LIMIT;
        current_thread->mm->mmap_next_addr =
            MAX(current_thread->mm->mmap_next_addr,
                reservation_end);
      }
      spinlock_release(&current_thread->mm->lock);
      vma_drop_list_release(&drops);
      vmm_drain_deferred_work();
    } else {
      teardown_range(pml4, current_thread, vaddr, aligned_len, false,
                     "MAP_FIXED teardown");
    }
  } else {
    // Non-fixed: allocate dynamically utilizing AVL Interval Gap Finding
    if (current_thread && current_thread->mm) {
      spinlock_acquire(&current_thread->mm->lock);

      /* Non-fixed mappings are reserved by advancing mmap_next_addr while
       * holding mm->lock.  File-backed mmap handlers run after that lock is
       * dropped, before their VMA is installed; searching below the high-water
       * mark could hand the same gap to another thread during that window. */
      uint64_t search_base = low_mapping ? 0x40000000ULL :
          MAX(MMAP_REGION_BASE, current_thread->mm->mmap_next_addr);

      /* Anonymous hints can name any free user range. V8's aligned cages
       * deliberately use addresses below the usual high mmap arena; rejecting
       * those hints forces needless over-allocation and trimming. Only the
       * file-backed path needs the high-water constraint while its handler
       * runs outside mm->lock. */
      bool anonymous = (flags & MAP_ANONYMOUS) != 0;
      uint64_t hint_floor = (anonymous || low_mapping || compat32)
                                ? 0x10000ULL : search_base;
      uint64_t hint_limit = low_mapping || (compat32 && !anonymous)
                                ? allocation_limit
                            : compat32  ? ELF32_USER_LIMIT
                            : anonymous ? USER_ADDR_MAX + 1ULL
                                        : MMAP_REGION_LIMIT;
      if (addr != 0 && (addr & (PAGE_SIZE - 1)) == 0 &&
          addr >= hint_floor && addr < hint_limit &&
          aligned_len <= hint_limit - addr) {
        if (!vma_find_overlap(&current_thread->mm->vmas, addr, addr + aligned_len)) {
          vaddr = addr;
        }
      }

      /* The i386 area is small enough to fill up, so always take its lowest
       * gap. That needs no cursor: every range is held by a VMA from here on,
       * for files by the placeholder below. */
      if (vaddr == 0) {
        vaddr = compat32 ? mmap_find_gap(current_thread->mm, aligned_len)
                         : vma_find_gap(&current_thread->mm->vmas, aligned_len,
                                        search_base, allocation_limit);
      }

      /* The usual high arena is less than 1 TiB wide. V8 reserves a sandbox
       * plus guard regions larger than that with PROT_NONE; reserve a free
       * lower canonical gap instead. Anonymous VMAs are installed under this
       * lock, so another mapper cannot take the fallback range in between. */
      if (!vaddr && !low_mapping && !compat32 && (flags & MAP_ANONYMOUS)) {
        uint64_t low_base = MAX(0x100000000ULL,
                                PAGE_ALIGN_UP(current_thread->mm->brk_current));
        vaddr = vma_find_gap(&current_thread->mm->vmas, aligned_len,
                             low_base, MMAP_REGION_BASE);
        if (vaddr && (vaddr >= MMAP_REGION_BASE ||
                      aligned_len > MMAP_REGION_BASE - vaddr))
          vaddr = 0;
      }

      /* Anonymous VMAs are installed under mm->lock, so no file handler can
       * be racing for interior gaps: reuse space munmap released below the
       * bump cursor before declaring the arena full. */
      if (!vaddr && anonymous && !low_mapping && !compat32) {
        vaddr = vma_find_gap(&current_thread->mm->vmas, aligned_len,
                             MMAP_REGION_BASE, MMAP_REGION_LIMIT);
      }

      /* The bump cursor only moves forward, so a region munmap released --
       * or any failed file-backed mmap that reserved space it never
       * installed -- is otherwise lost forever.  Once the arena above the
       * cursor cannot fit the request, reuse an interior gap: publish a
       * placeholder VMA so the range stays reserved while the file-backed
       * handler runs outside mm->lock.  The real VMA replaces the
       * placeholder below; failure paths call mmap_gap_release(). */
      if (!vaddr && !anonymous && !low_mapping && !compat32) {
        vaddr = vma_find_gap(&current_thread->mm->vmas, aligned_len,
                             MMAP_REGION_BASE, MMAP_REGION_LIMIT);
        if (vaddr &&
            vma_add(&current_thread->mm->vmas, vaddr, vaddr + aligned_len,
                    PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, NULL, 0) == 0)
          gap_reserved = true;
        else
          vaddr = 0;
      }

      if (vaddr && vaddr <= USER_ADDR_MAX &&
          aligned_len - 1 <= USER_ADDR_MAX - vaddr && anonymous) {
        uint64_t vma_flags = flags;
        if (flags & MAP_HUGETLB)
          vma_flags |= MAP_HUGEPAGE;
        int vma_idx = vma_add(&current_thread->mm->vmas, vaddr, vaddr + aligned_len,
                              prot, vma_flags, -1, 0, NULL, 0);
        if (vma_idx < 0) {
          spinlock_release(&current_thread->mm->lock);
          return E_NOMEM;
        }
        /* Low hints and reservations above the default arena must not push
         * its ordinary allocation cursor out of bounds. */
        if (!compat32 && vaddr >= MMAP_REGION_BASE &&
            vaddr + aligned_len <= MMAP_REGION_LIMIT)
          current_thread->mm->mmap_next_addr =
              MAX(current_thread->mm->mmap_next_addr, vaddr + aligned_len);
        spinlock_release(&current_thread->mm->lock);
        return vaddr;
      }

      /* Low and i386 file mappings do not use the high arena's bump cursor.
       * Hold their gap while the filesystem handler runs without mm->lock. */
      if ((low_mapping || compat32) && vaddr && !anonymous) {
        if (vma_add(&current_thread->mm->vmas, vaddr, vaddr + aligned_len,
                    PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, NULL, 0) == 0)
          gap_reserved = true;
        else
          vaddr = 0;
      }

      if (vaddr && vaddr + aligned_len <= allocation_limit) {
        /* A reserved interior gap already fits and must not move the cursor
         * past itself, or the fallback's whole point is lost. */
        if (!gap_reserved)
          /* Reserve file-backed ranges before releasing mm->lock.  A failed
           * mmap may leave a harmless hole in this monotonic allocation
           * cursor. */
          current_thread->mm->mmap_next_addr =
              MAX(current_thread->mm->mmap_next_addr, vaddr + aligned_len);
      } else {
        /* Defensive: a reserved gap cannot fail this bound. */
        if (gap_reserved) {
          vma_remove(&current_thread->mm->vmas, vaddr, vaddr + aligned_len);
          gap_reserved = false;
        }
        vaddr = 0;
      }
      spinlock_release(&current_thread->mm->lock);
    }

    if (vaddr == 0 && !low_mapping && !compat32) {
      // Fallback to legacy allocator if AVL gap finding fails or thread context missing
      vaddr = mm_alloc_mmap_region(aligned_len);
    }

    if (vaddr == 0 || vaddr + aligned_len > allocation_limit) {
      return E_NOMEM;
    }
  }

  // File-backed mapping
  if (!(flags & MAP_ANONYMOUS) && (shared_node || (int64_t)fd != -1)) {
    uint32_t file_flags = 0;
    vfs_node_t *node __attribute__((cleanup(fd_node_put))) = NULL;
    if (shared_node) {
      vfs_node_ref(shared_node);
      node = shared_node;
      file_flags = O_RDWR;
    } else {
      node = fd_node_get_with_flags(current_thread, fd, &file_flags);
    }
    if (!node) {
      if (gap_reserved)
        mmap_gap_release(current_thread->mm, vaddr, aligned_len);
      return E_BADF;
    }

    uint64_t permissions = 0;
    bool wide = vfs_backing_node(node)->io64 != NULL;
    if ((flags & MAP_SHARED) && (vfs_mount_readonly(node) ||
        (wide && (file_flags & O_ACCMODE) != O_RDWR)))
      permissions |= MAP_DENY_SHARED_WRITE;
    if (vfs_mount_flags(node) & 8) permissions |= MAP_DENY_EXEC;
    if (((prot & PROT_WRITE) && (permissions & MAP_DENY_SHARED_WRITE)) ||
        ((prot & PROT_EXEC) && (permissions & MAP_DENY_EXEC))) {
      if (gap_reserved) mmap_gap_release(current_thread->mm, vaddr, aligned_len);
      return (uint64_t)-13;
    }
    if (node->mmap &&
        !(node->mmap_shared_only && ((flags & 0x3) == MAP_PRIVATE))) {
      /* Drivers receive the same page-rounded interval as the native VMA.
       * TTM inserts whole pages and rejects a final page beyond vm_end;
       * passing the byte length here makes small GPU uploads refault forever.
       * MAP_FIXED ensures the handler respects our selected address. */
      uint64_t result =
          node->mmap(node, vaddr, aligned_len, prot, flags | MAP_FIXED, offset);
      if (result >= (uint64_t)-4095) {
        /* A failed Linux f_op->mmap must not leave a pending bridge wrapper. */
        extern void *linuxkpi_vma_take_pending(void) __attribute__((weak));
        extern void linuxkpi_vma_unref(void *) __attribute__((weak));
        if (linuxkpi_vma_take_pending && linuxkpi_vma_unref) {
          void *stale = linuxkpi_vma_take_pending();
          if (stale)
            linuxkpi_vma_unref(stale);
        }
        if (gap_reserved)
          mmap_gap_release(current_thread->mm, vaddr, aligned_len);
        if (fixed && (result == MAP_FAILED || result == E_NOMEM))
          kprintf("[MMAP-DIAG] node->mmap failed name='%s' ret=0x%llx addr=0x%llx len=0x%llx off=0x%llx\n",
                node->name, (unsigned long long)result,
                (unsigned long long)vaddr, (unsigned long long)aligned_len,
                (unsigned long long)offset);
        return result == MAP_FAILED ? E_NOMEM : result;
      }

      if (current_thread && current_thread->mm) {
        spinlock_acquire(&current_thread->mm->lock);
        if (gap_reserved)
          vma_remove(&current_thread->mm->vmas, vaddr, vaddr + aligned_len);
        int vma_idx =
            vma_add(&current_thread->mm->vmas, result, result + aligned_len, prot,
                    flags | permissions, (int)fd, offset, node, 0);
        struct vma *ov = vma_idx < 0 ? vma_find_overlap(&current_thread->mm->vmas,
                                                        result, result + aligned_len) : NULL;
        uint64_t ov_s = ov ? ov->start : 0, ov_e = ov ? ov->end : 0;
        uint64_t ov_p = ov ? ov->prot : 0, ov_f = ov ? ov->flags : 0;
        int ov_fd = ov ? ov->fd : -1;
        spinlock_release(&current_thread->mm->lock);
        if (vma_idx < 0) {
          if (fixed)
            kprintf("[MMAP-DIAG] vma_add failed (node->mmap) name='%s' addr=0x%llx len=0x%llx gap=%d ov=[0x%llx,0x%llx) prot=0x%llx flags=0x%llx fd=%d\n",
                  node->name, (unsigned long long)result,
                  (unsigned long long)aligned_len, gap_reserved ? 1 : 0,
                  (unsigned long long)ov_s, (unsigned long long)ov_e,
                  (unsigned long long)ov_p, (unsigned long long)ov_f, ov_fd);
          extern void *linuxkpi_vma_take_pending(void) __attribute__((weak));
          extern void linuxkpi_vma_unref(void *) __attribute__((weak));
          if (linuxkpi_vma_take_pending && linuxkpi_vma_unref) {
            void *stale = linuxkpi_vma_take_pending();
            if (stale)
              linuxkpi_vma_unref(stale);
          }
          return E_NOMEM;
        }

        /* If this was a Linux f_op->mmap() (imported driver), bind the
         * Linux-facing vm_area_struct to the native VMA so vm_ops->close()
         * runs when the last reference goes away.  vma_attach_linux() takes
         * its own reference; the bridge's pending creator reference is
         * released here so a full munmap drops the last one and closes the
         * wrapper exactly once. */
        extern void *linuxkpi_vma_take_pending(void) __attribute__((weak));
        extern void linuxkpi_vma_unref(void *) __attribute__((weak));
        if (linuxkpi_vma_take_pending) {
          void *lvma = linuxkpi_vma_take_pending();
          if (lvma) {
            spinlock_acquire(&current_thread->mm->lock);
            vma_attach_linux(&current_thread->mm->vmas, result, lvma);
            spinlock_release(&current_thread->mm->lock);
            if (linuxkpi_vma_unref)
              linuxkpi_vma_unref(lvma);
          }
        }
      }

      return result;
    }

    /* Regular file without a driver mmap handler: demand-page it through the
     * VMA page-cache path.  The fault handler already serves these (shared and
     * private, read-only and writable), so this is what makes file mmap work
     * for SQLite WAL, QFile::map, and friends. */
    if ((node->flags & FS_TYPE_MASK) != FS_FILE) {
      if (gap_reserved)
        mmap_gap_release(current_thread->mm, vaddr, aligned_len);
      return E_INVAL;
    }
    if (offset & (PAGE_SIZE - 1)) {
      if (gap_reserved)
        mmap_gap_release(current_thread->mm, vaddr, aligned_len);
      return E_INVAL;
    }
    /* Native file mappings are backed by a 32-bit page cache. */
    if (wide &&
        (offset > UINT32_MAX || aligned_len > UINT32_MAX - offset)) {
      if (gap_reserved)
        mmap_gap_release(current_thread->mm, vaddr, aligned_len);
      return (uint64_t)-75; /* EOVERFLOW */
    }
    if (!current_thread->mm)
      return E_NOMEM;

    spinlock_acquire(&current_thread->mm->lock);
    if (gap_reserved)
      vma_remove(&current_thread->mm->vmas, vaddr, vaddr + aligned_len);
    int vma_idx = vma_add(&current_thread->mm->vmas, vaddr,
                          vaddr + aligned_len, prot,
                          flags | MAP_PAGECACHE | permissions, (int)fd, offset, node, 0);
    struct vma *ov = vma_idx < 0 ? vma_find_overlap(&current_thread->mm->vmas,
                                                    vaddr, vaddr + aligned_len) : NULL;
    uint64_t ov_s = ov ? ov->start : 0, ov_e = ov ? ov->end : 0;
    spinlock_release(&current_thread->mm->lock);
    if (vma_idx < 0) {
      if (fixed)
        kprintf("[MMAP-DIAG] vma_add failed (pagecache) name='%s' addr=0x%llx len=0x%llx ov=[0x%llx,0x%llx)\n",
              node->name, (unsigned long long)vaddr,
              (unsigned long long)aligned_len,
              (unsigned long long)ov_s, (unsigned long long)ov_e);
      return E_NOMEM;
    }
    return vaddr;
  }

  // Reject non-anonymous mappings with no fd
  if (!(flags & MAP_ANONYMOUS)) {
    if (gap_reserved)
      mmap_gap_release(current_thread->mm, vaddr, aligned_len);
    return E_BADF;
  }

  // Anonymous mapping (Fixed path or legacy fallback)
  if (current_thread && current_thread->mm) {
    spinlock_acquire(&current_thread->mm->lock);
    uint64_t vma_flags = flags;
    if (flags & MAP_HUGETLB)
      vma_flags |= MAP_HUGEPAGE;
    int vma_idx = vma_add(&current_thread->mm->vmas, vaddr, vaddr + aligned_len,
                          prot, vma_flags, -1, 0, NULL, 0);
    if (vma_idx < 0) {
      spinlock_release(&current_thread->mm->lock);
      return E_NOMEM;
    }

    current_thread->mm->mmap_next_addr =
        MAX(current_thread->mm->mmap_next_addr, vaddr + aligned_len);
    spinlock_release(&current_thread->mm->lock);
  }

  return vaddr;
}
