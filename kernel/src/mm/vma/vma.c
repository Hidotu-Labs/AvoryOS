#include "vma_internal.h"
/* VMA mutations are on mmap/munmap and fault-adjacent hot paths.  Keep the
 * timing probes opt-in: tsc_probe_record() serializes samples through a global
 * spinlock, which creates cross-CPU contention precisely while profiling a
 * mapping-heavy workload.  Define ASCENT_PROFILE_VMA to collect these probes
 * in a diagnostic build. */
#if defined(ASCENT_PROFILE_VMA)
#define TSC_PROBES_ENABLE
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

static inline void vma_shm_unref(const struct vma *v) {
  extern void shm_vma_close(uint32_t) __attribute__((weak));
  if ((v->flags & MAP_SYSV_SHM) && shm_vma_close)
    shm_vma_close((uint32_t)(v->offset >> 32));
}
#define MIN(a, b) ((a) < (b) ? (a) : (b))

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

static struct vma *rebalance(struct vma *n) {
  update_node(n);
  int balance = get_balance(n);
  if (balance > 1) {
    if (get_balance(n->left) < 0)
      n->left = left_rotate(n->left);
    return right_rotate(n);
  }
  if (balance < -1) {
    if (get_balance(n->right) > 0)
      n->right = right_rotate(n->right);
    return left_rotate(n);
  }
  return n;
}

/* Find the link that holds the node starting at `start`, or the empty link
 * where it belongs.  slots[] receives the links to the nodes above it. */
struct vma **find_slot(struct vma_list *list, uint64_t start,
                              struct vma **slots[], int *depth) {
  struct vma **slot = &list->root;
  int d = 0;
  while (*slot && (*slot)->start != start) {
    slots[d++] = slot;
    slot = start < (*slot)->start ? &(*slot)->left : &(*slot)->right;
  }
  *depth = d;
  return slot;
}

/* Find the empty link for the range [start, end), or NULL if it is not free.
 * A mapping that overlaps it is always on the path: next to any other node, the
 * whole range lies on one side. */
static struct vma **find_free_slot(struct vma_list *list, uint64_t start,
                                   uint64_t end, struct vma **slots[],
                                   int *depth) {
  struct vma **slot = &list->root;
  int d = 0;
  for (struct vma *n; (n = *slot) != NULL;) {
    slots[d++] = slot;
    if (end <= n->start)
      slot = &n->left;
    else if (start >= n->end)
      slot = &n->right;
    else
      return NULL;
  }
  *depth = d;
  return slot;
}

/* Update the nodes in slots[], deepest first.  A parent only depends on these
 * four fields of its child, so once they come out unchanged all is up to date
 * above.  A node whose own range changed must be reached before that: it is
 * either the deepest one, or min_start changes on every level below it. */
void fix_path(struct vma **slots[], int depth) {
  while (depth > 0) {
    struct vma **slot = slots[--depth];
    struct vma *n = *slot;
    int height = n->height;
    uint64_t min_start = n->min_start;
    uint64_t max_end = n->max_end;
    uint64_t max_gap = n->max_gap;

    n = rebalance(n);
    *slot = n;
    if (n->height == height && n->min_start == min_start &&
        n->max_end == max_end && n->max_gap == max_gap)
      return;
  }
}

/* The caller has checked that nothing overlaps `new_node`. */
static void insert_node(struct vma_list *list, struct vma *new_node) {
  struct vma **slots[VMA_MAX_DEPTH];
  int depth;
  *find_slot(list, new_node->start, slots, &depth) = new_node;
  list->count++;
  fix_path(slots, depth);
}

/* Take `v` out of the tree and the lookup cache.  All other nodes stay valid.
 * The caller owns `v` and its references afterwards. */
