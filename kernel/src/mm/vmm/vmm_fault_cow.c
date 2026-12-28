#include "vmm_fault_internal.h"

/* A frame that replaces another one in an address space with several threads
 * is first mapped read-only. Until every CPU has dropped the old translation,
 * nobody may write to the new frame: a CPU that still reads the old one would
 * miss the write, even after it saw a later one elsewhere. Write faults on
 * the page wait for its counter, which is raised under mm->lock. */
#define COW_SLOTS 256

/* CoW breaks replace the physical frame backing `virt` and then return to
 * userspace (and drop the old frame's refcount). Because #PF runs with IF=0,
 * calling tlb_shootdown_page() directly would defer the remote IPI in
 * do_shootdown(), letting sibling CPUs read stale old/zero-page data after
 * the faulting thread writes the new frame and releases a user lock. Open
 * IRQs via pf_enable_irqs_for_wait() (outside mm->lock and vmm_lock) so the
 * shootdown completes synchronously before returning or freeing old_phys. */
static void pf_tlb_shootdown_page_sync(uint64_t virt) {
  bool irq_state = pf_enable_irqs_for_wait();
  tlb_shootdown_page(virt);
  pf_restore_irqs_after_wait(irq_state);
}
static uint32_t cow_page_flushes[COW_SLOTS];

static uint32_t *cow_slot(const struct mm_struct *mm, uint64_t virt, bool huge) {
  uint64_t key = huge ? (virt >> 21) * 2 + 1 : (virt >> 12) * 2;
  key = (key ^ ((uintptr_t)mm >> 6)) * 0x9E3779B97F4A7C15ULL;
  return &cow_page_flushes[key >> 56];
}

/* Point @entry at a new frame. @value has neither RW nor COW. With several
 * threads the frame stays read-only while another CPU can hold the old
 * translation; the counter that was raised for it is returned then. Otherwise
 * it is writable, and *@flushed says that no shootdown is needed any more.
 * Caller holds mm->lock and the page-table lock. */
static uint32_t *cow_install(struct mm_struct *mm, uint64_t *entry,
                             uint64_t value, uint64_t virt, bool huge,
                             bool *flushed) {
  *flushed = false;
  if (__atomic_load_n(&mm->ref_count, __ATOMIC_ACQUIRE) > 1) {
    __atomic_store_n(entry, value | PAGE_FLAG_COW, __ATOMIC_RELEASE);
    if (!tlb_flush_page_if_local(virt)) {
      uint32_t *busy = cow_slot(mm, virt, huge);
      __atomic_add_fetch(busy, 1, __ATOMIC_ACQ_REL);
      __atomic_add_fetch(&mm->cow_pages, 1, __ATOMIC_ACQ_REL);
      return busy;
    }
    *flushed = true;
  }
  __atomic_store_n(entry, value | PAGE_FLAG_RW, __ATOMIC_RELEASE);
  return NULL;
}

static void cow_page_done(struct mm_struct *mm, uint32_t *busy) {
  __atomic_sub_fetch(&mm->cow_pages, 1, __ATOMIC_RELEASE);
  __atomic_sub_fetch(busy, 1, __ATOMIC_RELEASE);
}

/* The shootdown for a 4 KB page left read-only by cow_install() is done: allow
 * writes. Everything that changes user page tables holds the page-table lock,
 * so mm->lock, which all threads share, is not needed. False when the page was
 * changed, shared, pinned or frozen meanwhile: the fault must then start
 * again. */
static bool cow_finish(const struct mm_struct *mm, uint64_t cr3, uint64_t virt,
                       uint64_t value) {
  bool done = false;
  vmm_lock_acquire_for((uint64_t *)cr3, virt);
  uint64_t *pte = vmm_get_pte_ptr((uint64_t *)cr3, virt);
  if (pte && !__atomic_load_n(&mm->cow_flushes, __ATOMIC_ACQUIRE) &&
      !((*pte ^ (value | PAGE_FLAG_COW)) &
               ~(uint64_t)(PAGE_FLAG_A | PAGE_FLAG_D)) &&
      pmm_get_ref((void *)(value & PAGE_MASK)) == 1) {
    *pte = (*pte & ~PAGE_FLAG_COW) | PAGE_FLAG_RW;
    done = true;
  }
  vmm_lock_release();
  return done;
}

