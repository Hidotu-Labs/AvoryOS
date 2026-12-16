#include "rave_tree.h"

#ifdef RAVE_HOST_TEST
#include <string.h>
#else
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#endif

#define RAVE_ENOMEM 12
#define RAVE_EEXIST 17
#define RAVE_EINVAL 22
#define RAVE_LEAF_TAG 1ULL
#define RAVE_NARROW_TAG 2ULL

/* ── Platform Allocator & Pointer Validation ────────────────────────────── */

#ifndef RAVE_HOST_TEST
static void *rave_default_alloc(size_t size, void *context) {
  (void)context;
  return kmalloc(size);
}

static void rave_default_free(void *ptr, void *context) {
  (void)context;
  kfree(ptr);
}

static inline bool rave_ptr_is_node(const void *ptr) {
  if (!ptr || ((uint64_t)(uintptr_t)ptr & (sizeof(void *) - 1)) != 0)
    return false;
  return pmm_kernel_ptr_is_managed(ptr);
}

static inline bool rave_ptr_is_node_aligned(const void *ptr) {
  return ptr != NULL && pmm_kernel_ptr_is_managed(ptr);
}
#else
static void *rave_default_alloc(size_t size, void *context) {
  (void)context;
  return host_kmalloc(size);
}

static void rave_default_free(void *ptr, void *context) {
  (void)context;
  host_kfree(ptr);
}

static inline bool rave_ptr_is_node(const void *ptr) {
  return ptr != NULL && (((uintptr_t)ptr & (sizeof(void *) - 1)) == 0);
}

static inline bool rave_ptr_is_node_aligned(const void *ptr) {
  return ptr != NULL;
}
#endif

