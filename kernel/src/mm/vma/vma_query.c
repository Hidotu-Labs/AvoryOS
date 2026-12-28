#include "vma_internal.h"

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
  struct vma *above;
  struct vma *res = vma_neighbors(list->root, addr, &above);
  if (!res || addr >= res->end)
    return NULL;
  list->cache[3] = list->cache[2];
  list->cache[2] = list->cache[1];
  list->cache[1] = list->cache[0];
  list->cache[0] = res;
  return res;
}

struct vma *vma_find_overlap(struct vma_list *list, uint64_t start,
                             uint64_t end) {
  if (!list)
    return NULL;
  /* Mappings never overlap each other, so they are sorted by end as well: only
   * the first one ending after `start` can overlap.  Descending into every
   * subtree that ends after `start` visited most of the tree when the range
   * was free, which is what every mmap() asks. */
  struct vma *first = NULL;
  for (struct vma *n = list->root; n;) {
    if (n->end > start) {
      first = n;
      n = n->left;
    } else {
      n = n->right;
    }
  }
  return first && first->start < end ? first : NULL;
}

static struct vma *vma_find_growdown_recursive(struct vma *node, uint64_t cr2,
                                               uint64_t max_limit) {
  if (!node)
    return NULL;

  /* Only mappings starting above cr2 qualify, so the left side cannot help
   * once this one starts at or below it. */
  if (node->start > cr2) {
    struct vma *res = vma_find_growdown_recursive(node->left, cr2, max_limit);
    if (res)
      return res;
    if (node->start - cr2 > max_limit)
      return NULL;
  }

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

/* Same shape, so height and gap metadata stay valid and nothing needs a search
 * or a rebalance.  On failure the partial tree can be destroyed: every node in
 * it holds its references and has valid or empty links. */
static bool clone_recursive(struct vma **link, const struct vma *node) {
  if (!node)
    return true;
  struct vma *copy = vma_node_alloc();
  if (!copy)
    return false;

  *copy = *node;
  copy->left = NULL;
  copy->right = NULL;
  copy->flags &= ~MAP_LOCKED;
  vma_file_ref(copy->file_node);
  vma_linux_ref(copy->linux_vma);
  vma_shm_ref(copy);
  *link = copy;
  return clone_recursive(&copy->left, node->left) &&
         clone_recursive(&copy->right, node->right);
}

bool vma_list_clone(struct vma_list *dst, struct vma_list *src) {
  if (!dst || !src)
    return false;
  vma_list_init(dst);
  if (clone_recursive(&dst->root, src->root)) {
    dst->count = src->count;
    return true;
  }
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

/* Join `prev` with `cur`, the mapping right after it, and return the node that
 * is left.  Of two neighbours one is always below the other and has a free link
 * on the side facing it.  Dropping that one needs a single walk: it was the
 * first or last node of every subtree in between, so fix_path() cannot stop
 * before it reaches the node that grows. */
static struct vma *vma_join(struct vma_list *list, struct vma *prev,
                            struct vma *cur) {
  struct vma **slots[VMA_MAX_DEPTH];
  int depth;
  struct vma *keep = prev->height > cur->height ? prev : cur;
  struct vma *gone = keep == prev ? cur : prev;

  struct vma **slot = find_slot(list, gone->start, slots, &depth);
  *slot = gone->left ? gone->left : gone->right;
  if (keep == prev) {
    prev->end = cur->end;
  } else {
    cur->start = prev->start;
    cur->offset = prev->offset;
    cur->file_size = prev->file_size;
    cur->fd = prev->fd;
  }
  list->count--;
  fix_path(slots, depth);

  vma_cache_forget(list, gone);
  vma_drop_linux_ref(gone);
  vma_node_free(gone);
  return keep;
}

void vma_merge_range(struct vma_list *list, uint64_t start, uint64_t end) {
  if (!list || list->count < 2 || start >= end || !list->root)
    return;

  struct vma *cur;
  struct vma *prev =
      start ? vma_neighbors(list->root, start - 1, &cur) : NULL;
  if (!prev) {
    prev = min_value_node(list->root);
    cur = vma_next(list, prev);
  }

  while (cur && prev->start <= end) {
    if (vma_can_merge(prev, cur)) {
      prev = vma_join(list, prev, cur);
    } else {
      if (cur->start > end)
        break;
      prev = cur;
    }
    cur = vma_next(list, prev);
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