static bool cow_must_wait(const struct mm_struct *mm, uint64_t virt) {
  return __atomic_load_n(&mm->cow_flushes, __ATOMIC_ACQUIRE) ||
         (__atomic_load_n(&mm->cow_pages, __ATOMIC_ACQUIRE) &&
          (__atomic_load_n(cow_slot(mm, virt, false), __ATOMIC_ACQUIRE) ||
           __atomic_load_n(cow_slot(mm, virt, true), __ATOMIC_ACQUIRE)));
}

void vmm_fault_reclaim_on_failure(void) {
  bool irq_state = pf_enable_irqs_for_wait();
  if (hal_irq_enabled()) {
    if (heap_oom_reclaim)
      heap_oom_reclaim();
    if (linuxkpi_shrink_reclaim)
      linuxkpi_shrink_reclaim(0, 512);
    mm_file_cache_reclaim(2048);
    vmm_drain_deferred_work();
    pmm_pcp_drain_all();
  }
  pf_restore_irqs_after_wait(irq_state);
}

void vmm_wait_for_memory(void) {
  if (pmm_get_free_pages() >= vmm_oom_reserve_pages())
    return;
  vmm_fault_oom(sched_get_current());
}

#define FILE_CLUSTER_PAGES 32u     /* 128 KB aligned window */
#define FILE_CLUSTER_BATCH 64u     /* mapped per lock hold */
#define FILE_CLUSTER_SEQ_MAX 256u  /* 1 MB, reached by faults in order */

struct file_cluster {
  uint64_t first_key;
  void *slots[FILE_CLUSTER_BATCH]; /* cached page, then its frame */
};

static bool file_cluster_collect(uint64_t key, void *value, void *opaque) {
  struct file_cluster *fc = opaque;
  __builtin_prefetch(value);
  fc->slots[key - fc->first_key] = value;
  return true;
}

/* Map the cached pages of [lo, hi), at most FILE_CLUSTER_BATCH of them. The
 * cache tree is walked once, the VMA is looked up once and the page table is
 * resolved once for the whole batch. Returns false when nothing was cached or
 * the mapping changed, so the caller can stop. */
