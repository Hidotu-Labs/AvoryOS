#include "rave_tree_internal.h"
#define RAVE_EEXIST 17

static inline void *rave_tag_leaf(const struct rave_leaf *lf) {
  return (void *)((uintptr_t)lf | (uintptr_t)RAVE_LEAF_TAG);
}

static struct rave_leaf *rave_leaf_alloc(struct rave_tree *tree, uint64_t key,
                                         void *value) {
  struct rave_leaf *lf = (struct rave_leaf *)tree->allocator->alloc(
      sizeof(*lf), tree->allocator->context);
  if (!lf)
    return NULL;
  memset(lf, 0, sizeof(*lf));
  lf->key = key;
  lf->value = value;
  return lf;
}

static inline void rave_leaf_account_add(struct rave_tree *tree) {
  tree->nodes++;
  RAVE_STAT_INC(tree, nodes_4);
}

static inline void rave_choose_kind_for_pair(uint8_t w1, uint8_t w2,
                                             enum rave_node_kind *kind_out,
                                             uint8_t *base_out) {
  if ((w1 >> 2) == (w2 >> 2)) {
    *kind_out = RAVE_NODE_4;
    *base_out = (uint8_t)(w1 & ~3u);
  } else if ((w1 >> 4) == (w2 >> 4)) {
    *kind_out = RAVE_NODE_16;
    *base_out = (uint8_t)(w1 & ~15u);
  } else {
    *kind_out = RAVE_NODE_64;
    *base_out = 0;
  }
}

/* ── Fixed-64 Construction Helper (RAVE_MODE_FIXED64) ──────────────────── */

bool rave_alloc_fixed64_chain(struct rave_tree *tree, uint64_t key,
                                     uint8_t top_bits, uint8_t stop_bits,
                                     void *leaf_val, void **fresh,
                                     unsigned *fresh_count,
                                     struct rave_node **head_out,
                                     struct rave_node **tail_out) {
  struct rave_node *head = NULL;
  struct rave_node *prev = NULL;
  unsigned prev_slot = 0;
  uint8_t bits = top_bits;

  while (bits > stop_bits) {
    if (bits == 64) {
      struct rave_node *n16 = rave_node_alloc(tree, RAVE_NODE_16, 60, 0);
      if (!n16)
        return false;
      fresh[(*fresh_count)++] = n16;
      if (!head)
        head = n16;
      if (prev) {
        prev->slots[prev_slot] = rave_tag_node(n16);
        rave_node_set_occ(prev, prev_slot);
        prev->count = 1;
      }
      prev = n16;
      prev_slot = (unsigned)((key >> 60) & 0x0Fu);
      bits = 60;
    } else {
      uint8_t base = (uint8_t)(bits - 6u);
      struct rave_node *n64 = rave_node_alloc(tree, RAVE_NODE_64, base, 0);
      if (!n64)
        return false;
      fresh[(*fresh_count)++] = n64;
      if (!head)
        head = n64;
      if (prev) {
        prev->slots[prev_slot] = rave_tag_node(n64);
        rave_node_set_occ(prev, prev_slot);
        prev->count = 1;
      }
      prev = n64;
      prev_slot = (unsigned)((key >> base) & 0x3Fu);
      bits = base;
    }
  }

  if (stop_bits == 0 && prev && leaf_val) {
    prev->slots[prev_slot] = leaf_val;
    rave_node_set_occ(prev, prev_slot);
    prev->count = 1;
  }
  *head_out = head;
  if (tail_out)
    *tail_out = prev;
  return true;
}

/* ── Insert ────────────────────────────────────────────────────────────── */

