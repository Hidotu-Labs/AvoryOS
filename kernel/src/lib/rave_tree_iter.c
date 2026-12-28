#include "rave_tree_internal.h"

static void rave_cursor_set_leaf_cache(struct rave_cursor *cur) {
  if (cur->depth == 0) {
    cur->leaf = NULL;
    cur->folded = NULL;
    cur->leaf_occ = 0;
    return;
  }
  unsigned leaf_idx = (unsigned)cur->depth - 1u;
  const struct rave_node *leaf_node = cur->path[leaf_idx].node;
  unsigned leaf_slot = (unsigned)cur->path[leaf_idx].slot;
  if (leaf_node->shift == 0) {
    uint64_t base_k = cur->tree->root_prefix;
    for (unsigned i = 0; i < leaf_idx; i++) {
      const struct rave_node *pn = cur->path[i].node;
      unsigned abs_s = (unsigned)pn->slot_base + (unsigned)cur->path[i].slot;
      base_k |= ((uint64_t)abs_s << pn->shift);
    }
    base_k |= (uint64_t)leaf_node->slot_base;
    cur->leaf = leaf_node;
    cur->folded = NULL;
    cur->leaf_base_key = base_k;
    cur->leaf_occ = rave_node_get_occ(leaf_node) & (~0ULL << leaf_slot);
  } else {
    cur->leaf = NULL;
    cur->folded = rave_untag_leaf(leaf_node->slots[leaf_slot]);
    cur->leaf_occ = 0;
  }
}

static inline void rave_cursor_descend_leftmost(struct rave_cursor *cur,
                                                unsigned d,
                                                const struct rave_node *n,
                                                uint64_t occ) {
  unsigned s = (unsigned)__builtin_ctzll(occ);
  cur->path[d].node = n;
  cur->path[d].slot = (uint8_t)s;
  cur->path[d].rem_occ = occ & (occ - 1ULL);
  d++;
  void *entry = n->slots[s];
  while (n->shift > 0 && !rave_is_leaf_ptr(entry)) {
    n = rave_untag_node(entry);
    occ = rave_node_get_occ(n);
    s = (unsigned)__builtin_ctzll(occ);
    cur->path[d].node = n;
    cur->path[d].slot = (uint8_t)s;
    cur->path[d].rem_occ = occ & (occ - 1ULL);
    d++;
    entry = n->slots[s];
  }
  cur->depth = (uint8_t)d;
  if (n->shift > 0) {
    cur->leaf = NULL;
    cur->leaf_occ = 0;
    cur->folded = rave_untag_leaf(entry);
  } else {
    uint64_t base_k = cur->tree->root_prefix;
    unsigned leaf_idx = d - 1u;
    for (unsigned i = 0; i < leaf_idx; i++) {
      const struct rave_node *pn = cur->path[i].node;
      unsigned abs_s = (unsigned)pn->slot_base + (unsigned)cur->path[i].slot;
      base_k |= ((uint64_t)abs_s << pn->shift);
    }
    base_k |= (uint64_t)n->slot_base;
    cur->leaf = n;
    cur->folded = NULL;
    cur->leaf_base_key = base_k;
    cur->leaf_occ = occ;
  }
}

