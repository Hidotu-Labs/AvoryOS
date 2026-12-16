#include <ascension/mm/vma.h>
/* VMA mutations are on mmap/munmap and fault-adjacent hot paths.  Keep the
 * timing probes opt-in: tsc_probe_record() serializes samples through a global
 * spinlock, which creates cross-CPU contention precisely while profiling a
 * mapping-heavy workload.  Define ASCENT_PROFILE_VMA to collect these probes
 * in a diagnostic build. */
#if defined(ASCENT_PROFILE_VMA)
#define TSC_PROBES_ENABLE
#endif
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

static inline void vma_drop_file_ref(struct vma *v) {
  if (v && v->file_node)
    vma_file_unref(v->file_node);
}

/* Linux vm_area_struct wrapper lifetime.  Native nodes share one wrapper per
 * original mapping; the bridge calls vm_ops->close() exactly once, when the
 * last reference drops (kernel/linuxkpi/src/mmap.c). */
void vma_linux_get(void *linux_vma) {
  extern void linuxkpi_vma_ref(void *) __attribute__((weak));
  if (linux_vma && linuxkpi_vma_ref)
    linuxkpi_vma_ref(linux_vma);
}

void vma_linux_put(void *linux_vma) {
  extern void linuxkpi_vma_unref(void *) __attribute__((weak));
  if (linux_vma && linuxkpi_vma_unref)
    linuxkpi_vma_unref(linux_vma);
}

static inline void vma_linux_ref(void *linux_vma) {
  vma_linux_get(linux_vma);
}

static inline void vma_drop_linux_ref(struct vma *v) {
  if (v && v->linux_vma) {
    vma_linux_put(v->linux_vma);
    v->linux_vma = NULL;
  }
}

// Helper macros
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

static int get_height(struct vma *n) { return n ? n->height : 0; }

static uint64_t get_max_end(struct vma *n) { return n ? n->max_end : 0; }

static void update_node(struct vma *n) {
  if (!n)
    return;
  n->height = 1 + MAX(get_height(n->left), get_height(n->right));
  n->min_start = n->left ? n->left->min_start : n->start;
  n->max_end = n->end;
  uint64_t max_left = get_max_end(n->left);
  uint64_t max_right = get_max_end(n->right);
  if (max_left > n->max_end)
    n->max_end = max_left;
  if (max_right > n->max_end)
    n->max_end = max_right;

  uint64_t gap = 0;
  if (n->left) {
    if (n->left->max_gap > gap)
      gap = n->left->max_gap;
    if (n->start > n->left->max_end) {
      uint64_t lg = n->start - n->left->max_end;
      if (lg > gap)
        gap = lg;
    }
  }
  if (n->right) {
    if (n->right->max_gap > gap)
      gap = n->right->max_gap;
    if (n->right->min_start > n->end) {
      uint64_t rg = n->right->min_start - n->end;
      if (rg > gap)
        gap = rg;
    }
  }
  n->max_gap = gap;
}

static struct vma *right_rotate(struct vma *y) {
  struct vma *x = y->left;
  struct vma *T2 = x->right;

  x->right = y;
  y->left = T2;

  update_node(y);
  update_node(x);
  return x;
}

static struct vma *left_rotate(struct vma *x) {
  struct vma *y = x->right;
  struct vma *T2 = y->left;

  y->left = x;
  x->right = T2;

  update_node(x);
  update_node(y);
  return y;
}

static int get_balance(struct vma *n) {
  return n ? get_height(n->left) - get_height(n->right) : 0;
}

static struct vma *insert_node(struct vma *node, struct vma *new_node) {
  if (!node)
    return new_node;

  if (new_node->start < node->start)
    node->left = insert_node(node->left, new_node);
  else if (new_node->start > node->start)
    node->right = insert_node(node->right, new_node);
  else
    return node; // Duplicate overlapping start boundaries rejected natively
                 // inside vma_add earlier

  update_node(node);

  int balance = get_balance(node);

  // Left Left
  if (balance > 1 && new_node->start < node->left->start)
    return right_rotate(node);

  // Right Right
  if (balance < -1 && new_node->start > node->right->start)
    return left_rotate(node);

  // Left Right
  if (balance > 1 && new_node->start > node->left->start) {
    node->left = left_rotate(node->left);
    return right_rotate(node);
  }

  // Right Left
  if (balance < -1 && new_node->start < node->right->start) {
    node->right = right_rotate(node->right);
    return left_rotate(node);
  }

  return node;
}