static void unlink_node(struct vma_list *list, struct vma *v) {
  struct vma **slots[VMA_MAX_DEPTH];
  int depth;
  struct vma **slot = find_slot(list, v->start, slots, &depth);

  if (v->left && v->right) {
    int at = depth;
    slots[depth++] = slot;
    struct vma **next = &v->right;
    while ((*next)->left) {
      slots[depth++] = next;
      next = &(*next)->left;
    }

    /* The successor takes the place of `v`, with the metadata the parent has
     * seen there, so that fix_path() notices any change. */
    struct vma *succ = *next;
    *next = succ->right;
    succ->left = v->left;
    succ->right = v->right;
    succ->height = v->height;
    succ->min_start = v->min_start;
    succ->max_end = v->max_end;
    succ->max_gap = v->max_gap;
    *slot = succ;
    if (depth > at + 1)
      slots[at + 1] = &succ->right; /* was &v->right */
  } else {
    *slot = v->left ? v->left : v->right;
  }

  list->count--;
  fix_path(slots, depth);
  vma_cache_forget(list, v);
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
  vma_shm_unref(node);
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

  struct vma **slots[VMA_MAX_DEPTH];
  int depth;
  struct vma **slot = find_free_slot(list, start, end, slots, &depth);
  if (!slot) {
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

  *slot = new_node;
  list->count++;
  fix_path(slots, depth);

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

/* Call after each change to the range of the node starting at `start`. */
static void vma_recompute_path(struct vma_list *list, uint64_t start) {
  struct vma **slots[VMA_MAX_DEPTH];
  int depth;
  struct vma **slot = find_slot(list, start, slots, &depth);
  slots[depth++] = slot;
  fix_path(slots, depth);
}

/* Move one boundary of `v` inwards.  Its place in the order does not change,
 * but the caller must recompute the path to it. */
static void vma_trim_head(struct vma *v, uint64_t new_start) {
  uint64_t rel = new_start - v->start;
  uint64_t rest = v->file_size > rel ? v->file_size - rel : 0;

  v->start = new_start;
  v->offset += rel;
  v->file_size = MIN(rest, v->end - new_start);
}

static void vma_trim_tail(struct vma *v, uint64_t new_end) {
  v->end = new_end;
  v->file_size = MIN(v->file_size, new_end - v->start);
}

/* Split `v` at `at`, strictly inside it.  `v` keeps the lower part; returns the
 * upper part, or NULL without any change when out of memory. */
static struct vma *vma_split(struct vma_list *list, struct vma *v,
                             uint64_t at) {
  struct vma *tail = vma_node_alloc();
  if (!tail)
    return NULL;

  *tail = *v;
  tail->left = NULL;
  tail->right = NULL;
  vma_trim_head(tail, at);
  update_node(tail);
  vma_file_ref(tail->file_node);
  vma_linux_ref(tail->linux_vma);
  vma_shm_ref(tail);

  /* `tail` directly follows `v`, so its insertion path includes `v` and
   * recomputes it too. */
  vma_trim_tail(v, at);
  insert_node(list, tail);
  return tail;
}

bool vma_remove_collect(struct vma_list *list, uint64_t start, uint64_t end,
                        struct vma_drop_list *drops) {
  TSC_BEGIN(vma_remove);
  if (drops)
    drops->more = false;
  bool overall_removed = false;
  struct vma *next;

  for (struct vma *v = vma_find_overlap(list, start, end); v && v->start < end;
       v = next) {
    if (drops && (v->file_node || v->linux_vma) &&
        drops->count >= VMA_DROP_BATCH) {
      drops->more = true;
      break;
    }
    overall_removed = true;
    /* Look it up while `v` is still in the tree; it stays valid after that. */
    next = v->end < end ? vma_next(list, v) : NULL;

    if (v->start < start) {
      /* Out of memory loses the part above `end`: the caller still needs the
       * requested range gone. */
      if (v->end > end)
        vma_split(list, v, end);
      vma_trim_tail(v, start);
      vma_recompute_path(list, v->start);
      continue;
    }
    if (v->end > end) {
      vma_trim_head(v, end);
      vma_recompute_path(list, v->start);
      break;
    }

    /* The last put can call into a file system or driver, so it must see a
     * consistent tree. */
    unlink_node(list, v);
    if (drops && (v->file_node || v->linux_vma)) {
      drops->entries[drops->count++] = (struct vma_drop_entry){
          .file_node = v->file_node,
          .linux_vma = v->linux_vma,
      };
    } else {
      vma_drop_file_ref(v);
      vma_drop_linux_ref(v);
    }
    vma_shm_unref(v);
    vma_node_free(v);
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

    uint8_t target_pkey = (pkey >= 0) ? (uint8_t)(pkey & 0xF) : v->pkey;

    if (v->prot == new_prot && v->pkey == target_pkey) {
      curr = v->end;
      continue;
    }

    /* Out of memory leaves the rest of the range mapped as it was. */
    if (v->start < curr) {
      v = vma_split(list, v, curr);
      if (!v)
        return -1;
    }
    if (v->end > end && !vma_split(list, v, end))
      return -1;

    v->prot = new_prot;
    v->pkey = target_pkey;
    if (v->linux_vma) {
      extern void linuxkpi_vma_set_prot(void *, uint64_t) __attribute__((weak));
      if (linuxkpi_vma_set_prot)
        linuxkpi_vma_set_prot(v->linux_vma, new_prot);
    }
    curr = v->end;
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