static __attribute__((noinline)) bool
rave_cursor_seek(struct rave_cursor *cur, uint64_t target) {
  const struct rave_tree *tree = cur->tree;
  cur->depth = 0;
  cur->at_end = false;
  cur->leaf = NULL;
  cur->folded = NULL;
  cur->leaf_occ = 0;
  cur->seq = __atomic_load_n(&tree->seq, __ATOMIC_RELAXED);

  if (tree->entries == 0) {
    cur->at_end = true;
    return false;
  }
  if (tree->inline_active) {
    if (target > tree->inline_key) {
      cur->at_end = true;
      return false;
    }
    return true;
  }
  if (!tree->root) {
    cur->at_end = true;
    return false;
  }

  uint64_t r_prefix = tree->root_prefix;
  uint64_t r_mask = tree->root_prefix_mask;
  bool bounded = true;

  if ((target & r_mask) > r_prefix) {
    cur->at_end = true;
    return false;
  }
  if ((target & r_mask) < r_prefix)
    bounded = false;

  const struct rave_node *node = rave_untag_node(tree->root);
  unsigned d = 0;

  for (;;) {
    unsigned fan = rave_fanout(node);
    unsigned start_slot = 0;
    if (bounded) {
      unsigned w = (unsigned)((target >> node->shift) & 0x3Fu);
      if (w > (unsigned)node->slot_base) {
        unsigned rel = w - (unsigned)node->slot_base;
        start_slot = (rel < fan) ? rel : fan;
      }
    }

    uint64_t node_occ = rave_node_get_occ(node);
    uint64_t masked_occ =
        (start_slot < fan) ? (node_occ & (~0ULL << start_slot)) : 0ULL;
    unsigned slot = masked_occ ? (unsigned)__builtin_ctzll(masked_occ) : fan;
    while (slot < fan) {
      void *entry = node->slots[slot];
      if (node->shift > 0 && rave_is_leaf_ptr(entry)) {
        const struct rave_leaf *lf = rave_untag_leaf(entry);
        if (!bounded || lf->key >= target) {
          cur->path[d].node = node;
          cur->path[d].slot = (uint8_t)slot;
          cur->path[d].rem_occ = masked_occ & (masked_occ - 1ULL);
          d++;
          cur->depth = (uint8_t)d;
          cur->leaf = NULL;
          cur->leaf_occ = 0;
          cur->folded = lf;
          return true;
        }
        masked_occ &= masked_occ - 1ULL;
        slot = masked_occ ? (unsigned)__builtin_ctzll(masked_occ) : fan;
        bounded = false;
        continue;
      }
      break;
    }

    if (slot < fan) {
      cur->path[d].node = node;
      cur->path[d].slot = (uint8_t)slot;
      cur->path[d].rem_occ = masked_occ & (masked_occ - 1ULL);
      d++;
      if (node->shift == 0) {
        cur->depth = (uint8_t)d;
        rave_cursor_set_leaf_cache(cur);
        return true;
      }
      if (slot > start_slot ||
          (bounded && ((unsigned)((target >> node->shift) & 0x3Fu) <
                       (unsigned)node->slot_base))) {
        bounded = false;
      }
      node = rave_untag_node(node->slots[slot]);
      continue;
    }

    /* Backtrack to an ancestor with a larger occupied slot. */
    bounded = false;
    for (;;) {
      if (d == 0) {
        cur->at_end = true;
        return false;
      }
      d--;
      uint64_t anc_rem = cur->path[d].rem_occ;
      if (anc_rem) {
        const struct rave_node *anc = cur->path[d].node;
        unsigned next_s = (unsigned)__builtin_ctzll(anc_rem);
        cur->path[d].rem_occ = anc_rem & (anc_rem - 1ULL);
        cur->path[d].slot = (uint8_t)next_s;
        void *entry = anc->slots[next_s];
        d++;
        if (anc->shift > 0 && rave_is_leaf_ptr(entry)) {
          cur->depth = (uint8_t)d;
          cur->leaf = NULL;
          cur->leaf_occ = 0;
          cur->folded = rave_untag_leaf(entry);
          return true;
        }
        node = rave_untag_node(entry);
        break;
      }
    }
  }
}

void rave_cursor_init(struct rave_cursor *cur, const struct rave_tree *tree,
                      uint64_t start_key) {
  if (!cur)
    return;
  memset(cur, 0, sizeof(*cur));
  cur->tree = tree;
  cur->next_key = start_key;
  cur->started = false;
  cur->at_end = (!tree || tree->entries == 0);
}

