#include "rave_tree_internal.h"

static inline void rave_node_clear_occ(struct rave_node *node, unsigned slot) {
  if (node->kind == RAVE_NODE_4)
    node->flags &= (uint8_t)~(1u << slot);
  else if (node->kind == RAVE_NODE_16)
    ((struct rave_node16 *)node)->occ &= (uint16_t)~(1u << slot);
  else
    ((struct rave_node64 *)node)->occ &= ~(1ULL << slot);
}

/* ── Erase & Shrink ────────────────────────────────────────────────────── */

static __attribute__((noinline)) void
rave_collapse_to_inline(struct rave_tree *tree) {
  void *path[RAVE_MAX_DEPTH];
  bool is_leaf[RAVE_MAX_DEPTH];
  unsigned depth = 0;
  struct rave_node *node = rave_untag_node(tree->root);
  uint64_t key = tree->root_prefix;
  void *val = NULL;

  while (node) {
    path[depth] = node;
    is_leaf[depth] = false;
    depth++;
    uint64_t occ = rave_node_get_occ(node);
    unsigned found_slot = (unsigned)__builtin_ctzll(occ);
    void *found_entry = node->slots[found_slot];
    if (rave_is_leaf_ptr(found_entry) && node->shift > 0) {
      struct rave_leaf *lf = rave_untag_leaf(found_entry);
      key = lf->key;
      val = lf->value;
      path[depth] = lf;
      is_leaf[depth] = true;
      depth++;
      break;
    }
    key |= ((uint64_t)((unsigned)node->slot_base + found_slot) << node->shift);
    if (node->shift == 0) {
      val = found_entry;
      break;
    }
    node = rave_untag_node(found_entry);
  }

  __atomic_store_n(&tree->inline_key, key, __ATOMIC_RELAXED);
  __atomic_store_n(&tree->inline_val, val, __ATOMIC_RELAXED);
  __atomic_store_n(&tree->inline_active, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&tree->root, NULL, __ATOMIC_RELEASE);
  __atomic_store_n(&tree->root_shift, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
  __atomic_store_n(&tree->root_prefix_mask, 0ULL, __ATOMIC_RELAXED);

  for (unsigned i = 0; i < depth; i++) {
    if (is_leaf[i]) {
      rave_leaf_account_sub(tree);
      rave_node_free_raw(tree, path[i]);
    } else {
      rave_node_account_sub(tree, (const struct rave_node *)path[i]);
      rave_node_free_raw(tree, path[i]);
    }
  }
  RAVE_STAT_INC(tree, root_shrinks);
}

static __attribute__((noinline)) void
rave_shrink_root_windows(struct rave_tree *tree) {
  while (tree->root) {
    struct rave_node *n0 = rave_untag_node(tree->root);
    if (n0->count != 1 || n0->shift == 0)
      break;
    uint64_t occ = rave_node_get_occ(n0);
    unsigned rel = (unsigned)__builtin_ctzll(occ);
    unsigned abs_s = (unsigned)n0->slot_base + rel;
    if (tree->mode != RAVE_MODE_ADR && abs_s != 0)
      break;
    void *child = n0->slots[rel];
    if (!child || rave_is_leaf_ptr(child))
      break;

    uint64_t new_prefix = tree->root_prefix | ((uint64_t)abs_s << n0->shift);
    uint8_t new_bits = n0->shift;
    uint64_t new_mask = rave_prefix_mask_for_bits(new_bits);

    __atomic_store_n(&tree->root_shift, rave_shift_for_bits(new_bits),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_prefix, new_prefix, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_prefix_mask, new_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root, child, __ATOMIC_RELEASE);
    rave_node_account_sub(tree, n0);
    rave_node_free_raw(tree, n0);
    RAVE_STAT_INC(tree, root_shrinks);
  }
}

static __attribute__((noinline)) struct rave_node *
rave_try_demote_64(struct rave_tree *tree, struct rave_node *n64) {
  uint64_t occ = ((const struct rave_node64 *)n64)->occ;
  if (!occ || n64->count < 2 || n64->count > 4)
    return NULL;
  unsigned lo = (unsigned)__builtin_ctzll(occ);
  unsigned hi = 63u - (unsigned)__builtin_clzll(occ);

  enum rave_node_kind dst_kind;
  uint8_t dst_base;
  if ((lo >> 2) == (hi >> 2)) {
    dst_kind = RAVE_NODE_4;
    dst_base = (uint8_t)(lo & ~3u);
  } else if (n64->count == 4 && (lo >> 4) == (hi >> 4)) {
    dst_kind = RAVE_NODE_16;
    dst_base = (uint8_t)(lo & ~15u);
  } else {
    n64->cooldown = tree->policy->cooldown_writes;
    return NULL;
  }

  struct rave_node *dst =
      rave_node_alloc(tree, dst_kind, n64->shift, dst_base);
  if (!dst)
    return NULL;

  uint64_t rem = occ;
  while (rem) {
    unsigned i = (unsigned)__builtin_ctzll(rem);
    rem &= rem - 1ULL;
    unsigned dst_s = i - (unsigned)dst_base;
    dst->slots[dst_s] = n64->slots[i];
    rave_node_set_occ(dst, dst_s);
    if (__builtin_expect(tree->has_tags, 0)) {
      if (rave_node_get_tag(n64, RAVE_TAG_0, i))
        rave_node_set_tag(dst, RAVE_TAG_0, dst_s);
      if (rave_node_get_tag(n64, RAVE_TAG_1, i))
        rave_node_set_tag(dst, RAVE_TAG_1, dst_s);
    }
  }
  dst->count = n64->count;
  rave_node_account_add(tree, dst);
  RAVE_STAT_INC(tree, splits);
  return dst;
}

static __attribute__((noinline)) void
rave_erase_clear_tags(struct rave_node **path, const uint8_t *slots,
                      unsigned leaf_idx, unsigned leaf_slot) {
  struct rave_node *leaf_parent = path[leaf_idx];
  for (unsigned t = 0; t < RAVE_NUM_TAGS; t++) {
    if (rave_node_get_tag(leaf_parent, t, leaf_slot)) {
      rave_node_clear_tag(leaf_parent, t, leaf_slot);
      for (unsigned d = leaf_idx; d > 0; d--) {
        if (rave_node_any_tag(path[d], t))
          break;
        rave_node_clear_tag(path[d - 1u], t, slots[d - 1u]);
      }
    }
  }
}

static __attribute__((noinline)) void
rave_erase_cleanup(struct rave_tree *tree, struct rave_node **path,
                   const uint8_t *slots, unsigned leaf_idx) {
  /* Prune empty nodes bottom-up. */
  unsigned top_surviving = 0;
  for (unsigned d = leaf_idx; d > 0; d--) {
    if (path[d]->count > 0) {
      top_surviving = d;
      break;
    }
    struct rave_node *parent = path[d - 1u];
    unsigned pslot = slots[d - 1u];
    __atomic_store_n(&parent->slots[pslot], NULL, __ATOMIC_RELEASE);
    if (--parent->count > 0) {
      if (__builtin_expect(parent->kind == RAVE_NODE_64, 1))
        ((struct rave_node64 *)parent)->occ &= ~(1ULL << pslot);
      else
        rave_node_clear_occ(parent, pslot);
    }
    rave_node_account_sub(tree, path[d]);
    rave_node_free_raw(tree, path[d]);
    top_surviving = d - 1u;
  }

  if (tree->entries == 0) {
    if (tree->root) {
      struct rave_node *old_root = rave_untag_node(tree->root);
      rave_node_account_sub(tree, old_root);
      rave_node_free_raw(tree, old_root);
    }
    __atomic_store_n(&tree->root, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&tree->root_shift, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_prefix_mask, 0ULL, __ATOMIC_RELAXED);
    tree->has_tags = 0;
    return;
  }

  if (tree->entries == 1) {
    rave_collapse_to_inline(tree);
    return;
  }

  /* O(1) demotion check on top_surviving RAVE_NODE_64 when 2 <= count <= 4. */
  if (tree->mode == RAVE_MODE_ADR) {
    struct rave_node *cand = path[top_surviving];
    if (cand->kind == RAVE_NODE_64 && cand->count >= 2 && cand->count <= 4) {
      if (cand->cooldown > 0) {
        cand->cooldown--;
      } else {
        struct rave_node *demoted = rave_try_demote_64(tree, cand);
        if (demoted) {
          void *tagged_demoted = rave_tag_node(demoted);
          if (top_surviving == 0)
            __atomic_store_n(&tree->root, tagged_demoted, __ATOMIC_RELEASE);
          else
            __atomic_store_n(&path[top_surviving - 1u]
                                  ->slots[slots[top_surviving - 1u]],
                             tagged_demoted, __ATOMIC_RELEASE);
          rave_node_account_sub(tree, cand);
          rave_node_free_raw(tree, cand);
        }
      }
    }
  }

  if (top_surviving == 0)
    rave_shrink_root_windows(tree);
}

void *rave_erase(struct rave_tree *tree, uint64_t key) {
  if (!tree)
    return NULL;
  rave_mut_lock(tree);

  if (__builtin_expect(tree->inline_active != 0, 0)) {
    if (key == tree->inline_key) {
      void *old = tree->inline_val;
      __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      tree->inline_key = 0;
      tree->inline_val = NULL;
      tree->entries = 0;
      rave_mut_unlock(tree);
      return old;
    }
    rave_mut_unlock(tree);
    return NULL;
  }

  void *raw = tree->root;
  if (!raw || ((key ^ tree->root_prefix) & tree->root_prefix_mask) != 0) {
    rave_mut_unlock(tree);
    return NULL;
  }

  struct rave_node *path[RAVE_MAX_DEPTH];
  uint8_t slots[RAVE_MAX_DEPTH];
  unsigned depth = 0;
  uint8_t shift = tree->root_shift;
  struct rave_leaf *erased_leaf = NULL;
  void *old = NULL;
  bool leaf_is_64 = false;
  struct rave_node *leaf_parent;
  unsigned leaf_slot;

  for (;;) {
    struct rave_node *node;
    unsigned slot;
    bool is_64 = (((uintptr_t)raw & RAVE_NARROW_TAG) == 0u);
    if (__builtin_expect(is_64, 1)) {
      node = (struct rave_node *)raw;
      slot = (unsigned)((key >> shift) & 0x3Fu);
    } else {
      node = rave_untag_node(raw);
      slot = ((unsigned)((key >> shift) & 0x3Fu) - (unsigned)node->slot_base);
      if (slot > node->mask) {
        rave_mut_unlock(tree);
        return NULL;
      }
    }
    void *entry = node->slots[slot];
    if (shift == 0) {
      old = entry;
      if (!old) {
        rave_mut_unlock(tree);
        return NULL;
      }
      leaf_parent = node;
      leaf_slot = slot;
      leaf_is_64 = is_64;
      break;
    }
    if (!entry) {
      rave_mut_unlock(tree);
      return NULL;
    }
    if (rave_is_leaf_ptr(entry)) {
      struct rave_leaf *lf = rave_untag_leaf(entry);
      if (lf->key != key) {
        rave_mut_unlock(tree);
        return NULL;
      }
      erased_leaf = lf;
      old = lf->value;
      leaf_parent = node;
      leaf_slot = slot;
      leaf_is_64 = is_64;
      break;
    }
    path[depth] = node;
    slots[depth] = (uint8_t)slot;
    depth++;
    raw = entry;
    shift = (uint8_t)(shift - 6u);
  }

  __atomic_store_n(&leaf_parent->slots[leaf_slot], NULL, __ATOMIC_RELEASE);
  uint8_t rem_count = --leaf_parent->count;
  if (__builtin_expect(rem_count > 0, 1)) {
    if (__builtin_expect(leaf_is_64, 1))
      ((struct rave_node64 *)leaf_parent)->occ &= ~(1ULL << leaf_slot);
    else if (leaf_parent->kind == RAVE_NODE_4)
      leaf_parent->flags &= (uint8_t)~(1u << leaf_slot);
    else
      ((struct rave_node16 *)leaf_parent)->occ &= (uint16_t)~(1u << leaf_slot);
  }
  tree->entries--;

  if (__builtin_expect(erased_leaf != NULL, 0)) {
    rave_leaf_account_sub(tree);
    rave_node_free_raw(tree, erased_leaf);
  }

  if (__builtin_expect(tree->has_tags, 0)) {
    path[depth] = leaf_parent;
    slots[depth] = (uint8_t)leaf_slot;
    rave_erase_clear_tags(path, slots, depth, leaf_slot);
  }

  if (__builtin_expect(rem_count > 0 && (!leaf_is_64 || rem_count > 4u) &&
                           tree->entries > 1 && depth > 0,
                       1)) {
    rave_mut_unlock(tree);
    return old;
  }

  if (rem_count == 0 && depth > 0 && tree->entries > 1) {
    struct rave_node *parent = path[depth - 1u];
    if (parent->count > 1 &&
        (parent->kind != RAVE_NODE_64 || parent->count > 5 ||
         parent->cooldown > 0 || tree->mode != RAVE_MODE_ADR)) {
      unsigned pslot = slots[depth - 1u];
      __atomic_store_n(&parent->slots[pslot], NULL, __ATOMIC_RELEASE);
      uint8_t p_rem = --parent->count;
      if (__builtin_expect(parent->kind == RAVE_NODE_64, 1)) {
        ((struct rave_node64 *)parent)->occ &= ~(1ULL << pslot);
        if (tree->mode == RAVE_MODE_ADR && p_rem >= 2 && p_rem <= 4)
          parent->cooldown--;
      } else {
        rave_node_clear_occ(parent, pslot);
      }
      rave_node_account_sub(tree, leaf_parent);
      rave_node_free_raw(tree, leaf_parent);
      rave_mut_unlock(tree);
      return old;
    }
  }

  path[depth] = leaf_parent;
  slots[depth] = (uint8_t)leaf_slot;
  rave_erase_cleanup(tree, path, slots, depth);
  rave_mut_unlock(tree);
  return old;
}

/* ── Destroy ───────────────────────────────────────────────────────────── */

static void rave_destroy_node(struct rave_tree *tree, struct rave_node *node,
                              void (*release)(void *)) {
  if (!node)
    return;
  uint64_t occ = rave_node_get_occ(node);
  while (occ) {
    unsigned i = (unsigned)__builtin_ctzll(occ);
    occ &= occ - 1ULL;
    void *entry = node->slots[i];
    if (!entry)
      continue;
    if (node->shift == 0) {
      if (release)
        release(entry);
    } else if (rave_is_leaf_ptr(entry)) {
      struct rave_leaf *lf = rave_untag_leaf(entry);
      if (release && lf->value)
        release(lf->value);
      rave_leaf_account_sub(tree);
      rave_node_free_raw(tree, lf);
    } else {
      rave_destroy_node(tree, rave_untag_node(entry), release);
    }
  }
  rave_node_account_sub(tree, node);
  rave_node_free_raw(tree, node);
}

void rave_destroy(struct rave_tree *tree, void (*release)(void *value)) {
  if (!tree)
    return;
  rave_mut_lock(tree);
  if (tree->inline_active) {
    if (release && tree->inline_val)
      release(tree->inline_val);
    __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
    tree->inline_key = 0;
    tree->inline_val = NULL;
  } else if (tree->root) {
    rave_destroy_node(tree, rave_untag_node(tree->root), release);
    __atomic_store_n(&tree->root, NULL, __ATOMIC_RELEASE);
  }
  tree->root_shift = 0;
  tree->root_prefix = 0;
  tree->root_prefix_mask = 0;
  tree->has_tags = 0;
  tree->entries = 0;
  tree->nodes = 0;
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
  tree->nodes_4 = 0;
  tree->nodes_16 = 0;
  tree->nodes_64 = 0;
#endif
  rave_mut_unlock(tree);
}

/* ── Cursor & Ordered Traversal ────────────────────────────────────────── */

static inline unsigned rave_first_occ_from(const struct rave_node *node,
                                           unsigned start_slot) {
  unsigned fan = rave_fanout(node);
  if (start_slot >= fan)
    return fan;
  uint64_t occ = rave_node_get_occ(node) & (~0ULL << start_slot);
  return occ ? (unsigned)__builtin_ctzll(occ) : fan;
}