static struct vma *min_value_node(struct vma *node) {
  struct vma *current = node;
  while (current->left != NULL)
    current = current->left;
  return current;
}

static struct vma *delete_node(struct vma *node, uint64_t start,
                               bool *deleted) {
  if (!node)
    return node;

  if (start < node->start)
    node->left = delete_node(node->left, start, deleted);
  else if (start > node->start)
    node->right = delete_node(node->right, start, deleted);
  else {
    // Node to delete found
    *deleted = true;

    if (!node->left || !node->right) {
      struct vma *temp = node->left ? node->left : node->right;
      if (!temp) {
        vma_drop_file_ref(node);
        vma_drop_linux_ref(node);
        vma_node_free(node);
        node = NULL;
      } else {
        struct vma *unlinked = node;
        node = temp;
        vma_drop_file_ref(unlinked);
        vma_drop_linux_ref(unlinked);
        vma_node_free(unlinked);
      }
    } else {
      // Node with two children: Get the inorder successor (smallest in the
      // right subtree)
      struct vma *temp = min_value_node(node->right);

      // The deleted node's file reference goes away, while the successor's
      // reference moves into this node with the copied payload below.
      vma_drop_file_ref(node);
      vma_drop_linux_ref(node);

      // Copy the inorder successor's data to this node
      node->start = temp->start;
      node->end = temp->end;
      node->prot = temp->prot;
      node->flags = temp->flags;
      node->offset = temp->offset;
      node->file_size = temp->file_size;
      node->fd = temp->fd;
      node->file_node = temp->file_node;
      temp->file_node = NULL;
      node->linux_vma = temp->linux_vma;
      temp->linux_vma = NULL;
      node->numa_policy = temp->numa_policy;
      node->numa_nodemask = temp->numa_nodemask;
      node->numa_preferred_node = temp->numa_preferred_node;
      node->pkey = temp->pkey;

      // Delete the inorder successor
      node->right = delete_node(node->right, temp->start, deleted);
    }
  }

  if (!node)
    return node;

  update_node(node);
  int balance = get_balance(node);

  // Left Left
  if (balance > 1 && get_balance(node->left) >= 0)
    return right_rotate(node);

  // Left Right
  if (balance > 1 && get_balance(node->left) < 0) {
    node->left = left_rotate(node->left);
    return right_rotate(node);
  }

  // Right Right
  if (balance < -1 && get_balance(node->right) <= 0)
    return left_rotate(node);

  // Right Left
  if (balance < -1 && get_balance(node->right) > 0) {
    node->right = right_rotate(node->right);
    return left_rotate(node);
  }

  return node;
}

static inline void vma_cache_flush(struct vma_list *list) {
  if (!list)
    return;
  for (int i = 0; i < VMA_CACHE_SIZE; i++)
    list->cache[i] = NULL;
}

void vma_list_init(struct vma_list *list) {
  list->root = NULL;
  list->count = 0;
  vma_cache_flush(list);
}

static void vma_destroy_recursive(struct vma *node) {
  if (!node)
    return;
  vma_destroy_recursive(node->left);
  vma_destroy_recursive(node->right);
  vma_drop_file_ref(node);
  vma_drop_linux_ref(node);
  vma_node_free(node);
}

void vma_list_destroy(struct vma_list *list) {
  vma_destroy_recursive(list->root);
  list->root = NULL;
  list->count = 0;
  vma_cache_flush(list);
}

int vma_add(struct vma_list *list, uint64_t start, uint64_t end, uint64_t prot,
            uint64_t flags, int fd, uint64_t offset, void *file_node,
            uint64_t file_size) {
  TSC_BEGIN(vma_add);
#ifdef AVORY_VMA_ANONYMOUS_ONLY
  if (file_node) {
    TSC_END(vma_add);
    return -1;
  }
#endif
  if (!list || start >= end) {
    TSC_END(vma_add);
    return -1;
  }
  if (file_node && offset > ~(uint64_t)0 - (end - start)) {
    TSC_END(vma_add);
    return -1;
  }
  if (vma_find_overlap(list, start, end)) {
    TSC_END(vma_add);
    return -1; // Overlapping regions rejected
  }

  struct vma *new_node = vma_node_alloc();
  if (!new_node) {
    TSC_END(vma_add);
    return -1; // OOM
  }

  new_node->start = start;
  new_node->end = end;
  new_node->min_start = start;
  new_node->max_end = end;
  new_node->max_gap = 0;
  new_node->prot = prot;
  new_node->flags = flags;
  new_node->offset = offset;
  new_node->file_size = file_size;
  new_node->fd = fd;
  new_node->file_node = file_node;
  vma_file_ref(file_node);
  new_node->linux_vma = NULL;
  new_node->pkey = 0;
  new_node->numa_policy = 0;
  new_node->numa_nodemask = 0;
  new_node->numa_preferred_node = 0;
  new_node->height = 1;
  new_node->left = NULL;
  new_node->right = NULL;

  list->root = insert_node(list->root, new_node);
  list->count++;

  // Prime MRU cache with newly inserted node
  list->cache[3] = list->cache[2];
  list->cache[2] = list->cache[1];
  list->cache[1] = list->cache[0];
  list->cache[0] = new_node;

  TSC_END(vma_add);
  return 0; // Success
}