static __attribute__((noinline)) void
rave_cursor_advance_slow(struct rave_cursor *cur) {
  unsigned d = cur->depth;
  for (;;) {
    if (d == 0) {
      cur->depth = 0;
      cur->leaf = NULL;
      cur->folded = NULL;
      cur->leaf_occ = 0;
      cur->at_end = true;
      return;
    }
    unsigned idx = d - 1u;
    uint64_t rem = cur->path[idx].rem_occ;
    if (rem) {
      const struct rave_node *n = cur->path[idx].node;
      unsigned s = (unsigned)__builtin_ctzll(rem);
      cur->path[idx].rem_occ = rem & (rem - 1ULL);
      cur->path[idx].slot = (uint8_t)s;
      void *entry = n->slots[s];
      if (n->shift > 0 && !rave_is_leaf_ptr(entry)) {
        const struct rave_node *child = rave_untag_node(entry);
        rave_cursor_descend_leftmost(cur, d, child, rave_node_get_occ(child));
        return;
      }
      cur->depth = (uint8_t)d;
      if (n->shift > 0) {
        cur->leaf = NULL;
        cur->leaf_occ = 0;
        cur->folded = rave_untag_leaf(entry);
      } else {
        rave_cursor_set_leaf_cache(cur);
      }
      return;
    }
    d--;
  }
}

static __attribute__((noinline)) bool
rave_cursor_finish_leaf(struct rave_cursor *cur, uint64_t key, unsigned s) {
  if (key == UINT64_MAX) {
    cur->at_end = true;
    cur->leaf = NULL;
    cur->leaf_occ = 0;
    return true;
  }
  cur->next_key = key + 1ULL;
  cur->leaf_occ = 0;
  cur->path[cur->depth - 1u].slot = (uint8_t)s;
  cur->path[cur->depth - 1u].rem_occ = 0ULL;
  rave_cursor_advance_slow(cur);
  return true;
}

static __attribute__((noinline)) bool
rave_cursor_next_slow(struct rave_cursor *cur, uint64_t *key_out,
                      void **val_out) {
  /* Hot path for folded single-entry leaves (uniform_sparse32 & high_bit_64). */
  if (__builtin_expect(cur != NULL && cur->folded != NULL &&
                           cur->seq == cur->tree->seq,
                       1)) {
    const struct rave_leaf *lf = cur->folded;
    uint64_t key = lf->key;
    void *val = lf->value;
    if (key_out)
      *key_out = key;
    if (val_out)
      *val_out = val;

    unsigned idx = (unsigned)cur->depth - 1u;
    uint64_t rem = cur->path[idx].rem_occ;
    if (__builtin_expect(rem != 0, 1)) {
      unsigned s = (unsigned)__builtin_ctzll(rem);
      cur->path[idx].rem_occ = rem & (rem - 1ULL);
      cur->path[idx].slot = (uint8_t)s;
      cur->next_key = key + 1ULL;
      void *entry = cur->path[idx].node->slots[s];
      if (__builtin_expect(rave_is_leaf_ptr(entry), 1)) {
        cur->folded = rave_untag_leaf(entry);
        return true;
      }
      const struct rave_node *child = rave_untag_node(entry);
      rave_cursor_descend_leftmost(cur, idx + 1u, child,
                                   rave_node_get_occ(child));
      return true;
    }

    if (__builtin_expect(key == UINT64_MAX, 0)) {
      cur->at_end = true;
      cur->folded = NULL;
      return true;
    }
    cur->next_key = key + 1ULL;
    unsigned d = idx;
    while (d > 0) {
      d--;
      uint64_t p_rem = cur->path[d].rem_occ;
      if (p_rem) {
        const struct rave_node *pn = cur->path[d].node;
        unsigned s = (unsigned)__builtin_ctzll(p_rem);
        cur->path[d].rem_occ = p_rem & (p_rem - 1ULL);
        cur->path[d].slot = (uint8_t)s;
        void *entry = pn->slots[s];
        if (pn->shift > 0 && rave_is_leaf_ptr(entry)) {
          cur->depth = (uint8_t)(d + 1u);
          cur->folded = rave_untag_leaf(entry);
          return true;
        }
        const struct rave_node *child = rave_untag_node(entry);
        rave_cursor_descend_leftmost(cur, d + 1u, child,
                                     rave_node_get_occ(child));
        return true;
      }
    }
    cur->depth = 0;
    cur->leaf = NULL;
    cur->folded = NULL;
    cur->leaf_occ = 0;
    cur->at_end = true;
    return true;
  }

  if (!cur || !cur->tree || cur->at_end)
    return false;

  const struct rave_tree *tree = cur->tree;

  if (!cur->started || cur->seq != tree->seq) {
    if (cur->started && cur->seq != tree->seq && cur->leaf_occ != 0)
      cur->next_key =
          cur->leaf_base_key + (uint64_t)__builtin_ctzll(cur->leaf_occ);
    cur->started = true;
    if (!rave_cursor_seek(cur, cur->next_key))
      return false;
  }

  if (tree->inline_active) {
    if (key_out)
      *key_out = tree->inline_key;
    if (val_out)
      *val_out = tree->inline_val;
    cur->at_end = true;
    return true;
  }

  if (cur->depth == 0) {
    cur->at_end = true;
    return false;
  }

  if (cur->leaf) {
    uint64_t rem = cur->leaf_occ;
    unsigned s = (unsigned)__builtin_ctzll(rem);
    uint64_t key = cur->leaf_base_key + (uint64_t)s;
    void *val = cur->leaf->slots[s];
    if (key_out)
      *key_out = key;
    if (val_out)
      *val_out = val;
    rem &= rem - 1ULL;
    if (rem) {
      cur->leaf_occ = rem;
      if (key == UINT64_MAX) {
        cur->at_end = true;
        cur->leaf = NULL;
        cur->leaf_occ = 0;
      } else {
        cur->next_key = key + 1ULL;
      }
      return true;
    }
    return rave_cursor_finish_leaf(cur, key, s);
  }

  if (cur->folded) {
    uint64_t key = cur->folded->key;
    void *val = cur->folded->value;
    if (key_out)
      *key_out = key;
    if (val_out)
      *val_out = val;
    if (key == UINT64_MAX) {
      cur->at_end = true;
      cur->folded = NULL;
      return true;
    }
    cur->next_key = key + 1ULL;
    rave_cursor_advance_slow(cur);
    return true;
  }

  cur->at_end = true;
  return false;
}