static bool vmm_map_file_batch(uint64_t *pml4, uint64_t cr2, uint64_t lo,
                               uint64_t hi, vfs_node_t *node,
                               struct mm_struct *mm, uint64_t vma_start,
                               uint64_t vma_offset, bool private_only) {
  uint64_t fault_page = cr2 & ~0xFFFULL;
  /* Page-cache offsets are u32: past 4 GiB they alias unrelated pages. */
  uint64_t file_lo = vma_offset + (lo - vma_start);
  if (file_lo + (hi - lo) - 1 > UINT32_MAX)
    return false;

  uint32_t count = (uint32_t)((hi - lo) / PAGE_SIZE);
  struct file_cluster fc = {.first_key = file_lo >> 12};
  void **frames = fc.slots;
  bool any = false;

  vfs_node_t *cache_node = vfs_backing_node(node);
  spinlock_acquire(&cache_node->pages_lock);
  vfs_pc_tree_for_each_range(&cache_node->pages, fc.first_key,
                             fc.first_key + count - 1, file_cluster_collect,
                             &fc);
  for (uint32_t i = 0; i < count; i++) {
    vfs_page_t *p = fc.slots[i];
    frames[i] = NULL;
    if (!p || lo + (uint64_t)i * PAGE_SIZE == fault_page ||
        !vfs_cache_page_valid(p) || p->loading || !p->uptodate ||
        !p->frame_phys || vfs_page_is_evicted(p))
      continue;
    frames[i] = (void *)p->frame_phys;
    pmm_incref(frames[i]);
    any = true;
  }
  spinlock_release(&cache_node->pages_lock);
  if (!any)
    return false;

  bool same = false;
  /* Hold mm->lock while installing: mm->lock -> vmm_lock is the established
   * order, and it keeps a concurrent munmap/mprotect from leaving a phantom
   * mapping behind. The window is clipped to the VMA found under the same
   * hold, so a split, merge or remap cannot alias a frame that belongs
   * elsewhere. */
  spinlock_acquire(&mm->lock);
  struct vma *nv = vma_find(&mm->vmas, cr2);
  if (nv && (void *)nv->file_node == (void *)node && (nv->prot & PROT_READ) &&
      (!private_only || (nv->flags & MAP_PRIVATE)) &&
      nv->offset + (fault_page - nv->start) ==
          vma_offset + (fault_page - vma_start)) {
    same = true;
    uint64_t file_size = (nv->file_size > 0 || (nv->flags & MAP_ELF_LOAD))
                             ? nv->file_size
                             : (nv->end - nv->start);
    /* Only pages wholly inside the file: a partial tail needs its zeros. */
    uint64_t end = nv->start + (file_size & ~(PAGE_SIZE - 1ULL));
    if (end > nv->end || end < nv->start)
      end = nv->end;
    uint32_t first = nv->start > lo ? (uint32_t)((nv->start - lo) / PAGE_SIZE) : 0;
    uint32_t last = end <= lo ? 0 : end >= hi ? count
                                              : (uint32_t)((end - lo) / PAGE_SIZE);
    if (first < last) {
      uint64_t flags = dp_build_flags(nv->prot) | page_flag_pkey(nv->pkey);
      if (nv->flags & MAP_PRIVATE)
        flags = (flags & ~PAGE_FLAG_RW) | PAGE_FLAG_COW | PAGE_FLAG_REFAULT;
      vmm_lock_acquire_for(pml4, 0);
      /* Clears every frame it installs; the mapping then owns the reference. */
      vmm_map_fresh_pages_locked(pml4, lo + (uint64_t)first * PAGE_SIZE,
                                 frames + first, last - first, flags);
      vmm_lock_release();
    }
  }
  spinlock_release(&mm->lock);

  for (uint32_t i = 0; i < count; i++)
    if (frames[i])
      pmm_decref(frames[i]);
  return same;
}

/* Map already-cached neighbours of a faulting file page, so adjacent pages do
 * not each take a fault. The window doubles while faults arrive in order.
 * Private mappings get read-only + CoW entries. private_only skips the mapping
 * if it is no longer MAP_PRIVATE. The faulting page itself is left to the
 * caller, which already holds its frame. */
void vmm_map_file_cluster(uint64_t *pml4, uint64_t cr2,
                                 vfs_node_t *node, struct mm_struct *mm,
                                 uint64_t vma_start, uint64_t vma_end,
                                 uint64_t vma_offset, bool private_only) {
  if (!pml4 || !node || !mm)
    return;

  struct thread *current = sched_get_current();
  uint64_t lo = cr2 & ~((uint64_t)FILE_CLUSTER_PAGES * PAGE_SIZE - 1);
  uint32_t pages = FILE_CLUSTER_PAGES;
  if (current->file_fault_next == (cr2 & ~0xFFFULL)) {
    pages = current->file_fault_pages * 2;
    if (pages < FILE_CLUSTER_PAGES)
      pages = FILE_CLUSTER_PAGES;
    if (pages > FILE_CLUSTER_SEQ_MAX)
      pages = FILE_CLUSTER_SEQ_MAX;
  }
  uint64_t hi = lo + (uint64_t)pages * PAGE_SIZE;
  if (lo < vma_start)
    lo = vma_start;
  if (hi > vma_end)
    hi = vma_end;
  if (lo >= hi)
    return;

  while (lo < hi) {
    uint64_t next = lo + (uint64_t)FILE_CLUSTER_BATCH * PAGE_SIZE;
    if (next > hi)
      next = hi;
    bool mapped = vmm_map_file_batch(pml4, cr2, lo, next, node, mm, vma_start,
                                     vma_offset, private_only);
    lo = next;
    if (!mapped)
      break;
  }
  /* Expect the next fault where this window ended. */
  current->file_fault_next = lo;
  current->file_fault_pages = pages;
}