void vma_attach_linux(struct vma_list *list, uint64_t start, void *linux_vma) {
  struct vma *v;

  if (!linux_vma)
    return;

  v = vma_find(list, start);
  if (!v || v->linux_vma == linux_vma)
    return;

  vma_drop_linux_ref(v);
  v->linux_vma = linux_vma;
  vma_linux_ref(linux_vma);
}

void vma_drop_list_release(struct vma_drop_list *drops) {
  if (!drops)
    return;
  for (uint32_t i = 0; i < drops->count; i++) {
    vma_file_unref(drops->entries[i].file_node);
    vma_linux_put(drops->entries[i].linux_vma);
  }
  drops->count = 0;
  drops->more = false;
}

static inline void vma_set_pkey(struct vma_list *list, uint64_t start,
                                uint8_t pkey) {
  if (pkey == 0)
    return;
  struct vma *s = vma_find(list, start);
  if (s)
    s->pkey = pkey;
}

bool vma_remove_collect(struct vma_list *list, uint64_t start, uint64_t end,
                        struct vma_drop_list *drops) {
  TSC_BEGIN(vma_remove);
  vma_cache_flush(list);
  if (drops)
    drops->more = false;
  bool overall_removed = false;
  struct vma *v;

  // Continuously find and process overlapping regions recursively
  while ((v = vma_find_overlap(list, start, end)) != NULL) {
    if (drops && (v->file_node || v->linux_vma) &&
        drops->count >= VMA_DROP_BATCH) {
      drops->more = true;
      break;
    }
    overall_removed = true;

    // Save current properties before deleting the structure
    uint64_t v_start = v->start;
    uint64_t v_end = v->end;
    uint64_t prot = v->prot;
    uint64_t flags = v->flags;
    uint8_t orig_pkey = v->pkey;
    int fd = v->fd;
    uint64_t offset = v->offset;
    uint64_t orig_file_size = v->file_size;
    void *vma_file_node = v->file_node;
    void *vma_linux_vma = v->linux_vma;
    vma_file_ref(vma_file_node);
    vma_linux_ref(vma_linux_vma);

    bool deleted = false;
    list->root = delete_node(list->root, v->start, &deleted);
    list->count--;

    bool split = false;
    // Case 1: Complete overlap - node is entirely subsumed -> do not re-insert
    // anything

    // Case 2: Unmap from middle - split into two flanking regions
    if (start > v_start && end < v_end) {
      split = true;
      uint64_t len1 = start - v_start;
      uint64_t sub1 = MIN(orig_file_size, len1);

      uint64_t rel2 = end - v_start;
      uint64_t len2 = v_end - end;
      uint64_t sub2 = (orig_file_size > rel2) ? MIN(orig_file_size - rel2, len2) : 0;

      if (vma_add(list, v_start, start, prot, flags, fd, offset, vma_file_node, sub1) == 0)
        vma_set_pkey(list, v_start, orig_pkey);
      vma_attach_linux(list, v_start, vma_linux_vma);
      if (vma_add(list, end, v_end, prot, flags, fd, offset + rel2, vma_file_node, sub2) == 0)
        vma_set_pkey(list, end, orig_pkey);
      vma_attach_linux(list, end, vma_linux_vma);
    }
    // Case 3: Unmap from start - shrinking start boundary forward
    else if (start <= v_start && end > v_start && end < v_end) {
      split = true;
      uint64_t rel = end - v_start;
      uint64_t len = v_end - end;
      uint64_t sub = (orig_file_size > rel) ? MIN(orig_file_size - rel, len) : 0;

      if (vma_add(list, end, v_end, prot, flags, fd, offset + rel, vma_file_node, sub) == 0)
        vma_set_pkey(list, end, orig_pkey);
      vma_attach_linux(list, end, vma_linux_vma);
    }
    // Case 4: Unmap from end - shrinking end boundary backward
    else if (end >= v_end && start > v_start && start < v_end) {
      split = true;
      uint64_t len = start - v_start;
      uint64_t sub = MIN(orig_file_size, len);

      if (vma_add(list, v_start, start, prot, flags, fd, offset, vma_file_node, sub) == 0)
        vma_set_pkey(list, v_start, orig_pkey);
      vma_attach_linux(list, v_start, vma_linux_vma);
    }

    if (!split && drops && (vma_file_node || vma_linux_vma)) {
      drops->entries[drops->count++] = (struct vma_drop_entry){
          .file_node = vma_file_node,
          .linux_vma = vma_linux_vma,
      };
    } else {
      vma_file_unref(vma_file_node);
      /* delete_node() dropped the original node's reference; the re-added split
       * pieces each took one above, so a wrapper shared by pieces stays alive
       * until the last piece goes.  A fully-covered node's last reference was
       * just dropped by delete_node(), closing the wrapper. */
      vma_linux_put(vma_linux_vma);
    }
  }

  TSC_END(vma_remove);
  return overall_removed;
}

