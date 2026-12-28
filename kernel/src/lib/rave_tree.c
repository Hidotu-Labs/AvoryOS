#include "rave_tree_internal.h"

static size_t rave_node_sizeof(enum rave_node_kind kind) {
  switch (kind) {
  case RAVE_NODE_4:
    return sizeof(struct rave_node4);
  case RAVE_NODE_16:
    return sizeof(struct rave_node16);
  default:
    return sizeof(struct rave_node64);
  }
}

static const struct rave_allocator rave_default_allocator = {
    .alloc = rave_default_alloc,
    .free = rave_default_free,
    .context = NULL,
};

/* Matches AvoryOS kmalloc slab classes: 64B, 256B, 576B. */
static const struct rave_cost_policy rave_default_cost_policy = {
    .charge_4 = 64u,
    .charge_16 = 256u,
    .charge_64 = 576u,
    .split_min_saving_pct = 25u,
    .merge_below_saving_pct = 15u,
    .max_extra_hops = 1u,
    .cooldown_writes = 8u,
};

struct rave_node *rave_node_alloc(struct rave_tree *tree,
                                         enum rave_node_kind kind,
                                         uint8_t shift, uint8_t slot_base) {
  size_t sz = rave_node_sizeof(kind);
  struct rave_node *node =
      (struct rave_node *)tree->allocator->alloc(sz, tree->allocator->context);
  if (!node)
    return NULL;
  memset(node, 0, sz);
  node->shift = shift;
  node->slot_base = slot_base;
  node->mask = (kind == RAVE_NODE_4)    ? 0x03u
               : (kind == RAVE_NODE_16) ? 0x0Fu
                                        : 0x3Fu;
  node->kind = (uint8_t)kind;
  node->cooldown = tree->policy->cooldown_writes;
  return node;
}

/* ── Policy & Init ─────────────────────────────────────────────────────── */

void rave_default_policy(struct rave_cost_policy *policy) {
  if (!policy)
    return;
  /* Matches AvoryOS kmalloc slab classes: 64B, 256B, 576B. */
  policy->charge_4 = 64u;
  policy->charge_16 = 256u;
  policy->charge_64 = 576u;
  policy->split_min_saving_pct = 25u;
  policy->merge_below_saving_pct = 15u;
  policy->max_extra_hops = 1u;
  policy->cooldown_writes = 8u;
}

void rave_init_ex(struct rave_tree *tree,
                  const struct rave_allocator *allocator, enum rave_mode mode,
                  const struct rave_cost_policy *policy) {
  if (!tree)
    return;
  memset(tree, 0, sizeof(*tree));
  spinlock_init(&tree->lock);
  if (allocator && allocator->alloc && allocator->free)
    tree->allocator = allocator;
  else
    tree->allocator = &rave_default_allocator;
  tree->mode = (uint8_t)mode;
  if (policy)
    tree->policy = policy;
  else
    tree->policy = &rave_default_cost_policy;
}

void rave_init(struct rave_tree *tree) {
  rave_init_ex(tree, NULL, RAVE_MODE_ADR, NULL);
}

void rave_set_deferred_free(struct rave_tree *tree,
                            void (*free_fn)(void *node, void *context),
                            void *context) {
  if (!tree)
    return;
  tree->deferred_free = free_fn;
  tree->deferred_free_context = context;
}

/* ── Direct-Index Lookup Path ───────────────────────────────────────────── */

static void *rave_lookup_locked(const struct rave_tree *tree, uint64_t key) {
  if (__builtin_expect(tree->inline_active != 0, 0))
    return (key == tree->inline_key) ? tree->inline_val : NULL;
  const void *raw = tree->root;
  if (!raw || ((key ^ tree->root_prefix) & tree->root_prefix_mask) != 0)
    return NULL;
  uint8_t shift = tree->root_shift;
  for (;;) {
    if (__builtin_expect(((uintptr_t)raw & RAVE_NARROW_TAG) == 0u, 1)) {
      const struct rave_node *node = (const struct rave_node *)raw;
      unsigned slot = (unsigned)((key >> shift) & 0x3Fu);
      void *entry = node->slots[slot];
      if (shift == 0)
        return entry;
      if (!entry)
        return NULL;
      if (rave_is_leaf_ptr(entry)) {
        const struct rave_leaf *lf = rave_untag_leaf(entry);
        return (lf->key == key) ? lf->value : NULL;
      }
      raw = entry;
      shift = (uint8_t)(shift - 6u);
    } else {
      const struct rave_node *node = rave_untag_node(raw);
      unsigned slot =
          ((unsigned)((key >> shift) & 0x3Fu) - (unsigned)node->slot_base);
      if (slot > node->mask)
        return NULL;
      void *entry = node->slots[slot];
      if (shift == 0)
        return entry;
      if (!entry)
        return NULL;
      if (rave_is_leaf_ptr(entry)) {
        const struct rave_leaf *lf = rave_untag_leaf(entry);
        return (lf->key == key) ? lf->value : NULL;
      }
      raw = entry;
      shift = (uint8_t)(shift - 6u);
    }
  }
}

