#ifndef LIB_RAVE_TREE_H
#define LIB_RAVE_TREE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef RAVE_HOST_TEST
#include "host_compat.h"
#else
#include "lock/spinlock.h"
#endif

/*
 * Rave Tree (ADR: Adaptive Direct Radix)
 *
 * Independent 64-bit kernel index:
 *   - Direct-index lookup: slot = ((key >> shift) & 0x3F) - slot_base;
 *   - Single-hop adaptive 4/16/64 sub-window nodes + folded single-entry leaves
 *   - Root common-prefix compression (root_prefix / root_prefix_mask)
 *   - Lockless read-side traversal via sequence counter + deferred reclamation
 */

#define RAVE_MAX_DEPTH 12u
#define RAVE_NUM_TAGS 2u
#define RAVE_TAG_0 0u
#define RAVE_TAG_1 1u

enum rave_node_kind {
  RAVE_NODE_4 = 0,
  RAVE_NODE_16 = 1,
  RAVE_NODE_64 = 2,
};

enum rave_mode {
  RAVE_MODE_ADR = 0,     /* Adaptive 4/16/64 geometry (default) */
  RAVE_MODE_FIXED64 = 1, /* Fixed 6-bit (4-bit top) reference geometry */
};

struct rave_allocator {
  void *(*alloc)(size_t size, void *context);
  void (*free)(void *ptr, void *context);
  void *context;
};

/* Matches fs/vfs_rcu.h's struct vfs_rcu_head (24 bytes) for deferred freeing. */
struct rave_defer_slot {
  void *next;
  void *reclaim;
  uint32_t queued;
  uint32_t reserved;
};

struct rave_leaf {
  struct rave_defer_slot defer; /* 0..23: RCU/deferred-free head */
  uint64_t key;                 /* 24..31: full 64-bit key */
  void *value;                  /* 32..39: opaque leaf value */
  uint8_t tags;                 /* 40: bitmask of RAVE_TAG_0/1 */
  uint8_t pad[7];               /* 41..47: explicit padding */
};

struct rave_node {
  struct rave_defer_slot defer; /* 0..23: RCU/deferred-free head */
  uint8_t shift;                /* 24: lower bits remaining (0..60) */
  uint8_t mask;                 /* 25: 0x03, 0x0F, 0x3F */
  uint8_t slot_base;            /* 26: aligned base slot 0..60 in 6-bit window */
  uint8_t kind;                 /* 27: enum rave_node_kind */
  uint8_t count;                /* 28: occupied slots (1..64) */
  uint8_t cooldown;             /* 29: write-side hysteresis counter */
  uint8_t tag4;                 /* 30: packed 2x4-bit tags for RAVE-4 */
  uint8_t flags;                /* 31: low 4 bits = occ4 for RAVE-4 */
  void *slots[];                /* 32: fixed-offset direct pointer array */
};

struct rave_node4 {
  struct rave_node hdr;
  void *slots[4];
};

struct rave_node16 {
  struct rave_node hdr;
  void *slots[16];
  uint16_t tags[RAVE_NUM_TAGS];
  uint16_t occ;
  uint16_t pad;
};

struct rave_node64 {
  struct rave_node hdr;
  void *slots[64];
  uint64_t tags[RAVE_NUM_TAGS];
  uint64_t occ;
};

_Static_assert(sizeof(struct rave_defer_slot) == 24,
               "rave_defer_slot must be 24 bytes");
_Static_assert(sizeof(struct rave_leaf) == 48, "rave_leaf must be 48 bytes");
_Static_assert(__builtin_offsetof(struct rave_leaf, defer) == 0,
               "rave_leaf.defer must be at offset 0");
_Static_assert(sizeof(struct rave_node) == 32, "rave_node header must be 32B");
_Static_assert(__builtin_offsetof(struct rave_node, slots) == 32,
               "rave_node.slots must be at offset 32");
_Static_assert(sizeof(struct rave_node4) == 64, "rave_node4 must be 64 bytes");
_Static_assert(sizeof(struct rave_node16) == 168,
               "rave_node16 must be 168 bytes");
_Static_assert(sizeof(struct rave_node64) == 568,
               "rave_node64 must be 568 bytes");

struct rave_cost_policy {
  uint32_t charge_4;               /* Actual allocator bytes for RAVE-4 */
  uint32_t charge_16;              /* Actual allocator bytes for RAVE-16 */
  uint32_t charge_64;              /* Actual allocator bytes for RAVE-64 */
  uint8_t split_min_saving_pct;    /* Min % saving to split (default 25) */
  uint8_t merge_below_saving_pct;  /* Merge if saving drops below (default 15) */
  uint8_t max_extra_hops;          /* Max extra hops per window (default 1) */
  uint8_t cooldown_writes;         /* Hysteresis cooldown writes (default 8) */
};