bool vma_remove(struct vma_list *list, uint64_t start, uint64_t end) {
  return vma_remove_collect(list, start, end, NULL);
}

int vma_mprotect_pkey(struct vma_list *list, uint64_t start, uint64_t end,
                      uint64_t new_prot, int pkey) {
  uint64_t curr = start;
  while (curr < end) {
    struct vma *v = vma_find(list, curr);
    if (!v) {
      // Gap found. standard mprotect returns ENOMEM in this case if it hits a
      // gap.
      v = vma_find_overlap(list, curr, end);
      if (!v)
        break;
      curr = v->start;
      continue;
    }

    uint64_t m_start = MAX(v->start, start);
    uint64_t m_end = MIN(v->end, end);
    uint8_t target_pkey = (pkey >= 0) ? (uint8_t)(pkey & 0xF) : v->pkey;

    if (v->prot == new_prot && v->pkey == target_pkey) {
      curr = m_end;
      continue;
    }

    // Save attributes
    uint64_t flags = v->flags;
    int fd = v->fd;
    uint64_t offset = v->offset;
    uint64_t orig_file_size = v->file_size;
    void *vma_file_node = v->file_node;
    uint64_t original_start = v->start;
    /* Keep the Linux wrapper alive across the remove/re-add: a full-range
     * mprotect drops the last node reference inside vma_remove(), and the
     * re-added node must inherit the wrapper (upstream neither closes the
     * mapping nor loses its vm_ops when protections change). */
    void *vma_linux_vma = v->linux_vma;
    vma_file_ref(vma_file_node);
    vma_linux_get(vma_linux_vma);

    uint64_t rel = m_start - original_start;
    uint64_t m_len = m_end - m_start;
    uint64_t sub_file_size = (orig_file_size > rel) ? MIN(orig_file_size - rel, m_len) : 0;

    // Remove the overlapping part. vma_remove handles splitting the original
    // VMA.
    vma_remove(list, m_start, m_end);

    // Re-insert with new prot. The offset must be adjusted based on where
    // this segment started relative to the original VMA.
    vma_add(list, m_start, m_end, new_prot, flags, fd,
            offset + rel, vma_file_node, sub_file_size);
    struct vma *updated = vma_find(list, m_start);
    if (updated)
      updated->pkey = target_pkey;
    vma_file_unref(vma_file_node);
    vma_attach_linux(list, m_start, vma_linux_vma);
    if (vma_linux_vma) {
      extern void linuxkpi_vma_set_prot(void *, uint64_t) __attribute__((weak));
      if (linuxkpi_vma_set_prot)
        linuxkpi_vma_set_prot(vma_linux_vma, new_prot);
    }
    vma_linux_put(vma_linux_vma);

    curr = m_end;
  }
  return 0;
}

int vma_mprotect(struct vma_list *list, uint64_t start, uint64_t end,
                 uint64_t new_prot) {
  return vma_mprotect_pkey(list, start, end, new_prot, -1);
}

/* ── unmap_mapping_range() support ─────────────────────────────────────── */

static inline void *bridge_mapping(void *linux_vma) {
  extern void *linuxkpi_vma_mapping(void *) __attribute__((weak));
  return (linux_vma && linuxkpi_vma_mapping) ? linuxkpi_vma_mapping(linux_vma)
                                             : NULL;
}