void *rave_lookup_exclusive(const struct rave_tree *tree, uint64_t key) {
  return tree ? rave_lookup_locked(tree, key) : NULL;
}

void *rave_lookup(const struct rave_tree *tree, uint64_t key) {
  if (!tree)
    return NULL;
  struct rave_tree *mutable = (struct rave_tree *)tree;
  spinlock_acquire(&mutable->lock);
  void *val = rave_lookup_locked(tree, key);
  spinlock_release(&mutable->lock);
  return val;
}

void *rave_lookup_lockless(const struct rave_tree *tree, uint64_t key,
                           bool *stable) {
  *stable = false;
  if (!tree)
    return NULL;

  uint32_t s1 = __atomic_load_n(&tree->seq, __ATOMIC_ACQUIRE);
  if (__builtin_expect((s1 & 1u) != 0u, 0))
    return NULL;

  void *value = NULL;
  uint8_t inline_active =
      __atomic_load_n(&tree->inline_active, __ATOMIC_RELAXED);
  if (__builtin_expect(inline_active != 0, 0)) {
    uint64_t ik = __atomic_load_n(&tree->inline_key, __ATOMIC_RELAXED);
    void *iv = __atomic_load_n(&tree->inline_val, __ATOMIC_RELAXED);
    if (key == ik)
      value = iv;
  } else {
    const void *raw = __atomic_load_n(&tree->root, __ATOMIC_ACQUIRE);
    uint64_t r_prefix = __atomic_load_n(&tree->root_prefix, __ATOMIC_RELAXED);
    uint64_t r_mask =
        __atomic_load_n(&tree->root_prefix_mask, __ATOMIC_RELAXED);
    uint8_t shift = __atomic_load_n(&tree->root_shift, __ATOMIC_RELAXED);

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__builtin_expect(s1 != __atomic_load_n(&tree->seq, __ATOMIC_RELAXED), 0))
      return NULL;

    if (__builtin_expect(raw != NULL && ((key ^ r_prefix) & r_mask) == 0, 1)) {
      for (;;) {
        uintptr_t tag = (uintptr_t)raw & 7u;
        if (__builtin_expect(tag == 0u, 1)) {
          const struct rave_node *node = (const struct rave_node *)raw;
          if (__builtin_expect(!rave_ptr_is_node_aligned(node), 0))
            return NULL;
          size_t slot = (size_t)((key >> shift) & 0x3Fu);
          void *entry = __atomic_load_n(&node->slots[slot], __ATOMIC_ACQUIRE);
          if (shift == 0) {
            value = entry;
            break;
          }
          if (!entry)
            break;
          raw = entry;
          shift = (uint8_t)(shift - 6u);
        } else if (tag == RAVE_NARROW_TAG) {
          const struct rave_node *node = rave_untag_node(raw);
          if (__builtin_expect(!rave_ptr_is_node_aligned(node), 0))
            return NULL;
          size_t slot = (size_t)((unsigned)((key >> shift) & 0x3Fu) -
                                 (unsigned)node->slot_base);
          if (slot > node->mask)
            break;
          void *entry = __atomic_load_n(&node->slots[slot], __ATOMIC_ACQUIRE);
          if (shift == 0) {
            value = entry;
            break;
          }
          if (!entry)
            break;
          raw = entry;
          shift = (uint8_t)(shift - 6u);
        } else if (tag == RAVE_LEAF_TAG) {
          const struct rave_leaf *lf = rave_untag_leaf(raw);
          if (__builtin_expect(!rave_ptr_is_node_aligned(lf), 0))
            return NULL;
          if (__atomic_load_n(&lf->key, __ATOMIC_RELAXED) == key)
            value = __atomic_load_n(&lf->value, __ATOMIC_RELAXED);
          break;
        } else {
          return NULL;
        }
      }
    }
  }

  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  if (__builtin_expect(s1 != __atomic_load_n(&tree->seq, __ATOMIC_RELAXED), 0))
    return NULL;
  *stable = true;
  return value;
}

