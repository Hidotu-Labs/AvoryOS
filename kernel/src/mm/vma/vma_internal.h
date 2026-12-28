/* Shared by vma.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_MM_VMA_VMA_INTERNAL_H
#define SRC_MM_VMA_VMA_INTERNAL_H

#include <ascension/mm/vma.h>
#include "../lib/tsc.h"
#include "../console/klog.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/slab_cache.h>
#ifdef AVORY_VMA_ANONYMOUS_ONLY
#include <ascension/mm/pmm.h>

static inline struct vma *vma_node_alloc(void) {
  void *phys = pmm_alloc_page();
  return phys ? (struct vma *)((uintptr_t)phys + pmm_get_hhdm_offset()) : NULL;
}

static inline void vma_node_free(struct vma *v) {
  pmm_free_page((void *)((uintptr_t)v - pmm_get_hhdm_offset()));
}

static inline void vma_file_ref(void *file_node) { (void)file_node; }
static inline void vma_file_unref(void *file_node) { (void)file_node; }
#else
// Slab-accelerated allocation for VMA nodes
// Falls back to kmalloc if the vma_cache hasn't been created yet (early boot).
static inline struct vma *vma_node_alloc(void) {
  if (vma_cache)
    return (struct vma *)kmem_cache_alloc(vma_cache);
  return (struct vma *)kmalloc(sizeof(struct vma));
}

static inline void vma_node_free(struct vma *v) {
  if (vma_cache)
    kmem_cache_free(vma_cache, v);
  else
    kfree(v);
}

static inline void vma_file_ref(void *file_node) {
  if (file_node)
    vfs_node_ref((vfs_node_t *)file_node);
}

static inline void vma_file_unref(void *file_node) {
  if (file_node)
    vfs_close((vfs_node_t *)file_node);
}

#endif

// Helper macros
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* An AVL tree of 2^31 nodes is at most 45 levels deep. */
#define VMA_MAX_DEPTH 48

static inline struct vma *vma_next(struct vma_list *list, struct vma *v);

void vma_linux_get(void *linux_vma);
void vma_linux_put(void *linux_vma);
struct vma **find_slot(struct vma_list *list, uint64_t start,
                              struct vma **slots[], int *depth);
void fix_path(struct vma **slots[], int depth);
void vma_list_init(struct vma_list *list);
void vma_list_destroy(struct vma_list *list);
struct vma *vma_find(struct vma_list *list, uint64_t addr);
struct vma *vma_find_overlap(struct vma_list *list, uint64_t start,
                             uint64_t end);

static inline void vma_linux_ref(void *linux_vma) {
  vma_linux_get(linux_vma);
}

static inline void vma_drop_linux_ref(struct vma *v) {
  if (v && v->linux_vma) {
    vma_linux_put(v->linux_vma);
    v->linux_vma = NULL;
  }
}

/* A System V segment counts the mappings attached to it, so a program that
 * exits or unmaps without shmdt() must detach too. The caller of vma_add()
 * has counted its own mapping already. */
static inline void vma_shm_ref(const struct vma *v) {
  extern void shm_vma_open(uint32_t) __attribute__((weak));
  if ((v->flags & MAP_SYSV_SHM) && shm_vma_open)
    shm_vma_open((uint32_t)(v->offset >> 32));
}

static inline int get_height(struct vma *n) { return n ? n->height : 0; }

/* Mappings are sorted and never overlap, so the subtree ends where its right
 * side ends, and no gap below can be negative. */
static inline void update_node(struct vma *n) {
  struct vma *l = n->left;
  struct vma *r = n->right;
  uint64_t gap = 0;

  n->height = 1 + MAX(get_height(l), get_height(r));
  n->min_start = l ? l->min_start : n->start;
  n->max_end = r ? r->max_end : n->end;
  if (l)
    gap = MAX(l->max_gap, n->start - l->max_end);
  if (r) {
    gap = MAX(gap, r->max_gap);
    gap = MAX(gap, r->min_start - n->end);
  }
  n->max_gap = gap;
}

static inline struct vma *min_value_node(struct vma *node) {
  struct vma *current = node;
  while (current->left != NULL)
    current = current->left;
  return current;
}

static inline void vma_cache_forget(struct vma_list *list, struct vma *v) {
  for (int i = 0; i < VMA_CACHE_SIZE; i++)
    if (list->cache[i] == v)
      list->cache[i] = NULL;
}

static inline void vma_cache_flush(struct vma_list *list) {
  if (!list)
    return;
  for (int i = 0; i < VMA_CACHE_SIZE; i++)
    list->cache[i] = NULL;
}

/* `mask` is all ones for `a` and zero for `b`. */
static inline struct vma *vma_select(uint64_t mask, struct vma *a,
                                     struct vma *b) {
  return (struct vma *)(((uint64_t)a & mask) | ((uint64_t)b & ~mask));
}

/* Return the last mapping starting at or below `key`; `*above` receives the
 * first one starting above it.  The direction at each level is unpredictable,
 * so there is no branch on it and no early exit. */
static inline struct vma *vma_neighbors(struct vma *n, uint64_t key,
                                        struct vma **above) {
  struct vma *lo = NULL;
  struct vma *hi = NULL;
  while (n) {
    uint64_t right = -(uint64_t)(n->start <= key);
    /* Hide the value, or the compiler turns the selection into a branch. */
    __asm__("" : "+r"(right));
    lo = vma_select(right, n, lo);
    hi = vma_select(right, hi, n);
    n = vma_select(right, n->right, n->left);
  }
  *above = hi;
  return lo;
}

/* The mapping after `v`.  Without a right side it is somewhere above. */
static inline struct vma *vma_next(struct vma_list *list, struct vma *v) {
  struct vma *next;
  if (v->right)
    return min_value_node(v->right);
  vma_neighbors(list->root, v->start, &next);
  return next;
}

#endif