static inline bool bridge_is_shared(void *linux_vma) {
  extern bool linuxkpi_vma_is_shared(void *) __attribute__((weak));
  return linux_vma && linuxkpi_vma_is_shared &&
         linuxkpi_vma_is_shared(linux_vma);
}

static int collect_mapping_recursive(struct vma *node, void *mapping,
                                     uint64_t file_begin, uint64_t file_end,
                                     bool even_cows, uint64_t from_start,
                                     uint64_t starts[], uint64_t ends[],
                                     int cap, int count) {
  if (!node || count >= cap)
    return count;

  count = collect_mapping_recursive(node->left, mapping, file_begin, file_end,
                                    even_cows, from_start, starts, ends, cap,
                                    count);
  if (count >= cap)
    return count;

  if (node->start > from_start && node->linux_vma &&
      bridge_mapping(node->linux_vma) == mapping &&
      (even_cows || bridge_is_shared(node->linux_vma))) {
    uint64_t vfile = node->offset;
    uint64_t vlen = node->end - node->start;
    uint64_t begin = file_begin > vfile ? file_begin : vfile;
    uint64_t vend = vfile + vlen;
    uint64_t end = file_end < vend ? file_end : vend;

    if (begin < end) {
      starts[count] = node->start + (begin - vfile);
      ends[count] = node->start + (end - vfile);
      count++;
    }
  }

  if (count >= cap)
    return count;
  return collect_mapping_recursive(node->right, mapping, file_begin, file_end,
                                   even_cows, from_start, starts, ends, cap,
                                   count);
}

int vma_collect_mapping(struct vma_list *list, void *mapping,
                        uint64_t file_begin, uint64_t file_end, bool even_cows,
                        uint64_t from_start, uint64_t starts[],
                        uint64_t ends[], int cap) {
  if (!list || !mapping || cap <= 0)
    return 0;
  return collect_mapping_recursive(list->root, mapping, file_begin, file_end,
                                   even_cows, from_start, starts, ends, cap, 0);
}

static struct vma *vma_find_recursive(struct vma *node, uint64_t addr) {
  if (!node)
    return NULL;
  if (addr >= node->start && addr < node->end)
    return node;
  if (addr < node->start)
    return vma_find_recursive(node->left, addr);
  return vma_find_recursive(node->right, addr);
}

struct vma *vma_find(struct vma_list *list, uint64_t addr) {
  if (__builtin_expect(!list, 0))
    return NULL;

  // Direct MRU Locality Cache: read-only fast path (zero stores on hit)
  for (int i = 0; i < VMA_CACHE_SIZE; i++) {
    struct vma *v = list->cache[i];
    if (v && addr >= v->start && addr < v->end)
      return v;
  }

  // Cache miss: walk interval AVL tree
  struct vma *res = vma_find_recursive(list->root, addr);
  if (res) {
    list->cache[3] = list->cache[2];
    list->cache[2] = list->cache[1];
    list->cache[1] = list->cache[0];
    list->cache[0] = res;
  }
  return res;
}

static struct vma *vma_find_overlap_recursive(struct vma *node, uint64_t start,
                                              uint64_t end) {
  if (!node)
    return NULL;

  if (node->left && node->left->max_end > start) {
    struct vma *left_res = vma_find_overlap_recursive(node->left, start, end);
    if (left_res)
      return left_res;
  }

  if (start < node->end && end > node->start)
    return node;

  if (start >= node->max_end)
    return NULL;

  return vma_find_overlap_recursive(node->right, start, end);
}

struct vma *vma_find_overlap(struct vma_list *list, uint64_t start,
                             uint64_t end) {
  if (!list)
    return NULL;
  return vma_find_overlap_recursive(list->root, start, end);
}

static struct vma *vma_find_growdown_recursive(struct vma *node, uint64_t cr2,
                                               uint64_t max_limit) {
  if (!node)
    return NULL;

  struct vma *res = vma_find_growdown_recursive(node->left, cr2, max_limit);
  if (res)
    return res;

  if ((node->flags & MAP_GROWSDOWN) && cr2 < node->start &&
      cr2 >= node->start - max_limit) {
    return node;
  }

  return vma_find_growdown_recursive(node->right, cr2, max_limit);
}