static inline void rave_mut_lock(struct rave_tree *tree) {
  spinlock_acquire(&tree->lock);
  __atomic_store_n(&tree->seq, tree->seq + 1u, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void rave_mut_unlock(struct rave_tree *tree) {
  __atomic_store_n(&tree->seq, tree->seq + 1u, __ATOMIC_RELEASE);
  spinlock_release(&tree->lock);
}

/* ── Folded Leaf & Bit Helpers ──────────────────────────────────────────── */

static inline bool rave_is_leaf_ptr(const void *ptr) {
  return ((uintptr_t)ptr & RAVE_LEAF_TAG) != 0;
}

static inline struct rave_leaf *rave_untag_leaf(const void *ptr) {
  return (struct rave_leaf *)((uintptr_t)ptr & ~(uintptr_t)RAVE_LEAF_TAG);
}

static inline void *rave_tag_leaf(const struct rave_leaf *lf) {
  return (void *)((uintptr_t)lf | (uintptr_t)RAVE_LEAF_TAG);
}

static inline bool rave_is_narrow_ptr(const void *ptr) {
  return ((uintptr_t)ptr & RAVE_NARROW_TAG) != 0;
}

static inline struct rave_node *rave_untag_node(const void *ptr) {
  return (struct rave_node *)((uintptr_t)ptr & ~(uintptr_t)RAVE_NARROW_TAG);
}

static inline void *rave_tag_node(const struct rave_node *node) {
  if (!node)
    return NULL;
  return (node->kind == RAVE_NODE_64)
             ? (void *)node
             : (void *)((uintptr_t)node | (uintptr_t)RAVE_NARROW_TAG);
}

static inline uint8_t rave_shift_for_bits(uint8_t bits) {
  return (bits == 64) ? 60u : (uint8_t)(bits - 6u);
}

static inline uint8_t rave_required_bits(uint64_t key) {
  static const uint8_t bit_to_window[64] = {
      6,  6,  6,  6,  6,  6,  12, 12, 12, 12, 12, 12, 18, 18, 18, 18,
      18, 18, 24, 24, 24, 24, 24, 24, 30, 30, 30, 30, 30, 30, 36, 36,
      36, 36, 36, 36, 42, 42, 42, 42, 42, 42, 48, 48, 48, 48, 48, 48,
      54, 54, 54, 54, 54, 54, 60, 60, 60, 60, 60, 60, 64, 64, 64, 64};
  if (key == 0)
    return 6;
  return bit_to_window[63u - (unsigned)__builtin_clzll(key)];
}

static inline uint64_t rave_prefix_mask_for_bits(uint8_t bits) {
  if (bits >= 64)
    return 0ULL;
  return ~((1ULL << bits) - 1ULL);
}

static inline unsigned rave_fanout(const struct rave_node *node) {
  return (unsigned)node->mask + 1u;
}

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

static struct rave_node *rave_node_alloc(struct rave_tree *tree,
                                         enum rave_node_kind kind,
                                         uint8_t shift, uint8_t slot_base) {
  size_t sz = rave_node_sizeof(kind);
  struct rave_node *node =
      (struct rave_node *)tree->allocator.alloc(sz, tree->allocator.context);
  if (!node)
    return NULL;
  memset(node, 0, sz);
  node->shift = shift;
  node->slot_base = slot_base;
  node->mask = (kind == RAVE_NODE_4)    ? 0x03u
               : (kind == RAVE_NODE_16) ? 0x0Fu
                                        : 0x3Fu;
  node->kind = (uint8_t)kind;
  node->cooldown = tree->policy.cooldown_writes;
  return node;
}

static struct rave_leaf *rave_leaf_alloc(struct rave_tree *tree, uint64_t key,
                                         void *value) {
  struct rave_leaf *lf = (struct rave_leaf *)tree->allocator.alloc(
      sizeof(*lf), tree->allocator.context);
  if (!lf)
    return NULL;
  memset(lf, 0, sizeof(*lf));
  lf->key = key;
  lf->value = value;
  return lf;
}

static inline void rave_node_account_add(struct rave_tree *tree,
                                         const struct rave_node *node) {
  tree->nodes++;
  if (node->kind == RAVE_NODE_4)
    tree->nodes_4++;
  else if (node->kind == RAVE_NODE_16)
    tree->nodes_16++;
  else
    tree->nodes_64++;
}

static inline void rave_node_account_sub(struct rave_tree *tree,
                                         const struct rave_node *node) {
  tree->nodes--;
  if (node->kind == RAVE_NODE_4)
    tree->nodes_4--;
  else if (node->kind == RAVE_NODE_16)
    tree->nodes_16--;
  else
    tree->nodes_64--;
}

static inline void rave_leaf_account_add(struct rave_tree *tree) {
  tree->nodes++;
  tree->nodes_4++;
}

static inline void rave_leaf_account_sub(struct rave_tree *tree) {
  tree->nodes--;
  tree->nodes_4--;
}

static inline void rave_node_free_raw(struct rave_tree *tree, void *node) {
  if (!node)
    return;
  if (tree->deferred_free) {
    tree->deferred_free(node, tree->deferred_free_context);
    return;
  }
  tree->allocator.free(node, tree->allocator.context);
}

static void rave_free_allocated(struct rave_tree *tree, void **objs,
                                unsigned count) {
  while (count) {
    void *p = objs[--count];
    if (p)
      tree->allocator.free(p, tree->allocator.context);
  }
}

/* ── Occupancy & Tag Bit Helpers ────────────────────────────────────────── */

static inline uint64_t rave_node_get_occ(const struct rave_node *node) {
  if (node->kind == RAVE_NODE_4)
    return (uint64_t)(node->flags & 0x0Fu);
  if (node->kind == RAVE_NODE_16)
    return (uint64_t)((const struct rave_node16 *)node)->occ;
  return ((const struct rave_node64 *)node)->occ;
}

static inline void rave_node_set_occ(struct rave_node *node, unsigned slot) {
  if (node->kind == RAVE_NODE_4)
    node->flags |= (uint8_t)(1u << slot);
  else if (node->kind == RAVE_NODE_16)
    ((struct rave_node16 *)node)->occ |= (uint16_t)(1u << slot);
  else
    ((struct rave_node64 *)node)->occ |= (1ULL << slot);
}

static inline void rave_node_clear_occ(struct rave_node *node, unsigned slot) {
  if (node->kind == RAVE_NODE_4)
    node->flags &= (uint8_t)~(1u << slot);
  else if (node->kind == RAVE_NODE_16)
    ((struct rave_node16 *)node)->occ &= (uint16_t)~(1u << slot);
  else
    ((struct rave_node64 *)node)->occ &= ~(1ULL << slot);
}

static inline bool rave_node_get_tag(const struct rave_node *node, unsigned tag,
                                     unsigned slot) {
  if (tag >= RAVE_NUM_TAGS)
    return false;
  if (node->kind == RAVE_NODE_4)
    return ((node->tag4 >> (tag * 4u + slot)) & 1u) != 0;
  if (node->kind == RAVE_NODE_16)
    return ((((const struct rave_node16 *)node)->tags[tag] >> slot) & 1u) != 0;
  return ((((const struct rave_node64 *)node)->tags[tag] >> slot) & 1ULL) != 0;
}

static inline void rave_node_set_tag(struct rave_node *node, unsigned tag,
                                     unsigned slot) {
  if (tag >= RAVE_NUM_TAGS)
    return;
  if (node->kind == RAVE_NODE_4)
    node->tag4 |= (uint8_t)(1u << (tag * 4u + slot));
  else if (node->kind == RAVE_NODE_16)
    ((struct rave_node16 *)node)->tags[tag] |= (uint16_t)(1u << slot);
  else
    ((struct rave_node64 *)node)->tags[tag] |= (1ULL << slot);
}

static inline void rave_node_clear_tag(struct rave_node *node, unsigned tag,
                                       unsigned slot) {
  if (tag >= RAVE_NUM_TAGS)
    return;
  if (node->kind == RAVE_NODE_4)
    node->tag4 &= (uint8_t)~(1u << (tag * 4u + slot));
  else if (node->kind == RAVE_NODE_16)
    ((struct rave_node16 *)node)->tags[tag] &= (uint16_t)~(1u << slot);
  else
    ((struct rave_node64 *)node)->tags[tag] &= ~(1ULL << slot);
}

static inline uint64_t rave_node_get_tag_mask(const struct rave_node *node,
                                              unsigned tag) {
  if (tag >= RAVE_NUM_TAGS)
    return 0;
  if (node->kind == RAVE_NODE_4)
    return (uint64_t)((node->tag4 >> (tag * 4u)) & 0x0Fu);
  if (node->kind == RAVE_NODE_16)
    return (uint64_t)((const struct rave_node16 *)node)->tags[tag];
  return ((const struct rave_node64 *)node)->tags[tag];
}

static inline bool rave_node_any_tag(const struct rave_node *node,
                                     unsigned tag) {
  return rave_node_get_tag_mask(node, tag) != 0;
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
    tree->allocator = *allocator;
  else {
    tree->allocator.alloc = rave_default_alloc;
    tree->allocator.free = rave_default_free;
  }
  tree->mode = (uint8_t)mode;
  if (policy)
    tree->policy = *policy;
  else
    rave_default_policy(&tree->policy);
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

/* ── Fixed-64 Construction Helper (RAVE_MODE_FIXED64) ──────────────────── */

static bool rave_alloc_fixed64_chain(struct rave_tree *tree, uint64_t key,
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
          tree->allocator.free(new_root, tree->allocator.context);
          rave_mut_unlock(tree);
          return -RAVE_ENOMEM;
        }
        struct rave_leaf *lf2 = rave_leaf_alloc(tree, key, value);
        if (!lf2) {
          tree->allocator.free(lf1, tree->allocator.context);
          tree->allocator.free(new_root, tree->allocator.context);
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

      __atomic_store_n(&tree->root_bits, top_bits, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_shift, top_shift, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, prefix, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask, p_mask, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(new_root), __ATOMIC_RELEASE);
      __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      tree->entries = 2;
      tree->root_grows++;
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

      __atomic_store_n(&tree->root_bits, top_bits, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_shift, rave_shift_for_bits(top_bits),
                       __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask,
                       rave_prefix_mask_for_bits(top_bits), __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(new_root), __ATOMIC_RELEASE);
      __atomic_store_n(&tree->inline_active, 0, __ATOMIC_RELEASE);
      tree->entries = 2;
      tree->root_grows++;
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
      uint8_t old_root_shift =
          (tree->root_bits == 64) ? 60u : (uint8_t)(tree->root_bits - 6u);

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

      __atomic_store_n(&tree->root_bits, needed, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_shift, top_shift, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, new_prefix, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask, new_mask, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(new_top), __ATOMIC_RELEASE);
      tree->entries++;
      tree->root_grows++;
      rave_mut_unlock(tree);
      return 0;
    } else {
      uint8_t needed = rave_required_bits(key);
      void *fresh[RAVE_MAX_DEPTH * 2u];
      unsigned fresh_count = 0;
      struct rave_node *wrap_head = NULL;
      struct rave_node *wrap_tail = NULL;

      if (!rave_alloc_fixed64_chain(tree, 0, needed, tree->root_bits, NULL,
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

      __atomic_store_n(&tree->root_bits, needed, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_shift, rave_shift_for_bits(needed),
                       __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix, 0ULL, __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root_prefix_mask,
                       rave_prefix_mask_for_bits(needed), __ATOMIC_RELAXED);
      __atomic_store_n(&tree->root, rave_tag_node(wrap_head), __ATOMIC_RELEASE);
      tree->entries++;
      tree->root_grows++;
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
            tree->allocator.free(lf, tree->allocator.context);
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
        tree->merges++;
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
  __atomic_store_n(&tree->root_bits, 0, __ATOMIC_RELAXED);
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
  tree->root_shrinks++;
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

    __atomic_store_n(&tree->root_bits, new_bits, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_shift, rave_shift_for_bits(new_bits),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_prefix, new_prefix, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root_prefix_mask, new_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&tree->root, child, __ATOMIC_RELEASE);
    rave_node_account_sub(tree, n0);
    rave_node_free_raw(tree, n0);
    tree->root_shrinks++;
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
    n64->cooldown = tree->policy.cooldown_writes;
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
  tree->splits++;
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
    __atomic_store_n(&tree->root_bits, 0, __ATOMIC_RELAXED);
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
  tree->root_bits = 0;
  tree->root_shift = 0;
  tree->root_prefix = 0;
  tree->root_prefix_mask = 0;
  tree->has_tags = 0;
  tree->entries = 0;
  tree->nodes = 0;
  tree->nodes_4 = 0;
  tree->nodes_16 = 0;
  tree->nodes_64 = 0;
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
        __atomic_store_n(&tree->root_bits, top_bits, __ATOMIC_RELAXED);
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
        __atomic_store_n(&tree->root_bits, top_bits, __ATOMIC_RELAXED);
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
            tree->nodes_4 == 0 && tree->nodes_16 == 0 && tree->nodes_64 == 0 &&
            tree->root_bits == 0 && tree->root_shift == 0 &&
            tree->root_prefix == 0 && tree->root_prefix_mask == 0;
  } else if (tree->inline_active) {
    valid = tree->entries == 1 && !tree->root && tree->inline_val != NULL &&
            tree->nodes == 0 && tree->nodes_4 == 0 && tree->nodes_16 == 0 &&
            tree->nodes_64 == 0 && tree->root_bits == 0 &&
            tree->root_shift == 0 && tree->root_prefix == 0 &&
            tree->root_prefix_mask == 0;
  } else if (tree->root &&
             (tree->root_bits == 64 ||
              (tree->root_bits >= 6 && tree->root_bits <= 60 &&
               (tree->root_bits % 6) == 0)) &&
             tree->root_shift == rave_shift_for_bits(tree->root_bits) &&
             tree->root_prefix_mask ==
                 rave_prefix_mask_for_bits(tree->root_bits) &&
             (tree->root_prefix & ~tree->root_prefix_mask) == 0) {
    uint64_t nodes = 0, n4 = 0, n16 = 0, n64 = 0, entries = 0;
    uint8_t max_depth = 0;
    bool t0 = false, t1 = false;
    uint8_t top_shift = tree->root_shift;
    valid = rave_validate_node(tree->root, top_shift, tree->root_prefix, 1,
                               &nodes, &n4, &n16, &n64, &entries, &max_depth,
                               &t0, &t1) &&
            nodes == tree->nodes && n4 == tree->nodes_4 &&
            n16 == tree->nodes_16 && n64 == tree->nodes_64 &&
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
  stats->nodes_4 = tree->nodes_4;
  stats->nodes_16 = tree->nodes_16;
  stats->nodes_64 = tree->nodes_64;
  stats->splits = tree->splits;
  stats->merges = tree->merges;
  stats->root_grows = tree->root_grows;
  stats->root_shrinks = tree->root_shrinks;
  stats->root_bits = tree->root_bits;
  stats->inline_active = tree->inline_active != 0;
  stats->max_depth =
      tree->root ? rave_compute_max_depth(rave_untag_node(tree->root)) : 0;
  spinlock_release(&mutable->lock);
}
