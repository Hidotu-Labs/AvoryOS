#include "vmm_internal.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include <ascension/sched/sched.h>

/* Truncate and hole punch of shmem files: unmap the removed pages, so that
 * their memory is really free and every program sees the hole. */
#define SHMEM_UNMAP_BATCH 128u

struct unmap_batch {
  uint64_t frames[SHMEM_UNMAP_BATCH];
  unsigned n;
};

struct shmem_gone {
  vfs_node_t *node;
  tmpfs_page_t **pages;
  size_t count;
  size_t unmapped; /* no program maps the pages before this one */
};

/* The caller holds one reference to each page; each mapping holds another. */
static bool shmem_still_mapped(struct shmem_gone *g) {
  while (g->unmapped < g->count &&
         pmm_get_ref((void *)g->pages[g->unmapped]->phys) <= 1)
    g->unmapped++;
  return g->unmapped < g->count;
}

static size_t shmem_first_from(const struct shmem_gone *g, uint64_t index) {
  size_t low = 0, high = g->count;
  while (low < high) {
    size_t mid = low + (high - low) / 2;
    if (g->pages[mid]->page_index < index)
      low = mid + 1;
    else
      high = mid;
  }
  return low;
}

/* Clear the entries of v, from va on, that still show a removed page. A page
 * that a private mapping copied is not the file's any more and stays. Returns
 * where to continue. Caller holds mm->lock. */
static uint64_t shmem_unmap_vma(uint64_t cr3, struct vma *v, uint64_t va,
                                const struct shmem_gone *g,
                                struct unmap_batch *b) {
  uint64_t base = v->offset / PAGE_SIZE;
  uint64_t end = base + (v->end - v->start) / PAGE_SIZE;
  for (size_t i = shmem_first_from(g, base + (va - v->start) / PAGE_SIZE);
       i < g->count && g->pages[i]->page_index < end; i++) {
    va = v->start + (g->pages[i]->page_index - base) * PAGE_SIZE;
    if (b->n == SHMEM_UNMAP_BATCH)
      return va;
    vmm_lock_acquire_for((uint64_t *)cr3, va);
    uint64_t *pte = vmm_get_pte_ptr((uint64_t *)cr3, va);
    if (pte && (*pte & PAGE_FLAG_PRESENT) &&
        (*pte & PAGE_MASK) == g->pages[i]->phys) {
      __atomic_store_n(pte, 0, __ATOMIC_RELEASE);
      b->frames[b->n++] = g->pages[i]->phys;
    }
    vmm_lock_release();
  }
  return v->end;
}

#define SHMEM_VMAS_PER_HOLD 256u

static void shmem_unmap_mm(struct mm_struct *mm, uint64_t cr3,
                           const struct shmem_gone *g) {
  struct unmap_batch b = {.n = 0};
  uint64_t va = 0;
  bool done = false;
  while (!done) {
    spinlock_acquire(&mm->lock);
    for (unsigned i = 0; i < SHMEM_VMAS_PER_HOLD && b.n < SHMEM_UNMAP_BATCH;
         i++) {
      struct vma *v = vmm_vma_after(mm->vmas.root, va);
      if (!v) {
        done = true;
        break;
      }
      if (va < v->start)
        va = v->start;
      if (v->file_node && !v->linux_vma &&
          vfs_backing_node((vfs_node_t *)v->file_node) == g->node)
        va = shmem_unmap_vma(cr3, v, va, g, &b);
      else
        va = v->end;
    }
    spinlock_release(&mm->lock);
    if (b.n)
      tlb_shootdown_context_for_pcid(cr3, mm->pcid);
    for (unsigned i = 0; i < b.n; i++)
      pmm_decref((void *)b.frames[i]);
    b.n = 0;
  }
}

void vmm_unmap_shmem_pages(vfs_node_t *node, tmpfs_page_t **pages,
                           size_t count) {
  struct shmem_gone g = {.node = vfs_backing_node(node), .pages = pages,
                         .count = count};
  struct thread *self = sched_get_current();
  /* Most files are mapped by the caller alone or by nobody. */
  if (shmem_still_mapped(&g) && self && self->mm && self->cr3)
    shmem_unmap_mm(self->mm, self->cr3, &g);
  struct mm_struct *at = NULL;
  while (shmem_still_mapped(&g)) {
    uint64_t cr3 = 0;
    struct mm_struct *mm = vmm_pin_next_mm(at, &cr3);
    if (!mm)
      break;
    at = mm;
    shmem_unmap_mm(mm, cr3, &g);
    mm_put(mm, cr3);
  }
}