struct vma *vma_find_growdown(struct vma_list *list, uint64_t cr2,
                              uint64_t max_limit) {
  if (__builtin_expect(!list, 0))
    return NULL;

  for (int i = 0; i < VMA_CACHE_SIZE; i++) {
    struct vma *v = list->cache[i];
    if (v && (v->flags & MAP_GROWSDOWN) && cr2 < v->start &&
        cr2 >= v->start - max_limit) {
      return v;
    }
  }

  return vma_find_growdown_recursive(list->root, cr2, max_limit);
}

static void vma_snapshot_fill(struct vma_snapshot *dst, const struct vma *src) {
  if (!dst)
    return;
  if (!src) {
    dst->valid = false;
    return;
  }
  dst->start = src->start;
  dst->end = src->end;
  dst->prot = src->prot;
  dst->flags = src->flags;
  dst->offset = src->offset;
  dst->fd = src->fd;
  dst->valid = true;
}

static void vma_neighbors_recursive(struct vma *node, uint64_t addr,
                                    struct vma_snapshot *prev,
                                    struct vma_snapshot *hit,
                                    struct vma_snapshot *next) {
  if (!node)
    return;
  if (addr >= node->start && addr < node->end) {
    vma_snapshot_fill(hit, node);
    /* A containing node is neither prev nor next, but both subtrees may
     * still hold a closer neighbor on either side. */
    vma_neighbors_recursive(node->left, addr, prev, hit, next);
    vma_neighbors_recursive(node->right, addr, prev, hit, next);
    return;
  }
  if (addr < node->start) {
    if (!next->valid || node->start < next->start)
      vma_snapshot_fill(next, node);
    vma_neighbors_recursive(node->left, addr, prev, hit, next);
    return;
  }
  /* addr >= node->end */
  if (!prev->valid || node->start > prev->start)
    vma_snapshot_fill(prev, node);
  vma_neighbors_recursive(node->right, addr, prev, hit, next);
}

void vma_snapshot_neighbors(struct vma_list *list, uint64_t addr,
                            struct vma_snapshot *prev,
                            struct vma_snapshot *hit,
                            struct vma_snapshot *next) {
  if (prev)
    prev->valid = false;
  if (hit)
    hit->valid = false;
  if (next)
    next->valid = false;
  if (!list)
    return;
  vma_neighbors_recursive(list->root, addr, prev, hit, next);
}

static void vma_stacks_recursive(struct vma *node, struct vma_snapshot *out,
                                 int cap, int *total) {
  if (!node)
    return;
  vma_stacks_recursive(node->left, out, cap, total);
  if (node->flags & MAP_STACK) {
    if (*total < cap)
      vma_snapshot_fill(&out[*total], node);
    (*total)++;
  }
  vma_stacks_recursive(node->right, out, cap, total);
}

int vma_snapshot_stacks(struct vma_list *list, struct vma_snapshot *out,
                        int cap) {
  int total = 0;
  if (!list || !out || cap <= 0)
    return 0;
  /* In-order walk yields stacks sorted by address without allocation. */
  vma_stacks_recursive(list->root, out, cap, &total);
  return total;
}

static bool clone_recursive(struct vma_list *dst, struct vma *node) {
  if (!node)
    return true;
  if (vma_add(dst, node->start, node->end, node->prot,
              node->flags & ~MAP_LOCKED, node->fd,
              node->offset, node->file_node, node->file_size) != 0)
    return false;
  vma_attach_linux(dst, node->start, node->linux_vma);
  struct vma *cloned = vma_find(dst, node->start);
  if (cloned) {
    cloned->pkey = node->pkey;
    cloned->numa_policy = node->numa_policy;
    cloned->numa_nodemask = node->numa_nodemask;
    cloned->numa_preferred_node = node->numa_preferred_node;
  }
  return clone_recursive(dst, node->left) &&
         clone_recursive(dst, node->right);
}

bool vma_list_clone(struct vma_list *dst, struct vma_list *src) {
  if (!dst || !src)
    return false;
  vma_list_init(dst);
  if (clone_recursive(dst, src->root))
    return true;
  vma_list_destroy(dst);
  return false;
}

static void inorder_gather(struct vma *node, struct vma **array, int *index) {
  if (!node)
    return;
  inorder_gather(node->left, array, index);
  array[*index] = node;
  (*index)++;
  inorder_gather(node->right, array, index);
}

// Stack-local capacity for vma_find_gap and vma_merge_adjacent.
// Covers the vast majority of processes without any heap allocation.
// Falls back to kmalloc only when a process has more VMAs than this.
#define VMA_STACK_CAP 64

