#ifndef LIB_VANE_TREE_H
#define LIB_VANE_TREE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rbtree.h"

/*
 * VANE Tree (Versatile Adaptive Node Engine) — exact-order intrusive
 * runqueue container: a small circular sorted front buffer holding a
 * prefix of the global order, plus an exact RB-tree backing store for
 * everything beyond it.  Extracted from the PULSE scheduler in v5;
 * this header is the complete core (all hot operations are
 * compile-time specialized static inlines, instantiated per adapter).
 *
 * Contract / ownership:
 *   - Nodes are intrusive: `vane_node_t` (an rb_node) MUST be the
 *     first member of the embedding entity, so a node pointer is the
 *     entity pointer.  The entity owns the node; the tree never
 *     allocates and never frees.  A node is in at most one tree at a
 *     time; removing/reinserting is the caller's responsibility.
 *   - Keys are (service, fifo_seq)-style exact pairs supplied by the
 *     adapter through the VANE_ENT_* hooks below; the core never
 *     interprets them beyond ordering.  Queued keys must not mutate
 *     in place (rebase is the sanctioned exception, handled inside).
 *   - The tree holds no lock; callers provide external synchronization
 *     (the PULSE runqueue lock).  No operation allocates, sleeps, or
 *     uses floating point/SIMD.
 *   - Prefix invariant: every front key precedes every backing key;
 *     the front may be partially populated or empty beside a
 *     non-empty backing tree.  There is deliberately NO refill or
 *     promotion on removal: entries enter the front only via
 *     insertion of a key preceding every backing key, and a full
 *     front evicts its maximum to the backing tree (known-leftmost
 *     fast path) only for keys preceding that maximum.
 *
 * Adapter hooks (must be defined before including this header, or
 * the defaults below apply):
 *   VANE_ENT_SVC(node)      primary key (uint64_t)
 *   VANE_ENT_FIFO(node)     tie-break key (uint64_t)
 *   VANE_ENT_TAG(node)      tier tag: 0 = backing/off-tree, else front
 *   VANE_ENT_SET_TAG(n, v)  set tier tag
 *   VANE_ENT_SET_SVC(n, v)  assign primary key (default: read-only)
 * Config macros (define before inclusion): VANE_GENERIC selects
 * the generic front core below (otherwise the intrusive core is
 * used); VANE_FRONT_CAP (power of two, generic core), VANE_OPT
 * (unified cached minimum + extrema caches), VANE_OPT_TRIM
 * (drop maximum-service caches), VANE_SCANOPT (cached-minimum head
 * test + append/tail fast paths).
 */

#ifndef VANE_FRONT_CAP
#define VANE_FRONT_CAP 16U
#endif
#ifdef VANE_GENERIC
_Static_assert((VANE_FRONT_CAP & (VANE_FRONT_CAP - 1U)) == 0,
               "VANE front requires a power-of-two capacity");
#endif

typedef struct rb_node vane_node_t;

struct vane_default_ent {
    struct rb_node rb;
    uint64_t svc;
    uint64_t fifo;
    uint8_t tag;
};
#ifndef VANE_ENT_SVC
#define VANE_ENT_SVC(n) (((const struct vane_default_ent *)(n))->svc)
#endif
#ifndef VANE_ENT_FIFO
#define VANE_ENT_FIFO(n) (((const struct vane_default_ent *)(n))->fifo)
#endif
#ifndef VANE_ENT_TAG
#define VANE_ENT_TAG(n) (((const struct vane_default_ent *)(n))->tag)
#endif
#ifndef VANE_ENT_SET_TAG
#define VANE_ENT_SET_TAG(n, v) do { ((struct vane_default_ent *)(n))->tag = (v); } while (0)
#endif
#ifndef VANE_ENT_SET_SVC
#define VANE_ENT_SET_SVC(n, v) do { ((struct vane_default_ent *)(n))->svc = (v); } while (0)
#endif

#ifdef VANE_OPT
#define VANE_CORE_INLINE static inline __attribute__((always_inline, unused))
#else
#define VANE_CORE_INLINE static inline __attribute__((unused))
#endif

#ifdef VANE_GENERIC
#include "vane_tree_generic.h"
#else
#include "vane_tree_intrusive.h"
#endif
#endif /* LIB_VANE_TREE_H */