/* Map already-cached neighbours of a freshly faulted tmpfs/shmem page in one
 * pass, mirroring the proactive clustering of regular file mappings.
 * Each frame gets its own reference; pages whose VMA changed or are unmapped
 * are dropped safely. */
void vmm_map_tmpfs_cluster(uint64_t *pml4, uint64_t cr2,
                                  vfs_node_t *node, struct mm_struct *mm,
                                  uint64_t vma_start, uint64_t vma_end,
                                  uint64_t vma_offset, uint64_t vma_file_size,
                                  uint64_t vma_flags, uint64_t vma_prot,
                                  void *vma_linux) {
  vfs_node_t *backing = vfs_backing_node(node);
  if (!pml4 || !mm || !backing || !backing->device)
    return;

  tmpfs_file_t *file = (tmpfs_file_t *)backing->device;
  uint64_t fault_vpage = cr2 & ~0xFFFULL;
  uint64_t cluster_vstart = cr2 & ~0x1FFFFULL; // 128 KB (32 pages) window

  struct {
    uint64_t vpage;
    uint64_t phys;
  } batch[32];
  uint32_t batch_count = 0;

  spinlock_acquire(&file->lock);
  uint64_t backing_size = backing->length;
  uint64_t span = vma_end - vma_start;
  uint64_t eff_file_size =
      (vma_file_size > 0 || (vma_flags & MAP_ELF_LOAD))
          ? vma_file_size : (backing_size < span ? backing_size : span);
  for (int ci = 0; ci < 32; ci++) {
    uint64_t vpage = cluster_vstart + (uint64_t)ci * PAGE_SIZE;
    if (vpage == fault_vpage || vpage < vma_start || vpage >= vma_end)
      continue;
    uint64_t page_off = vpage - vma_start;
    // BSS / partial tail check: never map file storage into BSS or partial tail
    if (((vma_flags & MAP_ELF_LOAD) || ((vma_flags & 3) == MAP_PRIVATE)) &&
        page_off + PAGE_SIZE > eff_file_size)
      continue;

    uint64_t file_off = vma_offset + page_off;
    if (file_off >= backing_size)
      continue;

    uint32_t index = (uint32_t)(file_off >> 12);
    tmpfs_page_t *p = (tmpfs_page_t *)rave_lookup(&file->pages, index);
    if (p && p->phys && pmm_is_managed(p->phys)) {
      batch[batch_count].vpage = vpage;
      batch[batch_count].phys = p->phys;
      pmm_incref((void *)p->phys);
      batch_count++;
    }
  }
  spinlock_release(&file->lock);

  if (batch_count == 0)
    return;

  spinlock_acquire(&mm->lock);
  vmm_lock_acquire_for(pml4, cluster_vstart);
  for (uint32_t i = 0; i < batch_count; i++) {
    struct vma *nv = vma_find(&mm->vmas, batch[i].vpage);
    uint64_t orig_off = vma_offset + (batch[i].vpage - vma_start);
    uint64_t cur_off =
        nv && batch[i].vpage >= nv->start
            ? nv->offset + (batch[i].vpage - nv->start)
            : UINT64_MAX;
    uint64_t nv_span = nv ? nv->end - nv->start : 0;
    backing_size = backing->length;
    uint64_t nv_eff_file_size =
        nv ? ((nv->file_size > 0 || (nv->flags & MAP_ELF_LOAD))
                  ? nv->file_size
                  : (backing_size < nv_span ? backing_size : nv_span))
           : 0;
    bool ok = nv && nv->prot == vma_prot && nv->flags == vma_flags &&
              nv->file_node == node && cur_off == orig_off &&
              nv->linux_vma == vma_linux &&
              (!(((nv->flags & MAP_ELF_LOAD) || ((nv->flags & 3) == MAP_PRIVATE)) &&
                 (batch[i].vpage - nv->start) + PAGE_SIZE > nv_eff_file_size)) &&
              tmpfs_page_is_current(node, cur_off, batch[i].phys);
    if (!ok) {
      pmm_decref((void *)batch[i].phys);
      continue;
    }

    uint64_t flags = dp_build_flags(nv->prot);
    if ((nv->flags & 3) == MAP_PRIVATE)
      flags = (flags & ~PAGE_FLAG_RW) | PAGE_FLAG_COW;

    bool changed = false;
    if (vmm_page_present_nolock(pml4, batch[i].vpage) ||
        !vmm_map_page_locked(pml4, batch[i].vpage, batch[i].phys, flags,
                             &changed))
      pmm_decref((void *)batch[i].phys);
  }
  vmm_lock_release();
  spinlock_release(&mm->lock);
}
static int thp_mode = THP_MODE_MADVISE;