static uint64_t vma_find_gap_rec(struct vma *node, uint64_t length,
                                 uint64_t limit_addr, uint64_t *current) {
  if (!node)
    return 0;

  uint64_t cur = *current;
  if (cur >= limit_addr || length > limit_addr - cur)
    return 0;
  if (node->max_end <= cur || node->min_start >= limit_addr)
    return 0;

  /* If there is a valid gap strictly before this subtree's minimum start,
   * it is the leftmost possible fit. */
  if (node->min_start > cur && node->min_start - cur >= length)
    return cur;

  /* If no internal gap in this subtree can fit `length`, skip descending:
   * the subtree only advances `current` to max(current, node->max_end). */
  if (node->max_gap < length) {
    if (node->max_end > cur)
      *current = node->max_end;
    return 0;
  }

  uint64_t found = vma_find_gap_rec(node->left, length, limit_addr, current);
  if (found != 0)
    return found;

  cur = *current;
  if (cur >= limit_addr || length > limit_addr - cur)
    return 0;

  if (node->start > cur && node->start - cur >= length)
    return cur;

  if (node->end > cur)
    *current = node->end;

  return vma_find_gap_rec(node->right, length, limit_addr, current);
}

uint64_t vma_find_gap(struct vma_list *list, uint64_t length,
                      uint64_t base_addr, uint64_t limit_addr) {
  /* Every returned gap, including an interior gap, must fit the caller's
   * arena. A first-fit above limit used to mask exhaustion and prevent mmap
   * from trying its lower-address fallback. Subtraction avoids wraparound. */
  if (!length || base_addr >= limit_addr || length > limit_addr - base_addr)
    return 0;
  if (list->count == 0) {
    if (base_addr + length <= limit_addr)
      return base_addr;
    return 0;
  }

  uint64_t current = base_addr;
  uint64_t gap_start = vma_find_gap_rec(list->root, length, limit_addr, &current);
  if (gap_start != 0)
    return gap_start;

  if (current < limit_addr && length <= limit_addr - current)
    return current;

  return 0;
}

/* Reuse surviving nodes: rebuilding through vma_add() allocates every VMA
 * again under mm->lock on each merge, including unrelated file/device views.
 * A sorted array can restore AVL height/max_end in linear time, without
 * dropping those views' references or risking a partial rebuild on OOM. */
static struct vma *vma_build_balanced(struct vma **nodes, int first, int end) {
  if (first == end)
    return NULL;
  int middle = first + (end - first) / 2;
  struct vma *v = nodes[middle];
  v->left = vma_build_balanced(nodes, first, middle);
  v->right = vma_build_balanced(nodes, middle + 1, end);
  update_node(v);
  return v;
}

static inline bool vma_can_merge(const struct vma *prev, const struct vma *cur) {
  return prev->end == cur->start &&
         prev->prot == cur->prot && prev->flags == cur->flags &&
         prev->pkey == cur->pkey &&
         prev->numa_policy == cur->numa_policy &&
         prev->numa_nodemask == cur->numa_nodemask &&
         prev->numa_preferred_node == cur->numa_preferred_node &&
         !prev->file_node && !cur->file_node &&
         prev->linux_vma == cur->linux_vma &&
         !((prev->flags | cur->flags) & (MAP_GROWSDOWN | MAP_SYSV_SHM));
}

static struct vma *vma_find_lt(struct vma *root, uint64_t key) {
  struct vma *prev = NULL;
  struct vma *n = root;
  while (n) {
    if (n->start < key) {
      prev = n;
      n = n->right;
    } else {
      n = n->left;
    }
  }
  return prev;
}

static struct vma *vma_next(struct vma *root, uint64_t key) {
  struct vma *succ = NULL;
  struct vma *n = root;
  while (n) {
    if (n->start > key) {
      succ = n;
      n = n->left;
    } else {
      n = n->right;
    }
  }
  return succ;
}

static struct vma *vma_find_exact(struct vma *root, uint64_t key) {
  struct vma *n = root;
  while (n) {
    if (key < n->start)
      n = n->left;
    else if (key > n->start)
      n = n->right;
    else
      return n;
  }
  return NULL;
}

static void vma_recompute_path(struct vma *node, uint64_t start) {
  if (!node)
    return;
  if (start < node->start)
    vma_recompute_path(node->left, start);
  else if (start > node->start)
    vma_recompute_path(node->right, start);
  update_node(node);
}