uint32_t rave_lookup_contig_lockless(const struct rave_tree *tree,
                                     uint64_t start_key, void **out,
                                     uint32_t max_count, bool *stable) {
  *stable = false;
  if (!tree || !out || max_count == 0)
    return 0;

  uint32_t s1 = __atomic_load_n(&tree->seq, __ATOMIC_ACQUIRE);
  if (__builtin_expect((s1 & 1u) != 0u, 0))
    return 0;

  uint32_t count = 0;
  uint8_t inline_active =
      __atomic_load_n(&tree->inline_active, __ATOMIC_RELAXED);
  if (__builtin_expect(inline_active != 0, 0)) {
    uint64_t ik = __atomic_load_n(&tree->inline_key, __ATOMIC_RELAXED);
    void *iv = __atomic_load_n(&tree->inline_val, __ATOMIC_RELAXED);
    if (start_key == ik && iv != NULL) {
      out[0] = iv;
      count = 1;
    }
  } else {
    const void *raw = __atomic_load_n(&tree->root, __ATOMIC_ACQUIRE);
    uint64_t r_prefix = __atomic_load_n(&tree->root_prefix, __ATOMIC_RELAXED);
    uint64_t r_mask =
        __atomic_load_n(&tree->root_prefix_mask, __ATOMIC_RELAXED);
    uint8_t shift = __atomic_load_n(&tree->root_shift, __ATOMIC_RELAXED);

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__builtin_expect(s1 != __atomic_load_n(&tree->seq, __ATOMIC_RELAXED), 0))
      return 0;

    if (__builtin_expect(raw != NULL && ((start_key ^ r_prefix) & r_mask) == 0, 1)) {
      for (;;) {
        uintptr_t tag = (uintptr_t)raw & 7u;
        if (__builtin_expect(tag == 0u, 1)) {
          const struct rave_node *node = (const struct rave_node *)raw;
          if (__builtin_expect(!rave_ptr_is_node_aligned(node), 0))
            return 0;
          size_t slot = (size_t)((start_key >> shift) & 0x3Fu);
          if (shift == 0) {
            for (uint32_t i = 0; i < max_count && slot + i < 64u; i++) {
              void *entry =
                  __atomic_load_n(&node->slots[slot + i], __ATOMIC_ACQUIRE);
              if (!entry)
                break;
              out[count++] = entry;
            }
            break;
          }
          void *entry = __atomic_load_n(&node->slots[slot], __ATOMIC_ACQUIRE);
          if (!entry)
            break;
          raw = entry;
          shift = (uint8_t)(shift - 6u);
        } else if (tag == RAVE_NARROW_TAG) {
          const struct rave_node *node = rave_untag_node(raw);
          if (__builtin_expect(!rave_ptr_is_node_aligned(node), 0))
            return 0;
          unsigned raw_slot = (unsigned)((start_key >> shift) & 0x3Fu);
          unsigned base = (unsigned)node->slot_base;
          uint8_t mask = node->mask;
          if (raw_slot < base)
            break;
          size_t slot = (size_t)(raw_slot - base);
          if (slot > mask)
            break;
          if (shift == 0) {
            size_t avail = (size_t)mask + 1u - slot;
            uint32_t limit =
                max_count < avail ? max_count : (uint32_t)avail;
            for (uint32_t i = 0; i < limit; i++) {
              void *entry =
                  __atomic_load_n(&node->slots[slot + i], __ATOMIC_ACQUIRE);
              if (!entry)
                break;
              out[count++] = entry;
            }
            break;
          }
          void *entry = __atomic_load_n(&node->slots[slot], __ATOMIC_ACQUIRE);
          if (!entry)
            break;
          raw = entry;
          shift = (uint8_t)(shift - 6u);
        } else if (tag == RAVE_LEAF_TAG) {
          const struct rave_leaf *lf = rave_untag_leaf(raw);
          if (__builtin_expect(!rave_ptr_is_node_aligned(lf), 0))
            return 0;
          if (__atomic_load_n(&lf->key, __ATOMIC_RELAXED) == start_key) {
            void *v = __atomic_load_n(&lf->value, __ATOMIC_RELAXED);
            if (v) {
              out[0] = v;
              count = 1;
            }
          }
          break;
        } else {
          return 0;
        }
      }
    }
  }

  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  if (__builtin_expect(s1 != __atomic_load_n(&tree->seq, __ATOMIC_RELAXED), 0))
    return 0;
  *stable = true;
  return count;
}