bool rave_cursor_next(struct rave_cursor *cur, uint64_t *key_out,
                      void **val_out) {
  /* Fast path: yield directly from cached leaf node & occupancy bitmap. */
  if (__builtin_expect(cur != NULL && cur->leaf_occ != 0 &&
                           cur->seq == cur->tree->seq,
                       1)) {
    uint64_t rem = cur->leaf_occ;
    unsigned s = (unsigned)__builtin_ctzll(rem);
    uint64_t key = cur->leaf_base_key + (uint64_t)s;
    void *val = cur->leaf->slots[s];
    if (key_out)
      *key_out = key;
    if (val_out)
      *val_out = val;
    rem &= rem - 1ULL;
    if (__builtin_expect(rem != 0, 1)) {
      cur->leaf_occ = rem;
      return true;
    }
    return rave_cursor_finish_leaf(cur, key, s);
  }
  return rave_cursor_next_slow(cur, key_out, val_out);
}

void *rave_find_next(struct rave_tree *tree, uint64_t *key_in_out) {
  if (!tree || !key_in_out)
    return NULL;
  spinlock_acquire(&tree->lock);
  struct rave_cursor cur;
  rave_cursor_init(&cur, tree, *key_in_out);
  uint64_t k = 0;
  void *v = NULL;
  bool ok = rave_cursor_next(&cur, &k, &v);
  spinlock_release(&tree->lock);
  if (!ok)
    return NULL;
  *key_in_out = k;
  return v;
}

bool rave_for_each_range(struct rave_tree *tree, uint64_t first, uint64_t last,
                         rave_iter_fn callback, void *context) {
  if (!tree || !callback || first > last)
    return false;
  spinlock_acquire(&tree->lock);
  struct rave_cursor cur;
  rave_cursor_init(&cur, tree, first);
  uint64_t k = 0;
  void *v = NULL;
  bool completed = true;
  while (rave_cursor_next(&cur, &k, &v)) {
    if (k > last)
      break;
    if (!callback(k, v, context)) {
      completed = false;
      break;
    }
  }
  spinlock_release(&tree->lock);
  return completed;
}