void vma_merge_range(struct vma_list *list, uint64_t start, uint64_t end) {
  if (!list || list->count < 2 || start >= end || !list->root)
    return;

  struct vma *prev = vma_find_lt(list->root, start);
  if (!prev)
    prev = min_value_node(list->root);

  while (prev) {
    if (prev->start > end)
      break;
    struct vma *cur = vma_next(list->root, prev->start);
    if (!cur)
      break;
    if (vma_can_merge(prev, cur)) {
      vma_cache_flush(list);
      uint64_t prev_start = prev->start;
      uint64_t cur_start = cur->start;
      uint64_t cur_end = cur->end;
      bool deleted = false;
      list->root = delete_node(list->root, cur_start, &deleted);
      if (deleted)
        list->count--;
      prev = vma_find_exact(list->root, prev_start);
      if (!prev)
        break;
      prev->end = cur_end;
      vma_recompute_path(list->root, prev_start);
    } else {
      if (cur->start > end)
        break;
      prev = cur;
    }
  }
}

void vma_merge_adjacent(struct vma_list *list) {
  if (list->count < 2)
    return;

  struct vma *stack_arr[VMA_STACK_CAP];
  struct vma **arr = stack_arr;
  if (list->count > VMA_STACK_CAP) {
    arr = kmalloc(sizeof(*arr) * list->count);
    if (!arr)
      return; /* No mutation has happened. */
  }
  int count = 0;
  inorder_gather(list->root, arr, &count);

  /* Clear cached node pointers before any redundant nodes are released. */
  vma_cache_flush(list);
  int kept = 1;
  for (int i = 1; i < count; i++) {
    struct vma *prev = arr[kept - 1];
    struct vma *cur = arr[i];
    if (vma_can_merge(prev, cur)) {
      prev->end = cur->end;
      vma_drop_linux_ref(cur);
      vma_node_free(cur);
    } else {
      arr[kept++] = cur;
    }
  }
  if (kept != count) {
    list->root = vma_build_balanced(arr, 0, kept);
    list->count = kept;
  }
  if (arr != stack_arr)
    kfree(arr);
}

static void vma_dump_recursive(struct vma *node) {
  if (!node)
    return;
  // Inorder traversal to print in address order
  vma_dump_recursive(node->left);

  kprintf("%s", ("  "));
  kprintf("0x%016llX", (unsigned long long)(node->start));
  kprintf("%s", (" - "));
  kprintf("0x%016llX", (unsigned long long)(node->end));
  kprintf("%s", (" "));

  // Permissions
  kprintf("%s", ((node->prot & 0x1) ? "r" : "-"));
  kprintf("%s", ((node->prot & 0x2) ? "w" : "-"));
  kprintf("%s", ((node->prot & 0x4) ? "x" : "-"));
  kprintf("%s", (" "));

  // Flags
  if (node->flags & MAP_SHARED)
    kprintf("%s", ("shared "));
  if (node->flags & MAP_PRIVATE)
    kprintf("%s", ("private "));
  if (node->flags & MAP_ANONYMOUS)
    kprintf("%s", ("anon "));
  if (node->flags & MAP_GROWSDOWN)
    kprintf("%s", ("stack "));

  if (node->fd != -1) {
    kprintf("%s", ("fd="));
    kprintf("%llu", (unsigned long long)((uint64_t)node->fd));
    kprintf("%s", (" off="));
    kprintf("0x%016llX", (unsigned long long)(node->offset));
  }

  kprintf("%s", ("\n"));

  vma_dump_recursive(node->right);
}

void vma_dump(struct vma_list *list) {
  if (!list || !list->root) {
    kprintf("%s", ("  (none)\n"));
    return;
  }
  vma_dump_recursive(list->root);
}

/* Total bytes described by the tree, for /proc/<pid>/{status,statm}.
 *
 * This replaces the old snapshot maths, which derived "virtual size" from the
 * mmap bump pointer as (0x800000000000 - mmap_next_addr).  mmap grows
 * *upward* from MMAP_REGION_BASE, so that expression measures the arena still
 * left over rather than what is mapped - it shrank as a process allocated
 * more, and every process started out claiming a terabyte of RAM.  Summing the
 * VMAs is exact, needs no allocation, and only walks a balanced tree that a
 * process with hundreds of mappings keeps a dozen levels deep. */
static uint64_t vma_total_bytes_recursive(struct vma *node) {
  if (!node)
    return 0;
  return (node->end - node->start) + vma_total_bytes_recursive(node->left) +
         vma_total_bytes_recursive(node->right);
}

uint64_t vma_total_bytes(struct vma_list *list) {
  if (!list)
    return 0;
  return vma_total_bytes_recursive(list->root);
}
