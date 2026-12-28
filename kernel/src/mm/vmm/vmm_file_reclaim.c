#include "vmm_internal.h"
#include "apic/lapic_timer.h"
#include "hal/hal.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include <ascension/sched/sched.h>

/* Reclaim of mapped file pages.
 *
 * The page cache can only release a page no program maps, so code and
 * constants of a library that ran once used to stay in memory until the
 * program exited. This sweep unmaps such pages when nobody used them lately;
 * the cache can then release them, and a later access faults them back in.
 *
 * A page is unmapped only if its accessed bit stayed clear for a whole
 * interval. A sweep clears the bits it finds set and ends with a TLB flush, so
 * the CPU sets the bit again on the next use. A clear bit in the next sweep
 * therefore also means that no TLB holds the page: a thread that writes to it
 * after the unmap gets a private copy, and no other thread can still be
 * reading the old frame. */
#define FILE_SWEEP_BATCH 128u

static uint64_t sweep_end_ms, sweeps, unmapped_pages;
static uint32_t sweep_active;
static struct mm_struct *sweep_cursor; /* compared only, never followed */

struct file_batch {
  uint64_t frames[FILE_SWEEP_BATCH];
  unsigned n;
  bool aged; /* accessed bits were cleared since the last flush */
};

struct vma *vmm_vma_after(struct vma *v, uint64_t va) {
  struct vma *best = NULL;
  while (v) {
    if (v->end > va) {
      best = v;
      v = v->left;
    } else {
      v = v->right;
    }
  }
  return best;
}

/* Handle the part of one page table that v covers, from va on. Returns where
 * to continue. Caller holds mm->lock. */
static uint64_t sweep_table(uint64_t cr3, struct vma *v, uint64_t va,
                            bool unmap, struct file_batch *b) {
  uint64_t end = (va | 0x1FFFFFULL) + 1;
  if (end > v->end)
    end = v->end;
  vmm_lock_acquire_for((uint64_t *)cr3, va);
  uint64_t *pte = vmm_get_pte_ptr((uint64_t *)cr3, va);
  if (!pte)
    va = end;
  for (; va < end && b->n < FILE_SWEEP_BATCH; va += PAGE_SIZE, pte++) {
    uint64_t entry = __atomic_load_n(pte, __ATOMIC_RELAXED);
    if (!(entry & PAGE_FLAG_PRESENT) || (entry & PAGE_FLAG_MLOCKED) ||
        !vmm_pte_can_refault(entry, v, va))
      continue;
    if (entry & PAGE_FLAG_A) {
      __atomic_fetch_and(pte, ~PAGE_FLAG_A, __ATOMIC_RELAXED);
      b->aged = true;
      continue;
    }
    /* The exchange fails if a CPU sets the accessed bit meanwhile. */
    if (unmap && __atomic_compare_exchange_n(pte, &entry, 0, false,
                                             __ATOMIC_ACQ_REL,
                                             __ATOMIC_RELAXED))
      b->frames[b->n++] = entry & PAGE_MASK;
  }
  vmm_lock_release();
  return va;
}

/* Returns the pages that no program maps any more. Call without locks. */
static size_t batch_finish(uint64_t cr3, uint16_t pcid, struct file_batch *b) {
  size_t freeable = 0;
  if (b->n || b->aged)
    tlb_shootdown_context_for_pcid(cr3, pcid);
  for (unsigned i = 0; i < b->n; i++) {
    /* One reference is ours and one is the cache's. */
    if (pmm_get_ref((void *)b->frames[i]) == 2)
      freeable++;
    pmm_decref((void *)b->frames[i]);
  }
  __atomic_add_fetch(&unmapped_pages, b->n, __ATOMIC_RELAXED);
  b->n = 0;
  b->aged = false;
  return freeable;
}

static size_t sweep_mm(struct mm_struct *mm, uint64_t cr3, size_t target) {
  struct file_batch b = {.n = 0};
  size_t freeable = 0;
  uint64_t va = 0;
  for (;;) {
    spinlock_acquire(&mm->lock);
    struct vma *v = mm->mlockall_future ? NULL : vmm_vma_after(mm->vmas.root, va);
    if (!v) {
      spinlock_release(&mm->lock);
      break;
    }
    if (va < v->start)
      va = v->start;
    if (!v->file_node || !(v->flags & MAP_PRIVATE) ||
        (v->flags & MAP_LOCKED) || v->linux_vma)
      va = v->end;
    else
      va = sweep_table(cr3, v, va, freeable < target, &b);
    spinlock_release(&mm->lock);
    if (b.n == FILE_SWEEP_BATCH) {
      freeable += batch_finish(cr3, mm->pcid, &b);
      sched_yield();
    }
  }
  return freeable + batch_finish(cr3, mm->pcid, &b);
}

/* Pin the live mm with the lowest address above `after`, so that each one is
 * visited once however many threads share it. */
struct mm_struct *vmm_pin_next_mm(struct mm_struct *after, uint64_t *cr3) {
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  struct mm_struct *best = NULL;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->is_idle || t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE ||
        !t->mm || !t->cr3 || (uintptr_t)t->mm <= (uintptr_t)after ||
        (best && (uintptr_t)t->mm >= (uintptr_t)best))
      continue;
    best = t->mm;
    *cr3 = t->cr3;
  }
  if (best)
    __atomic_add_fetch(&best->ref_count, 1, __ATOMIC_ACQ_REL);
  spinlock_release(&tid_lock);
  return best;
}

/* Unmap file pages that went unused since the last sweep, until about `target`
 * of them can be released by the page cache. Every program is still aged.
 * Returns the number of releasable pages; 0 when the last sweep was less than
 * `min_age_ms` ago. */
size_t vmm_unmap_cold_file_pages(size_t target, uint32_t min_age_ms) {
  uint64_t now = lapic_timer_get_ms();
  if (!target || !hal_irq_enabled() ||
      (sweeps && now - sweep_end_ms < min_age_ms) ||
      __atomic_exchange_n(&sweep_active, 1, __ATOMIC_ACQUIRE))
    return 0;

  size_t freeable = 0;
  struct mm_struct *first = sweep_cursor, *at = first;
  bool wrapped = false;
  for (;;) {
    uint64_t cr3 = 0;
    struct mm_struct *mm = vmm_pin_next_mm(at, &cr3);
    if (!mm || (wrapped && (uintptr_t)mm > (uintptr_t)first)) {
      if (mm)
        mm_put(mm, cr3);
      if (wrapped || !first)
        break;
      wrapped = true;
      at = NULL;
      continue;
    }
    at = mm;
    freeable += sweep_mm(mm, cr3, target - freeable);
    /* The next sweep starts with the programs this one did not reach. */
    sweep_cursor = mm;
    mm_put(mm, cr3);
    if (freeable >= target)
      break;
    sched_yield();
  }
  sweeps++;
  sweep_end_ms = lapic_timer_get_ms();
  __atomic_store_n(&sweep_active, 0, __ATOMIC_RELEASE);
  return freeable;
}

void vmm_file_reclaim_stats(uint64_t *out_sweeps, uint64_t *out_unmapped) {
  *out_sweeps = __atomic_load_n(&sweeps, __ATOMIC_RELAXED);
  *out_unmapped = __atomic_load_n(&unmapped_pages, __ATOMIC_RELAXED);
}
