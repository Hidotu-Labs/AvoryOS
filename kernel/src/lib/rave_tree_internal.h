/* Shared by rave_tree.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_LIB_RAVE_TREE_INTERNAL_H
#define SRC_LIB_RAVE_TREE_INTERNAL_H

#include "rave_tree.h"
#ifdef RAVE_HOST_TEST
#include <string.h>
#else
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#endif

#define RAVE_ENOMEM 12
#define RAVE_EINVAL 22
#define RAVE_LEAF_TAG 1ULL
#define RAVE_NARROW_TAG 2ULL

#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
#define RAVE_STAT_INC(tree, field) ((tree)->field++)
#define RAVE_STAT_DEC(tree, field) ((tree)->field--)
#else
#define RAVE_STAT_INC(tree, field) ((void)0)
#define RAVE_STAT_DEC(tree, field) ((void)0)
#endif

struct rave_node *rave_node_alloc(struct rave_tree *tree,
                                         enum rave_node_kind kind,
                                         uint8_t shift, uint8_t slot_base);
bool rave_alloc_fixed64_chain(struct rave_tree *tree, uint64_t key,
                                     uint8_t top_bits, uint8_t stop_bits,
                                     void *leaf_val, void **fresh,
                                     unsigned *fresh_count,
                                     struct rave_node **head_out,
                                     struct rave_node **tail_out);

/* ── Platform Allocator & Pointer Validation ────────────────────────────── */

#ifndef RAVE_HOST_TEST
static inline void *rave_default_alloc(size_t size, void *context) {
  (void)context;
  return kmalloc(size);
}

static inline void rave_default_free(void *ptr, void *context) {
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
static inline void *rave_default_alloc(size_t size, void *context) {
  (void)context;
  return host_kmalloc(size);
}

static inline void rave_default_free(void *ptr, void *context) {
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

static inline uint8_t rave_tree_root_bits(const struct rave_tree *tree) {
  if (!tree->root)
    return 0;
  return (tree->root_shift == 60u) ? 64u : (uint8_t)(tree->root_shift + 6u);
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

static inline void rave_node_account_add(struct rave_tree *tree,
                                         const struct rave_node *node) {
  tree->nodes++;
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
  if (node->kind == RAVE_NODE_4)
    tree->nodes_4++;
  else if (node->kind == RAVE_NODE_16)
    tree->nodes_16++;
  else
    tree->nodes_64++;
#else
  (void)node;
#endif
}

static inline void rave_node_account_sub(struct rave_tree *tree,
                                         const struct rave_node *node) {
  tree->nodes--;
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
  if (node->kind == RAVE_NODE_4)
    tree->nodes_4--;
  else if (node->kind == RAVE_NODE_16)
    tree->nodes_16--;
  else
    tree->nodes_64--;
#else
  (void)node;
#endif
}

static inline void rave_leaf_account_sub(struct rave_tree *tree) {
  tree->nodes--;
  RAVE_STAT_DEC(tree, nodes_4);
}

static inline void rave_node_free_raw(struct rave_tree *tree, void *node) {
  if (!node)
    return;
  if (tree->deferred_free) {
    tree->deferred_free(node, tree->deferred_free_context);
    return;
  }
  tree->allocator->free(node, tree->allocator->context);
}

static inline void rave_free_allocated(struct rave_tree *tree, void **objs,
                                unsigned count) {
  while (count) {
    void *p = objs[--count];
    if (p)
      tree->allocator->free(p, tree->allocator->context);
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

#endif
