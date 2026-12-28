#include "rave_tree_internal.h"

static inline bool rave_is_narrow_ptr(const void *ptr) {
  return ((uintptr_t)ptr & RAVE_NARROW_TAG) != 0;
}

static inline unsigned rave_first_tagged_from(const struct rave_node *node,
                                              unsigned tag,
                                              unsigned start_slot) {
  unsigned fan = rave_fanout(node);
  if (start_slot >= fan)
    return fan;
  uint64_t mask =
      (rave_node_get_occ(node) & rave_node_get_tag_mask(node, tag)) &
      (~0ULL << start_slot);
  return mask ? (unsigned)__builtin_ctzll(mask) : fan;
}

void *rave_find_next_tagged(struct rave_tree *tree, uint64_t *key_in_out,
                            unsigned tag) {
  if (!tree || !key_in_out || tag >= RAVE_NUM_TAGS)
    return NULL;
  spinlock_acquire(&tree->lock);
  if (tree->inline_active || !tree->root || !tree->has_tags) {
    spinlock_release(&tree->lock);
    return NULL;
  }

  uint64_t target = *key_in_out;
  uint64_t r_prefix = tree->root_prefix;
  uint64_t r_mask = tree->root_prefix_mask;
  if ((target & r_mask) > r_prefix) {
    spinlock_release(&tree->lock);
    return NULL;
  }
  bool bounded = ((target & r_mask) == r_prefix);

  struct rave_cursor_frame path[RAVE_MAX_DEPTH];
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

    unsigned slot = rave_first_tagged_from(node, tag, start_slot);
    while (slot < fan) {
      void *entry = node->slots[slot];
      if (node->shift > 0 && rave_is_leaf_ptr(entry)) {
        const struct rave_leaf *lf = rave_untag_leaf(entry);
        if (!bounded || lf->key >= target) {
          *key_in_out = lf->key;
          void *val = lf->value;
          spinlock_release(&tree->lock);
          return val;
        }
        slot = rave_first_tagged_from(node, tag, slot + 1u);
        bounded = false;
        continue;
      }
      break;
    }

    if (slot < fan) {
      path[d].node = node;
      path[d].slot = (uint8_t)slot;
      d++;
      if (node->shift == 0) {
        uint64_t found_key = r_prefix;
        for (unsigned i = 0; i < d; i++) {
          unsigned abs_s =
              (unsigned)path[i].node->slot_base + (unsigned)path[i].slot;
          found_key |= ((uint64_t)abs_s << path[i].node->shift);
        }
        void *val = node->slots[slot];
        *key_in_out = found_key;
        spinlock_release(&tree->lock);
        return val;
      }
      if (slot > start_slot ||
          (bounded && ((unsigned)((target >> node->shift) & 0x3Fu) <
                       (unsigned)node->slot_base))) {
        bounded = false;
      }
      node = rave_untag_node(node->slots[slot]);
      continue;
    }

    bounded = false;
    for (;;) {
      if (d == 0) {
        spinlock_release(&tree->lock);
        return NULL;
      }
      d--;
      const struct rave_node *anc = path[d].node;
      unsigned afan = rave_fanout(anc);
      unsigned next_s =
          rave_first_tagged_from(anc, tag, (unsigned)path[d].slot + 1u);
      if (next_s < afan) {
        void *entry = anc->slots[next_s];
        if (anc->shift > 0 && rave_is_leaf_ptr(entry)) {
          const struct rave_leaf *lf = rave_untag_leaf(entry);
          *key_in_out = lf->key;
          void *val = lf->value;
          spinlock_release(&tree->lock);
          return val;
        }
        path[d].slot = (uint8_t)next_s;
        d++;
        node = rave_untag_node(entry);
        break;
      }
    }
  }
}

/* ── Validation & Stats ────────────────────────────────────────────────── */