bool rave_for_each(struct rave_tree *tree, rave_iter_fn callback,
                   void *context) {
  return rave_for_each_range(tree, 0, UINT64_MAX, callback, context);
}

/* ── Tags ──────────────────────────────────────────────────────────────── */

int rave_set_tag(struct rave_tree *tree, uint64_t key, unsigned tag) {
  if (!tree || tag >= RAVE_NUM_TAGS)
    return -RAVE_EINVAL;
  rave_mut_lock(tree);
  if (tree->inline_active) {
    if (key == tree->inline_key) {
      /* Materialize singleton into a 1-entry root node/leaf so tags work
       * uniformly. */
      uint64_t k1 = tree->inline_key;
      void *v1 = tree->inline_val;
      if (tree->mode == RAVE_MODE_ADR) {
        uint8_t top_bits = 6;
        uint64_t p_mask = rave_prefix_mask_for_bits(top_bits);
        uint64_t prefix = k1 & p_mask;
        uint8_t w1 = (uint8_t)(k1 & 0x3Fu);
        uint8_t base = (uint8_t)(w1 & ~3u);
        struct rave_node *new_root =
            rave_node_alloc(tree, RAVE_NODE_4, 0, base);
        if (!new_root) {
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        unsigned s1 = (unsigned)(w1 - base);
        new_root->slots[s1] = v1;
        rave_node_set_occ(new_root, s1);
        new_root->count = 1;
        rave_node_account_add(tree, new_root);
        __atomic_store_n(&tree->root_shift, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&tree->root_prefix, prefix, __ATOMIC_RELAXED);
        __atomic_store_n(&tree->root_prefix_mask, p_mask, __ATOMIC_RELAXED);
        __atomic_store_n(&tree->root, rave_tag_node(new_root),
                         __ATOMIC_RELEASE);
        __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      } else {
        uint8_t top_bits = rave_required_bits(k1);
        void *fresh[RAVE_MAX_DEPTH * 2u];
        unsigned fresh_count = 0;
        struct rave_node *new_root = NULL;
        if (!rave_alloc_fixed64_chain(tree, k1, top_bits, 0, v1, fresh,
                                      &fresh_count, &new_root, NULL)) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        for (unsigned i = 0; i < fresh_count; i++)
          rave_node_account_add(tree, (const struct rave_node *)fresh[i]);
        __atomic_store_n(&tree->root_shift, rave_shift_for_bits(top_bits),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&tree->root_prefix_mask,
                         rave_prefix_mask_for_bits(top_bits), __ATOMIC_RELAXED);
        __atomic_store_n(&tree->root, rave_tag_node(new_root),
                         __ATOMIC_RELEASE);
        __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      }
    } else {
      rave_mut_unlock(tree);
      return -RAVE_EINVAL;
    }
  }

  if (!tree->root || ((key ^ tree->root_prefix) & tree->root_prefix_mask) != 0) {
    rave_mut_unlock(tree);
    return -RAVE_EINVAL;
  }

  struct rave_node *path[RAVE_MAX_DEPTH];
  unsigned slots[RAVE_MAX_DEPTH];
  unsigned depth = 0;
  struct rave_node *node = rave_untag_node(tree->root);
  struct rave_leaf *target_leaf = NULL;

  for (;;) {
    unsigned slot =
        ((unsigned)((key >> node->shift) & 0x3Fu) - (unsigned)node->slot_base);
    if (slot > node->mask) {
      rave_mut_unlock(tree);
      return -RAVE_EINVAL;
    }
    path[depth] = node;
    slots[depth] = slot;
    depth++;
    void *entry = node->slots[slot];
    if (node->shift == 0) {
      if (!entry) {
        rave_mut_unlock(tree);
        return -RAVE_EINVAL;
      }
      break;
    }
    if (!entry) {
      rave_mut_unlock(tree);
      return -RAVE_EINVAL;
    }
    if (rave_is_leaf_ptr(entry)) {
      struct rave_leaf *lf = rave_untag_leaf(entry);
      if (lf->key != key) {
        rave_mut_unlock(tree);
        return -RAVE_EINVAL;
      }
      target_leaf = lf;
      break;
    }
    node = rave_untag_node(entry);
  }

  for (unsigned d = 0; d < depth; d++)
    rave_node_set_tag(path[d], tag, slots[d]);
  if (target_leaf)
    target_leaf->tags |= (uint8_t)(1u << tag);
  tree->has_tags = 1;
  rave_mut_unlock(tree);
  return 0;
}

int rave_clear_tag(struct rave_tree *tree, uint64_t key, unsigned tag) {
  if (!tree || tag >= RAVE_NUM_TAGS)
    return -RAVE_EINVAL;
  rave_mut_lock(tree);
  if (tree->inline_active || !tree->root ||
      ((key ^ tree->root_prefix) & tree->root_prefix_mask) != 0) {
    rave_mut_unlock(tree);
    return (tree->inline_active && key == tree->inline_key) ? 0 : -RAVE_EINVAL;
  }

  struct rave_node *path[RAVE_MAX_DEPTH];
  unsigned slots[RAVE_MAX_DEPTH];
  unsigned depth = 0;
  struct rave_node *node = rave_untag_node(tree->root);
  struct rave_leaf *target_leaf = NULL;

  for (;;) {
    unsigned slot =
        ((unsigned)((key >> node->shift) & 0x3Fu) - (unsigned)node->slot_base);
    if (slot > node->mask) {
      rave_mut_unlock(tree);
      return -RAVE_EINVAL;
    }
    path[depth] = node;
    slots[depth] = slot;
    depth++;
    void *entry = node->slots[slot];
    if (node->shift == 0) {
      if (!entry) {
        rave_mut_unlock(tree);
        return -RAVE_EINVAL;
      }
      break;
    }
    if (!entry) {
      rave_mut_unlock(tree);
      return -RAVE_EINVAL;
    }
    if (rave_is_leaf_ptr(entry)) {
      struct rave_leaf *lf = rave_untag_leaf(entry);
      if (lf->key != key) {
        rave_mut_unlock(tree);
        return -RAVE_EINVAL;
      }
      target_leaf = lf;
      break;
    }
    node = rave_untag_node(entry);
  }

  if (target_leaf)
    target_leaf->tags &= (uint8_t)~(1u << tag);
  unsigned leaf_idx = depth - 1u;
  rave_node_clear_tag(path[leaf_idx], tag, slots[leaf_idx]);
  for (unsigned d = leaf_idx; d > 0; d--) {
    if (rave_node_any_tag(path[d], tag))
      break;
    rave_node_clear_tag(path[d - 1u], tag, slots[d - 1u]);
  }
  const struct rave_node *root_node = rave_untag_node(tree->root);
  if (!rave_node_any_tag(root_node, RAVE_TAG_0) &&
      !rave_node_any_tag(root_node, RAVE_TAG_1)) {
    tree->has_tags = 0;
  }
  rave_mut_unlock(tree);
  return 0;
}

bool rave_get_tag(const struct rave_tree *tree, uint64_t key, unsigned tag) {
  if (!tree || tag >= RAVE_NUM_TAGS)
    return false;
  struct rave_tree *mutable = (struct rave_tree *)tree;
  spinlock_acquire(&mutable->lock);
  if (tree->inline_active || !tree->root || !tree->has_tags ||
      ((key ^ tree->root_prefix) & tree->root_prefix_mask) != 0) {
    spinlock_release(&mutable->lock);
    return false;
  }
  const struct rave_node *node = rave_untag_node(tree->root);
  bool res = false;
  for (;;) {
    unsigned slot =
        ((unsigned)((key >> node->shift) & 0x3Fu) - (unsigned)node->slot_base);
    if (slot > node->mask)
      break;
    void *entry = node->slots[slot];
    if (node->shift == 0) {
      res = entry && rave_node_get_tag(node, tag, slot);
      break;
    }
    if (!entry)
      break;
    if (rave_is_leaf_ptr(entry)) {
      const struct rave_leaf *lf = rave_untag_leaf(entry);
      res = (lf->key == key) && ((lf->tags & (1u << tag)) != 0);
      break;
    }
    node = rave_untag_node(entry);
  }
  spinlock_release(&mutable->lock);
  return res;
}