struct rave_stats {
  uint64_t entries;
  uint64_t nodes;
  uint64_t nodes_4;
  uint64_t nodes_16;
  uint64_t nodes_64;
  uint64_t splits;
  uint64_t merges;
  uint64_t root_grows;
  uint64_t root_shrinks;
  uint8_t root_bits;
  uint8_t max_depth;
  bool inline_active;
};

struct rave_tree {
  /* Read-hot fields grouped in first 32 bytes (single cache line). */
  void *root;
  uint64_t root_prefix;
  uint64_t root_prefix_mask;
  uint32_t seq;
  uint8_t inline_active;
  uint8_t root_shift;
  uint8_t mode;
  uint8_t has_tags;
  uint64_t inline_key;
  void *inline_val;
  uint64_t entries;
  uint64_t nodes;
  spinlock_t lock;
  const struct rave_allocator *allocator;
  const struct rave_cost_policy *policy;
  void (*deferred_free)(void *node, void *context);
  void *deferred_free_context;
#if defined(RAVE_TREE_STATS) || defined(RAVE_HOST_TEST)
  /* Write-side stats (never touched on read path) */
  uint64_t nodes_4;
  uint64_t nodes_16;
  uint64_t nodes_64;
  uint64_t splits;
  uint64_t merges;
  uint64_t root_grows;
  uint64_t root_shrinks;
#endif
};

struct rave_cursor_frame {
  const struct rave_node *node;
  uint64_t rem_occ;
  uint8_t slot;
};

struct rave_cursor {
  const struct rave_tree *tree;
  uint64_t next_key;
  uint64_t leaf_base_key;
  const struct rave_node *leaf;
  const struct rave_leaf *folded;
  uint64_t leaf_occ;
  uint32_t seq;
  uint8_t depth;
  bool at_end;
  bool started;
  struct rave_cursor_frame path[RAVE_MAX_DEPTH];
};

typedef bool (*rave_iter_fn)(uint64_t key, void *value, void *context);

void rave_default_policy(struct rave_cost_policy *policy);
void rave_init(struct rave_tree *tree);
void rave_init_ex(struct rave_tree *tree,
                  const struct rave_allocator *allocator, enum rave_mode mode,
                  const struct rave_cost_policy *policy);
void rave_set_deferred_free(struct rave_tree *tree,
                            void (*free_fn)(void *node, void *context),
                            void *context);

void *rave_lookup(const struct rave_tree *tree, uint64_t key);
/* Without the tree's lock: the caller's own lock keeps out every writer. */
void *rave_lookup_exclusive(const struct rave_tree *tree, uint64_t key);
void *rave_lookup_lockless(const struct rave_tree *tree, uint64_t key,
                           bool *stable);
uint32_t rave_lookup_contig_lockless(const struct rave_tree *tree,
                                     uint64_t start_key, void **out,
                                     uint32_t max_count, bool *stable);

int rave_insert(struct rave_tree *tree, uint64_t key, void *value);
void *rave_replace(struct rave_tree *tree, uint64_t key, void *value);
void *rave_erase(struct rave_tree *tree, uint64_t key);
void rave_destroy(struct rave_tree *tree, void (*release)(void *value));

bool rave_for_each(struct rave_tree *tree, rave_iter_fn callback, void *context);
bool rave_for_each_range(struct rave_tree *tree, uint64_t first, uint64_t last,
                         rave_iter_fn callback, void *context);
void *rave_find_next(struct rave_tree *tree, uint64_t *key_in_out);

/* Cursor iteration (caller holds tree->lock or owns tree exclusively). */
void rave_cursor_init(struct rave_cursor *cur, const struct rave_tree *tree,
                      uint64_t start_key);
bool rave_cursor_next(struct rave_cursor *cur, uint64_t *key_out,
                      void **val_out);

/* Tags (RAVE_TAG_0 / RAVE_TAG_1). */
int rave_set_tag(struct rave_tree *tree, uint64_t key, unsigned tag);
int rave_clear_tag(struct rave_tree *tree, uint64_t key, unsigned tag);
bool rave_get_tag(const struct rave_tree *tree, uint64_t key, unsigned tag);
void *rave_find_next_tagged(struct rave_tree *tree, uint64_t *key_in_out,
                            unsigned tag);

bool rave_validate(const struct rave_tree *tree);
void rave_get_stats(const struct rave_tree *tree, struct rave_stats *stats);
bool rave_tree_selftest(void);

#endif