static bool rave_validate_node(const void *raw_node,
                               uint8_t expected_shift, uint64_t node_prefix,
                               uint8_t depth, uint64_t *nodes, uint64_t *n4,
                               uint64_t *n16, uint64_t *n64, uint64_t *entries,
                               uint8_t *max_depth, bool *tag0_any,
                               bool *tag1_any) {
  if (!raw_node || rave_is_leaf_ptr(raw_node))
    return false;
  const struct rave_node *node = rave_untag_node(raw_node);
  if (!rave_ptr_is_node(node))
    return false;
  if (depth > RAVE_MAX_DEPTH)
    return false;
  if (depth > *max_depth)
    *max_depth = depth;
  if (node->shift != expected_shift || node->shift > 60 ||
      (node->shift % 6u) != 0)
    return false;

  if (rave_is_narrow_ptr(raw_node) != (node->kind != RAVE_NODE_64))
    return false;

  if (node->kind == RAVE_NODE_4) {
    if (node->mask != 0x03 || (node->slot_base & 3u) != 0 ||
        node->slot_base > 60)
      return false;
    if (node->shift == 60 && node->slot_base > 12)
      return false;
    (*n4)++;
  } else if (node->kind == RAVE_NODE_16) {
    if (node->mask != 0x0F || (node->slot_base & 15u) != 0 ||
        node->slot_base > 48)
      return false;
    if (node->shift == 60 && node->slot_base != 0)
      return false;
    (*n16)++;
  } else if (node->kind == RAVE_NODE_64) {
    if (node->mask != 0x3F || node->slot_base != 0 || node->shift >= 60)
      return false;
    (*n64)++;
  } else {
    return false;
  }

  unsigned fan = rave_fanout(node);
  unsigned count = 0;
  bool any0 = false, any1 = false;
  uint64_t occ = rave_node_get_occ(node);
  uint64_t calc_occ = 0;

  for (unsigned i = 0; i < fan; i++) {
    void *entry = node->slots[i];
    if (!entry) {
      if (rave_node_get_tag(node, RAVE_TAG_0, i) ||
          rave_node_get_tag(node, RAVE_TAG_1, i))
        return false;
      continue;
    }
    count++;
    calc_occ |= (1ULL << i);
    uint64_t child_prefix =
        node_prefix |
        ((uint64_t)((unsigned)node->slot_base + i) << node->shift);
    if (node->shift == 0) {
      (*entries)++;
      if (rave_node_get_tag(node, RAVE_TAG_0, i))
        any0 = true;
      if (rave_node_get_tag(node, RAVE_TAG_1, i))
        any1 = true;
    } else if (rave_is_leaf_ptr(entry)) {
      const struct rave_leaf *lf = rave_untag_leaf(entry);
      if (!rave_ptr_is_node(lf) || !lf->value)
        return false;
      uint64_t slot_mask = ~((1ULL << node->shift) - 1ULL);
      if ((lf->key & slot_mask) != child_prefix)
        return false;
      if ((uint8_t)(depth + 1u) > *max_depth)
        *max_depth = (uint8_t)(depth + 1u);
      (*nodes)++;
      (*n4)++;
      (*entries)++;
      bool l0 = (lf->tags & (1u << RAVE_TAG_0)) != 0;
      bool l1 = (lf->tags & (1u << RAVE_TAG_1)) != 0;
      if (l0 != rave_node_get_tag(node, RAVE_TAG_0, i))
        return false;
      if (l1 != rave_node_get_tag(node, RAVE_TAG_1, i))
        return false;
      any0 |= l0;
      any1 |= l1;
    } else {
      bool c_any0 = false, c_any1 = false;
      if (!rave_validate_node(entry, (uint8_t)(node->shift - 6u), child_prefix,
                              (uint8_t)(depth + 1u), nodes, n4, n16, n64,
                              entries, max_depth, &c_any0, &c_any1))
        return false;
      if (c_any0 != rave_node_get_tag(node, RAVE_TAG_0, i))
        return false;
      if (c_any1 != rave_node_get_tag(node, RAVE_TAG_1, i))
        return false;
      any0 |= c_any0;
      any1 |= c_any1;
    }
  }

  (*nodes)++;
  *tag0_any = any0;
  *tag1_any = any1;
  return occ == calc_occ && count == node->count && count != 0;
}