int vmm_thp_mode(void) { return __atomic_load_n(&thp_mode, __ATOMIC_RELAXED); }

void vmm_set_thp_mode(int mode) {
  if (mode >= THP_MODE_MADVISE && mode <= THP_MODE_NEVER)
    __atomic_store_n(&thp_mode, mode, __ATOMIC_RELAXED);
}

bool vmm_thp_memory_plentiful(void) {
  return pmm_get_free_pages() > pmm_get_usable_memory() / PAGE_SIZE / 16;
}

/* A write to a present page: break copy-on-write, or drop a stale TLB entry.
 * PF_CONTINUE means it was neither. */
int pf_write_to_present(uint64_t cr2, uint64_t error_code,
                               struct registers *regs, bool user_mode,
                               struct thread *current, uint64_t target_cr3) {
  uint64_t *pml4 = (uint64_t *)PHYS_TO_VIRT(target_cr3);
  uint64_t virt = cr2 & PAGE_MASK;
  bool reclaimed = false;

  /* Lock order in this kernel is mm->lock -> vmm_lock.  sys_mmap(),
   * sys_mprotect(), sys_madvise() and the teardown paths all hold mm->lock
   * and then reach vmm_map_page()/vmm_unmap_page(), which take vmm_lock.
   * This path used to take them the other way round (mm->lock from inside
   * the vmm_lock section below), so a CoW fault on one CPU could deadlock
   * against an mprotect()/mmap() on another, with neither able to back off. */
retry_cow:
  spinlock_acquire(&current->mm->lock);
  if (cow_must_wait(current->mm, virt)) {
    spinlock_release(&current->mm->lock);
    bool irq_state = pf_enable_irqs_for_wait();
    while (cow_must_wait(current->mm, virt)) {
      tlb_shootdown_poll(); /* answers the flush if IRQs stay masked */
      if (user_mode)
        sched_yield();
      else
        __builtin_ia32_pause();
    }
    pf_restore_irqs_after_wait(irq_state);
    goto retry_cow;
  }
  vmm_lock_acquire_for((uint64_t *)target_cr3, virt);

  /* Every bail-out from the walk below has to unwind the pair again. */
#define WALK_UNLOCK()                                                          \
do {                                                                         \
  vmm_lock_release();                                       \
  spinlock_release(&current->mm->lock);                                      \
} while (0)
#define WALK_REJECT(reason, d1, d2)                                             \
do {                                                                         \
  WALK_UNLOCK();                                                             \
  return PF_REJECT((reason), (d1), (d2));                                    \
} while (0)
#define WALK_OOM(reason, d1, d2)                                                \
do {                                                                         \
  WALK_UNLOCK();                                                             \
  if (!user_mode)                                                            \
    return PF_REJECT((reason), (d1), (d2));                                    \
  if (!reclaimed) {                                                          \
    reclaimed = true;                                                        \
    vmm_fault_reclaim_on_failure();                                          \
    goto retry_cow;                                                          \
  }                                                                          \
  kprintf("[VMM] OOM during copy-on-write tid=%u: %s\n", current->tid, reason);  \
  vmm_fault_oom(current);                                                     \
  return 0;                                                                  \
} while (0)

  uint64_t pml4e = pml4[(virt >> 39) & 511];
  if (!(pml4e & PAGE_FLAG_PRESENT))
    WALK_REJECT("write walk: PML4E is not present", pml4e, virt);
  uint64_t *pdpt = (uint64_t *)PHYS_TO_VIRT(pml4e & PAGE_MASK);

  uint64_t pdpte = pdpt[(virt >> 30) & 511];
  if (!(pdpte & PAGE_FLAG_PRESENT) || (pdpte & PAGE_FLAG_PS))
    WALK_REJECT("write walk: PDPT entry missing or a 1GB page", pdpte, virt);

  uint64_t *pd = (uint64_t *)PHYS_TO_VIRT(pdpte & PAGE_MASK);
  uint64_t pde = pd[(virt >> 21) & 511];
  if (!(pde & PAGE_FLAG_PRESENT))
    WALK_REJECT("write walk: PD entry missing", pde, virt);

  if (pde & PAGE_FLAG_PS) {
    if (pde & PAGE_FLAG_RW) {
      // Stale TLB: Another thread in this process already broke CoW on this
      // huge page.
      WALK_UNLOCK();
      /* Permission upgrade only (RO -> RW on the same frame): only the
       * local TLB needs to drop the read-only entry; any other CPU hitting
       * a spurious #PF on a stale RO TLB entry will invalidate locally. */
      vmm_flush_tlb(virt);
      return 0;
    }

    int v_numa_policy = 0;
    uint64_t v_numa_nodemask = 0;
    int v_numa_preferred_node = 0;
    struct vma *v = vma_find(&current->mm->vmas, cr2);
    if (v) {
      v_numa_policy = v->numa_policy;
      v_numa_nodemask = v->numa_nodemask;
      v_numa_preferred_node = v->numa_preferred_node;
      if ((v->flags & MAP_PRIVATE) && (v->prot & PROT_WRITE)) {
        pde |= PAGE_FLAG_COW;
        pd[(virt >> 21) & 511] = pde;
      }
    }

    if (!(pde & PAGE_FLAG_COW)) {
      WALK_UNLOCK();
      if (user_mode) {
        if (KLOG_RATELIMITED("VMM huge write-protect fault"))
          kprintf("[VMM] Write-protect fault on huge page at CR2=0x%016llX RIP=0x%016llX tid=%llu RSP=0x%016llX\n",
                  (unsigned long long)cr2, (unsigned long long)regs->rip,
                  (unsigned long long)current->tid,
                  (unsigned long long)regs->rsp);
        return PF_REJECT("write-protect violation: present huge page is read-only and not CoW",
                         pde, 0);
      }
      return PF_REJECT("write-protect violation: ring-0 write to read-only huge page",
                       pde, 0);
    }

    uint64_t old_huge = pde & PAGE_MASK;
    uint16_t refs = pmm_get_ref((void *)old_huge);

    if (!vmm_huge_frames_shared(old_huge)) {
      // Sole owner: unprotect in place.
      pd[(virt >> 21) & 511] = (pde & ~(PAGE_FLAG_COW | PAGE_FLAG_REFAULT)) | PAGE_FLAG_RW;
      pml4[(virt >> 39) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      pdpt[(virt >> 30) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      WALK_UNLOCK();
      /* Permission upgrade only (RO -> RW on the same frame): only the
       * local TLB needs to drop the read-only entry; any other CPU hitting
       * a spurious #PF on a stale RO TLB entry will invalidate locally. */
      vmm_flush_tlb(virt);
      return 0;
    }

    // Multiple owners: allocate a fresh 2MB huge page.
    void *new_huge = vmm_alloc_huge_page_numa(v_numa_policy, v_numa_nodemask,
                                              v_numa_preferred_node, virt);
    if (new_huge) {
      memcpy(PHYS_TO_VIRT((uint64_t)new_huge), PHYS_TO_VIRT(old_huge), 2ULL * 1024 * 1024);
      bool flushed;
      uint32_t *busy = cow_install(
          current->mm, &pd[(virt >> 21) & 511],
          ((uint64_t)new_huge & PAGE_MASK) |
              (pde & ~PAGE_MASK & ~(PAGE_FLAG_COW | PAGE_FLAG_REFAULT)),
          virt, true, &flushed);
      pml4[(virt >> 39) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      pdpt[(virt >> 30) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      WALK_UNLOCK();
      if (!flushed)
        pf_tlb_shootdown_page_sync(virt);
      if (busy)
        cow_page_done(current->mm, busy);
      for (size_t p = 0; p < 512; p++)
        pmm_decref((void *)(old_huge + p * PAGE_SIZE));
      if (busy)
        goto retry_cow; /* the only owner now: allow writes */
      return 0;
    }

    // Fragmentation fallback: allocate a 4KB page table and split the 2MB huge page.
    void *pt_phys = pmm_alloc();
    if (!pt_phys)
      WALK_OOM("CoW copy: PMM out of memory for huge page split PT", old_huge, refs);

    uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT((uint64_t)pt_phys);
    bool pat = (pde & (1ULL << 12)) != 0;
    uint64_t pte_flags = (pde & ~PAGE_MASK & ~((1ULL << 12) | PAGE_FLAG_PS)) |
                         PAGE_FLAG_PRESENT;
    if (pat)
      pte_flags |= PAGE_FLAG_PAT;

    for (size_t p = 0; p < 512; p++)
      pt_virt[p] = (old_huge + p * PAGE_SIZE) | pte_flags;

    uint64_t table_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_USER;
    pd[(virt >> 21) & 511] = ((uint64_t)pt_phys & PAGE_MASK) | table_flags;
    pde = pd[(virt >> 21) & 511];
    // Fall through to 4KB CoW handler using this new page table.
  }

  uint64_t *pt = (uint64_t *)PHYS_TO_VIRT(pde & PAGE_MASK);
  uint64_t *pte = &pt[(virt >> 12) & 511];
  if (!(*pte & PAGE_FLAG_PRESENT)) {
    /* Reclaim or munmap can remove the mapping after the CPU raised the
     * protection fault, including while zram_balance() runs above. Retry
     * with a fresh translation so the non-present fault path can swap the
     * page back in (or reject a genuinely invalid access). */
    WALK_UNLOCK();
    vmm_flush_tlb(virt);
    return 0;
  }

  /* The frame the PTE stopped pointing at, and whether a flush is owed.
   * Both are acted on only after the locks are dropped - see below. */
  uint64_t cow_old_phys = 0;
  bool cow_broken = false;
  uint32_t *cow_busy = NULL; /* raised: the new frame is still read-only */
  uint64_t cow_value = 0;
  bool cow_flushed = false;

  if (*pte & PAGE_FLAG_RW) {
    // Stale TLB: Another thread in this process already broke CoW on this
    // page.
    WALK_UNLOCK();
    vmm_flush_tlb(virt);
    return 0;
  }

  if (!(*pte & PAGE_FLAG_COW)) {
    // Not marked COW yet. Is it a MAP_PRIVATE VMA that's now writable?
    // (This can happen if it was first mapped read-only and then mprotected).
    // mm->lock is already held, so the VMA tree may be walked directly.
    int v_numa_policy = 0;
    uint64_t v_numa_nodemask = 0;
    int v_numa_preferred_node = 0;
    struct vma *v = vma_find(&current->mm->vmas, cr2);
    if (v) {
      v_numa_policy = v->numa_policy;
      v_numa_nodemask = v->numa_nodemask;
      v_numa_preferred_node = v->numa_preferred_node;
      if ((v->flags & MAP_PRIVATE) && (v->prot & PROT_WRITE)) {
        // Writable private mappings may have been remapped read-only for
        // CoW. Read-only executable/file mappings must stay protected.
        *pte |= PAGE_FLAG_COW;
      }
    }
  }

  if (*pte & PAGE_FLAG_COW) {
    uint64_t old_phys = *pte & PAGE_MASK;

    if (old_phys == pmm_get_zero_page_phys()) {
      // Prefer an idle-zeroed frame; fall back to alloc+zero inline.
      void *new_phys = vmm_zero_pool_usable(MPOL_DEFAULT)
                           ? vmm_anon_zeroed_page()
                           : NULL;
      if (!new_phys) {
        new_phys = vmm_alloc_page_numa(0, 0, 0, virt);
        if (!new_phys)
          WALK_OOM("CoW break of the shared zero page: PMM out of memory",
                   old_phys, 0);

        page_zero(PHYS_TO_VIRT((uint64_t)new_phys));
      }

      bool flushed;
      uint64_t value =
          ((uint64_t)new_phys & PAGE_MASK) |
          (*pte & ~PAGE_MASK & ~(PAGE_FLAG_COW | PAGE_FLAG_REFAULT));
      uint32_t *busy =
          cow_install(current->mm, pte, value, virt, false, &flushed);
      pml4[(virt >> 39) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      pdpt[(virt >> 30) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      pd[(virt >> 21) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
      WALK_UNLOCK();
      if (!flushed)
        pf_tlb_shootdown_page_sync(virt);
      if (busy) {
        bool done = cow_finish(current->mm, target_cr3, virt, value);
        cow_page_done(current->mm, busy);
        if (!done)
          goto retry_cow;
      }
      return 0; // zero page CoW broken with fresh zeroed page
    }

    uint16_t refs = pmm_get_ref((void *)old_phys);

    if (refs > 1) {
      // Multiple owners — make a private copy.
      void *new_phys = vmm_alloc_page_numa(0, 0, 0, virt);
      if (!new_phys)
        WALK_OOM("CoW copy: PMM out of memory", old_phys, refs);

      page_copy(PHYS_TO_VIRT((uint64_t)new_phys), PHYS_TO_VIRT(old_phys));

      cow_value = ((uint64_t)new_phys & PAGE_MASK) |
                  (*pte & ~PAGE_MASK & ~(PAGE_FLAG_COW | PAGE_FLAG_REFAULT));
      cow_busy = cow_install(current->mm, pte, cow_value, virt, false,
                             &cow_flushed);
      // Released after the flush below, not here.
      cow_old_phys = old_phys;
    } else {
      // Sole owner — just make it writable in place.
      *pte &= ~(PAGE_FLAG_COW | PAGE_FLAG_REFAULT);
      *pte |= PAGE_FLAG_RW;
      cow_unshare_around(current->mm, pt, virt);
    }

    pml4[(virt >> 39) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
    pdpt[(virt >> 30) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
    pd[(virt >> 21) & 511] |= (PAGE_FLAG_RW | PAGE_FLAG_USER);
    cow_broken = true;
  }

  WALK_UNLOCK();
#undef WALK_UNLOCK
#undef WALK_REJECT
#undef WALK_OOM

  if (cow_broken) {
    if (cow_old_phys) {
      /* Frame replaced (old_phys -> new_phys): shoot down synchronously
       * across CPUs before returning or releasing old_phys. */
      if (!cow_flushed)
        pf_tlb_shootdown_page_sync(virt);
      bool done = true;
      if (cow_busy) {
        done = cow_finish(current->mm, target_cr3, virt, cow_value);
        cow_page_done(current->mm, cow_busy);
      }
      pmm_decref((void *)cow_old_phys);
      if (!done)
        goto retry_cow;
    } else {
      /* Sole-owner RO -> RW upgrade on the same frame: no remote shootdown. */
      vmm_flush_tlb(virt);
    }
    return 0; // fault handled
  }

  // Present page, write fault, no COW flag → genuine write protection
  // violation.
  if (user_mode) {
    if (KLOG_RATELIMITED("VMM write-protect fault"))
      kprintf("[VMM] Write-protect fault at CR2=0x%016llX RIP=0x%016llX tid=%llu RSP=0x%016llX\n",
              (unsigned long long)cr2, (unsigned long long)regs->rip,
              (unsigned long long)current->tid,
              (unsigned long long)regs->rsp);
    return PF_REJECT("write-protect violation: present page is read-only and "
                     "not CoW", *pte, *pte & PAGE_FLAG_COW);
  }
  return PF_CONTINUE;
}