int rave_insert(struct rave_tree *tree, uint64_t key, void *value) {
  if (!tree || !value)
    return -RAVE_EINVAL;

  rave_mut_lock(tree);

  /* Case 1: Empty tree -> inline singleton (zero allocations). */
  if (tree->entries == 0) {
    __atomic_store_n(&tree->inline_key, key, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->inline_val, value, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->inline_active, 1, __ATOMIC_RELEASE);
    tree->entries = 1;
    rave_mut_unlock(tree);
    return 0;
  }

  /* Case 2: Inline singleton -> materialize tree for both keys. */
  if (tree->inline_active) {
    if (key == tree->inline_key) {
      rave_mut_unlock(tree);
      return -RAVE_EEXIST;
    }
    uint64_t k1 = tree->inline_key;
    void *v1 = tree->inline_val;

    if (tree->mode == RAVE_MODE_ADR) {
      uint64_t diff = k1 ^ key;
      uint8_t top_bits = rave_required_bits(diff);
      uint64_t p_mask = rave_prefix_mask_for_bits(top_bits);
      uint64_t prefix = k1 & p_mask;
      uint8_t top_shift = (top_bits == 64) ? 60u : (uint8_t)(top_bits - 6u);
      uint8_t w1 = (uint8_t)((k1 >> top_shift) & 0x3Fu);
      uint8_t w2 = (uint8_t)((key >> top_shift) & 0x3Fu);
      enum rave_node_kind kind;
      uint8_t base;
      rave_choose_kind_for_pair(w1, w2, &kind, &base);

      struct rave_node *new_root =
          rave_node_alloc(tree, kind, top_shift, base);
      if (!new_root) {
        rave_mut_unlock(tree);
        return -RAVE_ENOMEM;
      }

      if (top_shift == 0) {
        unsigned s1 = (unsigned)(w1 - base);
        unsigned s2 = (unsigned)(w2 - base);
        new_root->slots[s1] = v1;
        new_root->slots[s2] = value;
        rave_node_set_occ(new_root, s1);
        rave_node_set_occ(new_root, s2);
        new_root->count = 2;
        rave_node_account_add(tree, new_root);
      } else {
        struct rave_leaf *lf1 = rave_leaf_alloc(tree, k1, v1);
        if (!lf1) {
          tree->allocator->free(new_root, tree->allocator->context);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        struct rave_leaf *lf2 = rave_leaf_alloc(tree, key, value);
        if (!lf2) {
          tree->allocator->free(lf1, tree->allocator->context);
          tree->allocator->free(new_root, tree->allocator->context);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        unsigned s1 = (unsigned)(w1 - base);
        unsigned s2 = (unsigned)(w2 - base);
        new_root->slots[s1] = rave_tag_leaf(lf1);
        new_root->slots[s2] = rave_tag_leaf(lf2);
        rave_node_set_occ(new_root, s1);
        rave_node_set_occ(new_root, s2);
        new_root->count = 2;
        rave_node_account_add(tree, new_root);
        rave_leaf_account_add(tree);
        rave_leaf_account_add(tree);
      }

      __atomic_store_n(&tree->root_shift, top_shift, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, prefix, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask, p_mask, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(new_root), __ATOMIC_RELEASE);
      __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      tree->entries = 2;
      RAVE_STAT_INC(tree, root_grows);
      rave_mut_unlock(tree);
      return 0;
    } else {
      uint8_t b1 = rave_required_bits(k1);
      uint8_t b2 = rave_required_bits(key);
      uint8_t top_bits = (b1 > b2) ? b1 : b2;
      void *fresh[RAVE_MAX_DEPTH * 2u];
      unsigned fresh_count = 0;
      struct rave_node *new_root = NULL;

      if (!rave_alloc_fixed64_chain(tree, k1, top_bits, 0, v1, fresh,
                                    &fresh_count, &new_root, NULL)) {
        rave_free_allocated(tree, fresh, fresh_count);
        rave_mut_unlock(tree);
        return -RAVE_ENOMEM;
      }

      struct rave_node *cur = new_root;
      for (;;) {
        unsigned slot = (unsigned)((key >> cur->shift) & cur->mask);
        if (cur->shift == 0) {
          cur->slots[slot] = value;
          rave_node_set_occ(cur, slot);
          cur->count++;
          break;
        }
        if (cur->slots[slot]) {
          cur = rave_untag_node(cur->slots[slot]);
          continue;
        }
        struct rave_node *sub = NULL;
        if (!rave_alloc_fixed64_chain(tree, key, cur->shift, 0, value, fresh,
                                      &fresh_count, &sub, NULL)) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        cur->slots[slot] = rave_tag_node(sub);
        rave_node_set_occ(cur, slot);
        cur->count++;
        break;
      }

      for (unsigned i = 0; i < fresh_count; i++)
        rave_node_account_add(tree, (const struct rave_node *)fresh[i]);

      __atomic_store_n(&tree->root_shift, rave_shift_for_bits(top_bits),
                       __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask,
                       rave_prefix_mask_for_bits(top_bits), __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(new_root), __ATOMIC_RELEASE);
      __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      tree->entries = 2;
      RAVE_STAT_INC(tree, root_grows);
      rave_mut_unlock(tree);
      return 0;
    }
  }

  /* Case 3: Root expansion needed (key outside root_prefix/root_prefix_mask). */
  if (((key ^ tree->root_prefix) & tree->root_prefix_mask) != 0) {
    if (tree->mode == RAVE_MODE_ADR) {
      uint8_t needed = rave_required_bits(key ^ tree->root_prefix);
      uint64_t new_mask = rave_prefix_mask_for_bits(needed);
      uint64_t new_prefix = key & new_mask;
      uint8_t top_shift = (needed == 64) ? 60u : (uint8_t)(needed - 6u);
      uint8_t old_root_shift = tree->root_shift;

      uint8_t w_old = (uint8_t)((tree->root_prefix >> top_shift) & 0x3Fu);
      uint8_t w_new = (uint8_t)((key >> top_shift) & 0x3Fu);
      enum rave_node_kind kind;
      uint8_t base;
      rave_choose_kind_for_pair(w_old, w_new, &kind, &base);

      void *fresh[RAVE_MAX_DEPTH];
      unsigned fresh_slots[RAVE_MAX_DEPTH];
      unsigned fresh_count = 0;

      struct rave_node *new_top =
          rave_node_alloc(tree, kind, top_shift, base);
      if (!new_top) {
        rave_mut_unlock(tree);
        return -RAVE_ENOMEM;
      }
      unsigned top_old_slot = (unsigned)(w_old - base);
      fresh[fresh_count] = new_top;
      fresh_slots[fresh_count] = top_old_slot;
      fresh_count++;

      struct rave_node *prev = new_top;
      unsigned prev_slot = top_old_slot;
      for (int s = (int)top_shift - 6; s > (int)old_root_shift; s -= 6) {
        uint8_t w = (uint8_t)((tree->root_prefix >> s) & 0x3Fu);
        uint8_t b = (uint8_t)(w & ~3u);
        struct rave_node *n4 =
            rave_node_alloc(tree, RAVE_NODE_4, (uint8_t)s, b);
        if (!n4) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        unsigned cslot = (unsigned)(w - b);
        prev->slots[prev_slot] = rave_tag_node(n4);
        rave_node_set_occ(prev, prev_slot);
        prev->count = 1;
        fresh[fresh_count] = n4;
        fresh_slots[fresh_count] = cslot;
        fresh_count++;
        prev = n4;
        prev_slot = cslot;
      }

      struct rave_leaf *lf = rave_leaf_alloc(tree, key, value);
      if (!lf) {
        rave_free_allocated(tree, fresh, fresh_count);
        rave_mut_unlock(tree);
        return -RAVE_ENOMEM;
      }

      prev->slots[prev_slot] = tree->root;
      rave_node_set_occ(prev, prev_slot);
      prev->count++;

      unsigned top_new_slot = (unsigned)(w_new - base);
      new_top->slots[top_new_slot] = rave_tag_leaf(lf);
      rave_node_set_occ(new_top, top_new_slot);
      new_top->count++;

      if (__builtin_expect(tree->has_tags, 0)) {
        const struct rave_node *old_root = rave_untag_node(tree->root);
        if (rave_node_any_tag(old_root, RAVE_TAG_0)) {
          for (unsigned i = 0; i < fresh_count; i++)
            rave_node_set_tag((struct rave_node *)fresh[i], RAVE_TAG_0,
                              fresh_slots[i]);
        }
        if (rave_node_any_tag(old_root, RAVE_TAG_1)) {
          for (unsigned i = 0; i < fresh_count; i++)
            rave_node_set_tag((struct rave_node *)fresh[i], RAVE_TAG_1,
                              fresh_slots[i]);
        }
      }

      for (unsigned i = 0; i < fresh_count; i++)
        rave_node_account_add(tree, (const struct rave_node *)fresh[i]);
      rave_leaf_account_add(tree);

      __atomic_store_n(&tree->root_shift, top_shift, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, new_prefix, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask, new_mask, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(new_top), __ATOMIC_RELEASE);
      tree->entries++;
      RAVE_STAT_INC(tree, root_grows);
      rave_mut_unlock(tree);
      return 0;
    } else {
      uint8_t needed = rave_required_bits(key);
      void *fresh[RAVE_MAX_DEPTH * 2u];
      unsigned fresh_count = 0;
      struct rave_node *wrap_head = NULL;
      struct rave_node *wrap_tail = NULL;

      if (!rave_alloc_fixed64_chain(tree, 0, needed, rave_tree_root_bits(tree),
                                    NULL,
                                    fresh, &fresh_count, &wrap_head,
                                    &wrap_tail)) {
        rave_free_allocated(tree, fresh, fresh_count);
        rave_mut_unlock(tree);
        return -RAVE_ENOMEM;
      }
      wrap_tail->slots[0] = tree->root;
      rave_node_set_occ(wrap_tail, 0);
      wrap_tail->count = 1;
      if (__builtin_expect(tree->has_tags, 0)) {
        const struct rave_node *old_root = rave_untag_node(tree->root);
        if (rave_node_any_tag(old_root, RAVE_TAG_0)) {
          for (unsigned i = 0; i < fresh_count; i++)
            rave_node_set_tag((struct rave_node *)fresh[i], RAVE_TAG_0, 0);
        }
        if (rave_node_any_tag(old_root, RAVE_TAG_1)) {
          for (unsigned i = 0; i < fresh_count; i++)
            rave_node_set_tag((struct rave_node *)fresh[i], RAVE_TAG_1, 0);
        }
      }

      struct rave_node *cur = wrap_head;
      for (;;) {
        unsigned slot = (unsigned)((key >> cur->shift) & cur->mask);
        if (cur->shift == 0) {
          cur->slots[slot] = value;
          rave_node_set_occ(cur, slot);
          cur->count++;
          break;
        }
        if (cur->slots[slot]) {
          cur = rave_untag_node(cur->slots[slot]);
          continue;
        }
        struct rave_node *sub = NULL;
        if (!rave_alloc_fixed64_chain(tree, key, cur->shift, 0, value, fresh,
                                      &fresh_count, &sub, NULL)) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        cur->slots[slot] = rave_tag_node(sub);
        rave_node_set_occ(cur, slot);
        cur->count++;
        break;
      }

      for (unsigned i = 0; i < fresh_count; i++)
        rave_node_account_add(tree, (const struct rave_node *)fresh[i]);

      __atomic_store_n(&tree->root_shift, rave_shift_for_bits(needed),
                       __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask,
                       rave_prefix_mask_for_bits(needed), __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(wrap_head), __ATOMIC_RELEASE);
      tree->entries++;
      RAVE_STAT_INC(tree, root_grows);
      rave_mut_unlock(tree);
      return 0;
    }
  }

  /* Case 4: Walk existing tree within root_bits. */
  struct rave_node *parent = NULL;
  unsigned parent_slot = 0;
  void *raw = tree->root;
  uint8_t shift = tree->root_shift;

  for (;;) {
    struct rave_node *node;
    unsigned rel;
    void *child_ptr;

    if (__builtin_expect(((uintptr_t)raw & RAVE_NARROW_TAG) == 0u, 1)) {
      node = (struct rave_node *)raw;
      rel = (unsigned)((key >> shift) & 0x3Fu);
      if (shift == 0) {
        if (__builtin_expect(node->slots[rel] != NULL, 0)) {
          rave_mut_unlock(tree);
          return -RAVE_EEXIST;
        }
        __atomic_store_n(&node->slots[rel], value, __ATOMIC_RELEASE);
        ((struct rave_node64 *)node)->occ |= (1ULL << rel);
        node->count++;
        if (node->cooldown > 0)
          node->cooldown--;
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      }
      child_ptr = node->slots[rel];
      if (__builtin_expect(child_ptr != NULL && !rave_is_leaf_ptr(child_ptr),
                           1)) {
        parent = node;
        parent_slot = rel;
        raw = child_ptr;
        shift = (uint8_t)(shift - 6u);
        continue;
      }
      if (node->cooldown > 0)
        node->cooldown--;
    } else {
      node = rave_untag_node(raw);
      if (node->cooldown > 0)
        node->cooldown--;

      uint8_t w = (uint8_t)((key >> shift) & 0x3Fu);
      rel = (unsigned)w - (unsigned)node->slot_base;

      /* Out-of-window slot in RAVE_NODE_4 / RAVE_NODE_16 -> promote node. */
      if (rel > node->mask) {
        enum rave_node_kind new_kind;
        uint8_t new_base;
        if (node->kind == RAVE_NODE_4 && (w >> 4) == (node->slot_base >> 4)) {
          new_kind = RAVE_NODE_16;
          new_base = (uint8_t)(node->slot_base & ~15u);
        } else {
          new_kind = RAVE_NODE_64;
          new_base = 0;
        }

        struct rave_leaf *lf = NULL;
        if (shift > 0) {
          lf = rave_leaf_alloc(tree, key, value);
          if (!lf) {
            rave_mut_unlock(tree);
            return -RAVE_ENOMEM;
          }
        }

        struct rave_node *grown =
            rave_node_alloc(tree, new_kind, shift, new_base);
        if (!grown) {
          if (lf)
            tree->allocator->free(lf, tree->allocator->context);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }

        uint64_t occ = rave_node_get_occ(node);
        while (occ) {
          unsigned i = (unsigned)__builtin_ctzll(occ);
          occ &= occ - 1ULL;
          unsigned dst_s = ((unsigned)node->slot_base + i) - (unsigned)new_base;
          grown->slots[dst_s] = node->slots[i];
          rave_node_set_occ(grown, dst_s);
          if (__builtin_expect(tree->has_tags, 0)) {
            if (rave_node_get_tag(node, RAVE_TAG_0, i))
              rave_node_set_tag(grown, RAVE_TAG_0, dst_s);
            if (rave_node_get_tag(node, RAVE_TAG_1, i))
              rave_node_set_tag(grown, RAVE_TAG_1, dst_s);
          }
        }

        unsigned new_s = (unsigned)w - (unsigned)new_base;
        if (shift == 0) {
          grown->slots[new_s] = value;
        } else {
          grown->slots[new_s] = rave_tag_leaf(lf);
          rave_leaf_account_add(tree);
        }
        rave_node_set_occ(grown, new_s);
        grown->count = (uint8_t)(node->count + 1u);
        rave_node_account_add(tree, grown);

        void *tagged_grown = rave_tag_node(grown);
        if (parent)
          __atomic_store_n(&parent->slots[parent_slot], tagged_grown,
                           __ATOMIC_RELEASE);
        else
          __atomic_store_n(&tree->root, tagged_grown, __ATOMIC_RELEASE);

        rave_node_account_sub(tree, node);
        rave_node_free_raw(tree, node);
        RAVE_STAT_INC(tree, merges);
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      }

      if (shift == 0) {
        if (node->slots[rel]) {
          rave_mut_unlock(tree);
          return -RAVE_EEXIST;
        }
        __atomic_store_n(&node->slots[rel], value, __ATOMIC_RELEASE);
        rave_node_set_occ(node, rel);
        node->count++;
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      }

      child_ptr = node->slots[rel];
      if (child_ptr && !rave_is_leaf_ptr(child_ptr)) {
        parent = node;
        parent_slot = rel;
        raw = child_ptr;
        shift = (uint8_t)(shift - 6u);
        continue;
      }
    }

    if (!child_ptr) {
      if (tree->mode == RAVE_MODE_ADR) {
        struct rave_leaf *lf = rave_leaf_alloc(tree, key, value);
        if (!lf) {
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        rave_leaf_account_add(tree);
        __atomic_store_n(&node->slots[rel], rave_tag_leaf(lf),
                         __ATOMIC_RELEASE);
        rave_node_set_occ(node, rel);
        node->count++;
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      } else {
        void *fresh[RAVE_MAX_DEPTH];
        unsigned fresh_count = 0;
        struct rave_node *branch = NULL;
        if (!rave_alloc_fixed64_chain(tree, key, shift, 0, value, fresh,
                                      &fresh_count, &branch, NULL)) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        for (unsigned i = 0; i < fresh_count; i++)
          rave_node_account_add(tree, (const struct rave_node *)fresh[i]);
        __atomic_store_n(&node->slots[rel], rave_tag_node(branch),
                         __ATOMIC_RELEASE);
        rave_node_set_occ(node, rel);
        node->count++;
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      }
    }

    {
      struct rave_leaf *lf1 = rave_untag_leaf(child_ptr);
      if (lf1->key == key) {
        rave_mut_unlock(tree);
        return -RAVE_EEXIST;
      }

      uint8_t div_bits = rave_required_bits(lf1->key ^ key);
      uint8_t div_shift = (div_bits == 64) ? 60u : (uint8_t)(div_bits - 6u);
      uint8_t w1 = (uint8_t)((lf1->key >> div_shift) & 0x3Fu);
      uint8_t w2 = (uint8_t)((key >> div_shift) & 0x3Fu);
      enum rave_node_kind dkind;
      uint8_t dbase;
      rave_choose_kind_for_pair(w1, w2, &dkind, &dbase);

      void *fresh[RAVE_MAX_DEPTH];
      unsigned fresh_slots[RAVE_MAX_DEPTH];
      unsigned fresh_count = 0;
      struct rave_node *chain_head = NULL;
      struct rave_node *chain_prev = NULL;
      unsigned chain_prev_slot = 0;

      for (int s = (int)shift - 6; s > (int)div_shift; s -= 6) {
        uint8_t w_c = (uint8_t)((lf1->key >> s) & 0x3Fu);
        uint8_t b_c = (uint8_t)(w_c & ~3u);
        struct rave_node *n4 =
            rave_node_alloc(tree, RAVE_NODE_4, (uint8_t)s, b_c);
        if (!n4) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        unsigned cslot = (unsigned)(w_c - b_c);
        if (!chain_head)
          chain_head = n4;
        if (chain_prev) {
          chain_prev->slots[chain_prev_slot] = rave_tag_node(n4);
          rave_node_set_occ(chain_prev, chain_prev_slot);
          chain_prev->count = 1;
        }
        fresh[fresh_count] = n4;
        fresh_slots[fresh_count] = cslot;
        fresh_count++;
        chain_prev = n4;
        chain_prev_slot = cslot;
      }

      struct rave_node *div_node =
          rave_node_alloc(tree, dkind, div_shift, dbase);
      if (!div_node) {
        rave_free_allocated(tree, fresh, fresh_count);
        rave_mut_unlock(tree);
        return -RAVE_ENOMEM;
      }
      if (!chain_head)
        chain_head = div_node;
      if (chain_prev) {
        chain_prev->slots[chain_prev_slot] = rave_tag_node(div_node);
        rave_node_set_occ(chain_prev, chain_prev_slot);
        chain_prev->count = 1;
      }
      unsigned s1 = (unsigned)(w1 - dbase);
      unsigned s2 = (unsigned)(w2 - dbase);
      fresh[fresh_count] = div_node;
      fresh_slots[fresh_count] = s1;
      fresh_count++;

      if (div_shift == 0) {
        div_node->slots[s1] = lf1->value;
        div_node->slots[s2] = value;
        rave_node_set_occ(div_node, s1);
        rave_node_set_occ(div_node, s2);
        div_node->count = 2;

        if (__builtin_expect(lf1->tags != 0, 0)) {
          for (unsigned t = 0; t < RAVE_NUM_TAGS; t++) {
            if (lf1->tags & (1u << t)) {
              for (unsigned i = 0; i < fresh_count; i++)
                rave_node_set_tag((struct rave_node *)fresh[i], t,
                                  fresh_slots[i]);
            }
          }
        }

        for (unsigned i = 0; i < fresh_count; i++)
          rave_node_account_add(tree, (const struct rave_node *)fresh[i]);

        __atomic_store_n(&node->slots[rel], rave_tag_node(chain_head),
                         __ATOMIC_RELEASE);
        rave_leaf_account_sub(tree);
        rave_node_free_raw(tree, lf1);
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      } else {
        struct rave_leaf *lf2 = rave_leaf_alloc(tree, key, value);
        if (!lf2) {
          rave_free_allocated(tree, fresh, fresh_count);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        div_node->slots[s1] = rave_tag_leaf(lf1);
        div_node->slots[s2] = rave_tag_leaf(lf2);
        rave_node_set_occ(div_node, s1);
        rave_node_set_occ(div_node, s2);
        div_node->count = 2;

        if (__builtin_expect(lf1->tags != 0, 0)) {
          for (unsigned t = 0; t < RAVE_NUM_TAGS; t++) {
            if (lf1->tags & (1u << t)) {
              for (unsigned i = 0; i < fresh_count; i++)
                rave_node_set_tag((struct rave_node *)fresh[i], t,
                                  fresh_slots[i]);
            }
          }
        }

        for (unsigned i = 0; i < fresh_count; i++)
          rave_node_account_add(tree, (const struct rave_node *)fresh[i]);
        rave_leaf_account_add(tree);

        __atomic_store_n(&node->slots[rel], rave_tag_node(chain_head),
                         __ATOMIC_RELEASE);
        tree->entries++;
        rave_mut_unlock(tree);
        return 0;
      }
    }
  }
}

/* ── Replace ───────────────────────────────────────────────────────────── */

void *rave_replace(struct rave_tree *tree, uint64_t key, void *value) {
  if (!tree || !value)
    return NULL;
  rave_mut_lock(tree);
  if (tree->inline_active) {
    if (key == tree->inline_key) {
      void *old = tree->inline_val;
      __atomic_store_n(&tree->inline_val, value, __ATOMIC_RELEASE);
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
  uint8_t shift = tree->root_shift;
  for (;;) {
    struct rave_node *node;
    unsigned slot;
    if (__builtin_expect(((uintptr_t)raw & RAVE_NARROW_TAG) == 0u, 1)) {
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
      if (entry)
        __atomic_store_n(&node->slots[slot], value, __ATOMIC_RELEASE);
      rave_mut_unlock(tree);
      return entry;
    }
    if (!entry) {
      rave_mut_unlock(tree);
      return NULL;
    }
    if (rave_is_leaf_ptr(entry)) {
      struct rave_leaf *lf = rave_untag_leaf(entry);
      void *old = NULL;
      if (lf->key == key) {
        old = lf->value;
        __atomic_store_n(&lf->value, value, __ATOMIC_RELEASE);
      }
      rave_mut_unlock(tree);
      return old;
    }
    raw = entry;
    shift = (uint8_t)(shift - 6u);
  }
}