bool rave_validate(const struct rave_tree *tree) {
  if (!tree)
    return false;
  struct rave_tree *mutable = (struct rave_tree *)tree;
  spinlock_acquire(&mutable->lock);
  bool valid = false;

  if (tree->entries == 0) {
    valid = !tree->inline_active && !tree->root && tree->nodes == 0 &&
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
            tree->nodes_4 == 0 && tree->nodes_16 == 0 && tree->nodes_64 == 0 &&
#endif
            rave_tree_root_bits(tree) == 0 && tree->root_shift == 0 &&
            tree->root_prefix == 0 && tree->root_prefix_mask == 0;
  } else if (tree->inline_active) {
    valid = tree->entries == 1 && !tree->root && tree->inline_val != NULL &&
            tree->nodes == 0 &&
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
            tree->nodes_4 == 0 && tree->nodes_16 == 0 && tree->nodes_64 == 0 &&
#endif
            rave_tree_root_bits(tree) == 0 &&
            tree->root_shift == 0 && tree->root_prefix == 0 &&
            tree->root_prefix_mask == 0;
  } else if (tree->root &&
             (rave_tree_root_bits(tree) == 64 ||
              (rave_tree_root_bits(tree) >= 6 &&
               rave_tree_root_bits(tree) <= 60 &&
               (rave_tree_root_bits(tree) % 6) == 0)) &&
             tree->root_shift ==
                 rave_shift_for_bits(rave_tree_root_bits(tree)) &&
             tree->root_prefix_mask ==
                 rave_prefix_mask_for_bits(rave_tree_root_bits(tree)) &&
             (tree->root_prefix & ~tree->root_prefix_mask) == 0) {
    uint64_t nodes = 0, n4 = 0, n16 = 0, n64 = 0, entries = 0;
    uint8_t max_depth = 0;
    bool t0 = false, t1 = false;
    uint8_t top_shift = tree->root_shift;
    valid = rave_validate_node(tree->root, top_shift, tree->root_prefix, 1,
                               &nodes, &n4, &n16, &n64, &entries, &max_depth,
                               &t0, &t1) &&
            nodes == tree->nodes &&
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
            n4 == tree->nodes_4 &&
            n16 == tree->nodes_16 && n64 == tree->nodes_64 &&
#endif
            entries == tree->entries;
  }

  spinlock_release(&mutable->lock);
  return valid;
}

static uint8_t rave_compute_max_depth(const struct rave_node *node) {
  if (!node)
    return 0;
  if (node->shift == 0)
    return 1;
  uint8_t best = 0;
  uint64_t occ = rave_node_get_occ(node);
  while (occ) {
    unsigned i = (unsigned)__builtin_ctzll(occ);
    occ &= occ - 1ULL;
    void *entry = node->slots[i];
    if (!entry)
      continue;
    uint8_t cd = rave_is_leaf_ptr(entry)
                     ? 1u
                     : rave_compute_max_depth(rave_untag_node(entry));
    if (cd > best)
      best = cd;
  }
  return (uint8_t)(best + 1u);
}

void rave_get_stats(const struct rave_tree *tree, struct rave_stats *stats) {
  if (!tree || !stats)
    return;
  struct rave_tree *mutable = (struct rave_tree *)tree;
  spinlock_acquire(&mutable->lock);
  stats->entries = tree->entries;
  stats->nodes = tree->nodes;
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
  stats->nodes_4 = tree->nodes_4;
  stats->nodes_16 = tree->nodes_16;
  stats->nodes_64 = tree->nodes_64;
  stats->splits = tree->splits;
  stats->merges = tree->merges;
  stats->root_grows = tree->root_grows;
  stats->root_shrinks = tree->root_shrinks;
#else
  stats->nodes_4 = 0;
  stats->nodes_16 = 0;
  stats->nodes_64 = 0;
  stats->splits = 0;
  stats->merges = 0;
  stats->root_grows = 0;
  stats->root_shrinks = 0;
#endif
  stats->root_bits = rave_tree_root_bits(tree);
  stats->inline_active = tree->inline_active != 0;
  stats->max_depth =
      tree->root ? rave_compute_max_depth(rave_untag_node(tree->root)) : 0;
  spinlock_release(&mutable->lock);
}
