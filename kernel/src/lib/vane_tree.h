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

#ifndef VANE_GENERIC
/* Intrusive core (default): sorted front as an intrusive linked
 * list through the entities' rb_left/rb_right words (finger anchor
 * in the head's __rb_parent_color word, tail pointer in the head's
 * rb_left word, backing-leftmost cache in the tail's
 * __rb_parent_color word), exact RB backing beyond it, cached
 * global minimum and backing rightmost in struct vane_tree, front
 * occupancy/streak in adapter storage.  Same vane_* API and prefix
 * invariant as the generic core below; no refill/promotion. */
struct vane_tree {
    vane_node_t *min_node;          /* unified cached global minimum */
    struct rb_root back;
    vane_node_t *back_rightmost;    /* cached backing maximum */
};

struct vane_entry {
    vane_node_t *se;
};

/* Front occupancy and the plain-insert streak live in adapter
 * storage (the PULSE adapter keeps them in pulse_rq tail bytes;
 * struct vane_tree is pulse_rq's first member, so the casts in the
 * accessors are exact). */
static inline uint32_t vane_nr_get(const struct vane_tree *t);
static inline void vane_nr_set(struct vane_tree *t, uint32_t v);
static inline uint32_t vane_hint_get(const struct vane_tree *t);
static inline void vane_hint_set(struct vane_tree *t, uint32_t v);
#define VANE_NR(t)        vane_nr_get(t)
#define VANE_NR_SET(t, v) vane_nr_set((t), (v))
#define VANE_HINT(t)      vane_hint_get(t)
#define VANE_HINT_SET(t, v) vane_hint_set((t), (v))
#define VANE_RMOST(t)             ((t)->back_rightmost)
#define VANE_RMOST_SET(t, v)      do { (t)->back_rightmost = (v); } while (0)

static inline uint32_t vane_front_nr_of(const struct vane_tree *t) {
    return VANE_NR(t);
}

static inline void vane_init(struct vane_tree *t) {
    t->min_node = NULL;
    t->back = RB_ROOT;
    t->back_rightmost = NULL;
    VANE_NR_SET(t, 0);
    VANE_HINT_SET(t, 0);
}

/* Exact (service, fifo) compare.  Branchy form: descent
 * direction is well-predicted at these depths, and the
 * branchless setcc form measured no better in cycles or
 * branch misses (sbb chains serialize levels). */
static inline int vane_cmp_node(const vane_node_t *a, const vane_node_t *b) {
    uint64_t as = VANE_ENT_SVC(a), bs = VANE_ENT_SVC(b);
    if (as < bs) return -1;
    if (as > bs) return 1;
    uint64_t af = VANE_ENT_FIFO(a), bf = VANE_ENT_FIFO(b);
    if (af < bf) return -1;
    if (af > bf) return 1;
    return 0;
}

static inline vane_node_t *vane_head(const struct vane_tree *t) {
    return VANE_NR(t) ? t->min_node : NULL;
}

/* Inline leftmost/rightmost spine walks (avoid rb_first/rb_last
 * calls into rbtree.c on hot paths). */
static inline vane_node_t *vane_back_first(const struct vane_tree *t) {
    vane_node_t *n = t->back.rb_node;
    if (n)
        while (n->rb_left)
            n = n->rb_left;
    return n;
}

static inline vane_node_t *vane_back_last(const struct vane_tree *t) {
    vane_node_t *n = t->back.rb_node;
    if (n)
        while (n->rb_right)
            n = n->rb_right;
    return n;
}

/* Idle-word roles in front entities' __rb_parent_color words:
 * head word = finger anchor (the head entity is
 * already loaded by the new-minimum check on every front insert,
 * so anchor reads/writes cost no extra cache line); tail word =
 * cached backing-minimum service (below).  Invariants
 * (front_nr>=1): tail_word == svc(backing leftmost) (0 iff the
 * backing tree is empty); (front_nr>=2) head_word == anchor or 0;
 * other front entities carry 0.  At front_nr==1 the sole entity
 * is both head and tail: its word is the cache (the anchor is
 * meaningless below the nr>=4 finger gate).  Maintained at every
 * site that changes the backing leftmost, head, or tail (front
 * link/unlink choke points, back insert/remove, rebase); checked
 * against spine walks in vane_validate_core. */
static inline vane_node_t *vane_tail_ent(const struct vane_tree *t) {
    vane_node_t *h = vane_head(t);
    return h ? h->rb_left : NULL;   /* stored tail pointer */
}

/* Tail-word pointer cache: backing LEFTMOST.  Pointer (not a
 * cached svc) because the eviction known-leftmost link needs the
 * parent pointer in O(1); cmp_back_min pays one extra dereference
 * of the cached extremum entity vs the svc form. */
static inline vane_node_t *vane_tail_cache_ptr(const struct vane_tree *t) {
    vane_node_t *tail = vane_tail_ent(t);
    return tail ? (vane_node_t *)(uintptr_t)tail->__rb_parent_color : NULL;
}

static inline void vane_tail_cache_set(struct vane_tree *t,
                                     vane_node_t *v) {
    vane_node_t *tail = vane_tail_ent(t);
    if (tail)
        tail->__rb_parent_color = (unsigned long)(uintptr_t)v;
}

static inline vane_node_t *vane_back_leftmost(const struct vane_tree *t) {
    if (VANE_NR(t) == 0)
        return t->min_node;         /* unified min == backing leftmost */
    {
        vane_node_t *c = vane_tail_cache_ptr(t);
        if (c || !t->back.rb_node)
            return c;
        return vane_back_first(t);   /* defensive: cache NULL w/ back */
    }
}

static inline vane_node_t *vane_back_min_ent(const struct vane_tree *t) {
    return vane_back_leftmost(t);
}

static inline vane_node_t *vane_front_at(const struct vane_tree *t,
                                         uint32_t idx) {
    vane_node_t *n = vane_head(t);
    while (idx && n)
        n = n->rb_right, idx--;
    return n;
}

static inline int vane_cmp_back_min(const struct vane_tree *t,
                                    const vane_node_t *se) {
    return vane_cmp_node(se, vane_back_leftmost(t));
}

static inline void vane_back_min_refresh(struct vane_tree *t) {
    (void)t;                        /* pointer caches: shift-invariant */
}

static inline vane_node_t *vane_raw_min(const struct vane_tree *t) {
    return t->min_node;
}

static inline bool vane_min_svc_of(const struct vane_tree *t, uint64_t *out) {
    if (t->min_node) {
        *out = VANE_ENT_SVC(t->min_node);
        return true;
    }
    return false;
}

static inline vane_node_t *vane_front_tail_of(const struct vane_tree *t) {
    /* Tail pointer lives in the head entity's rb_left word (NULL by
     * list invariant for a head; maintained at link/unlink below). */
    vane_node_t *h = vane_head(t);
    return h ? h->rb_left : NULL;
}

/* Anchor stored in the head entity's __rb_parent_color word
 * (gated on front_nr>=4 at every read/write site). */
static inline vane_node_t *vane_anchor_get(const struct vane_tree *t) {
    if (VANE_NR(t) < 4U)
        return NULL;
    vane_node_t *h = vane_head(t);
    if (!h)
        return NULL;
    vane_node_t *a = (vane_node_t *)(uintptr_t)h->__rb_parent_color;
    return (a && a != h) ? a : NULL;
}

static inline void vane_anchor_set_head(struct vane_tree *t, vane_node_t *a) {
    vane_node_t *h = vane_head(t);
    if (h)
        h->__rb_parent_color = (unsigned long)(uintptr_t)a;
}

VANE_CORE_INLINE void vane_front_insert_sorted(struct vane_tree *t,
                                               vane_node_t *se) {
    vane_node_t *prev = NULL;
    vane_node_t *cur = vane_head(t);
    const uint32_t nr = VANE_NR(t);
    if (cur && vane_cmp_node(se, cur) < 0) {
        /* New global minimum (wake-at-floor): O(1) head insert,
         * checked before the anchor walk. */
        prev = NULL;
        goto vane_link;
    }
    if (cur) {
        /* Append fast path: the stored tail precedes se.  The tail
         * dereference is paid on every front insert, so it is used
         * only when the finger anchor is absent (short walks probe
         * from the anchor instead of dereferencing the tail). */
        vane_node_t *a0 = vane_anchor_get(t);
        if (!a0) {
            vane_node_t *tail = cur->rb_left;
            if (tail && vane_cmp_node(tail, se) < 0) {
                prev = tail;
                cur = NULL;
                goto vane_link;
            }
        }
    }
    {
        vane_node_t *a = vane_anchor_get(t);
        if (a && nr >= 4) {
            if (vane_cmp_node(se, a) >= 0) {
                /* se >= anchor: walk forward from the anchor. */
                prev = a;
                cur = a->rb_right;
                while (cur && vane_cmp_node(cur, se) < 0) {
                    prev = cur;
                    cur = cur->rb_right;
                }
            } else {
                /* se < anchor: walk backward to the first node >= se.
                 * The head's rb_left word is tail storage, never a
                 * predecessor link: stop at the head. */
                vane_node_t *head0 = vane_head(t);
                cur = a;
                while (cur && cur != head0 && cur->rb_left &&
                       vane_cmp_node(cur->rb_left, se) >= 0)
                    cur = cur->rb_left;
                prev = (cur && cur != head0) ? cur->rb_left : NULL;
                if (!cur) {
                    prev = NULL;
                    cur = head0;
                }
            }
        } else {
            while (cur && vane_cmp_node(cur, se) < 0) {
                prev = cur;
                cur = cur->rb_right;
            }
        }
    }
vane_link:
    se->rb_right = cur;
    if (prev)
        se->rb_left = prev;
    else
        /* New head: rb_left word carries the tail pointer. */
        se->rb_left = cur ? cur->rb_left : se;
    se->__rb_parent_color = 0;
    if (prev) {
        prev->rb_right = se;
    } else {
        t->min_node = se;
        /* Old head becomes a plain middle node (word 0) -- except at
         * nr==1, where it becomes the tail and its word is the
         * back-leftmost cache and must survive. */
        if (cur && nr >= 2U)
            cur->__rb_parent_color = 0;
    }
    if (cur)
        cur->rb_left = se;
    else if (prev) {
        vane_head(t)->rb_left = se; /* append: refresh stored tail */
        /* Tail identity changed (prev was the tail): transfer the
         * back-leftmost cache from prev's word to se's. */
        se->__rb_parent_color = prev->__rb_parent_color;
        prev->__rb_parent_color = 0;
    }
    VANE_ENT_SET_TAG(se, 1);
    VANE_NR_SET(t, nr + 1U);
    if (nr == 0) {
        /* Sole front entity: its word now carries the backing
         * leftmost cache. */
        if (t->back.rb_node)
            se->__rb_parent_color =
                (unsigned long)(uintptr_t)vane_back_first(t);
        else
            se->__rb_parent_color = 0;
    }
    /* Anchor (head word) is read only at front_nr>=4; the nr 3->4
     * insert establishes it via this store. */
    if (nr + 1U >= 4U)
        vane_anchor_set_head(t, prev);
}

/* Unlink a front entity via its own links: O(1).  Single choke point
 * for cache/anchor transfer (see role invariants above). */
static inline void vane_front_unlink(struct vane_tree *t, vane_node_t *se) {
    vane_node_t *head = vane_head(t);
    const uint32_t nr_before = VANE_NR(t);
    vane_node_t *prev = se->rb_left;   /* head: tail storage word */
    vane_node_t *next = se->rb_right;
    if (se == head) {
        /* Head's rb_left holds the tail pointer, not a predecessor:
         * transfer it to the new head instead of relinking. */
        if (next)
            next->rb_left = prev ? prev : next;
    } else {
        if (prev)
            prev->rb_right = next;
        if (next)
            next->rb_left = prev;
        else if (head)
            head->rb_left = prev; /* removed tail: refresh stored tail */
    }
    VANE_NR_SET(t, nr_before - 1U);
    if (se == head) {
        if (next) {
            t->min_node = next;
            /* Transfer the anchor word to the new head -- except at
             * nr_before==2, where next is the sole remaining entity
             * and its word is the back-leftmost cache (untouched). */
            if (nr_before > 2U) {
                unsigned long carry = se->__rb_parent_color;
                next->__rb_parent_color =
                    (carry && (vane_node_t *)(uintptr_t)carry != se) ? carry : 0;
            }
        } else if (VANE_NR(t) == 0)
            t->min_node = t->back.rb_node ? vane_back_first(t) : NULL;
    } else if (!next) {
        /* Removed the tail: clear a dead anchor in the head word,
         * then transfer the back-leftmost cache (se's word, already
         * loaded) to the new tail.  At nr_before==2 prev is the head
         * and the transfer installs the cache in its word. */
        if (head && head->__rb_parent_color ==
                        (unsigned long)(uintptr_t)se)
            head->__rb_parent_color = 0;
        if (prev)
            prev->__rb_parent_color = se->__rb_parent_color;
    } else if (head && head->__rb_parent_color ==
                           (unsigned long)(uintptr_t)se) {
        head->__rb_parent_color = 0; /* anchor died with a middle node */
    }
    VANE_ENT_SET_TAG(se, 0);
    se->__rb_parent_color = 0;
    se->rb_left = NULL;
    se->rb_right = NULL;
}

#define VANE_BACK_NOT_LEFTMOST 1U
#define VANE_BACK_KNOWN_LEFTMOST 2U

VANE_CORE_INLINE void vane_back_insert_hint(struct vane_tree *t,
                                            vane_node_t *se, unsigned hints) {
    struct rb_node **link = &t->back.rb_node;
    struct rb_node *parent = NULL;
    bool leftmost = true;
    bool rightmost = true;

    VANE_ENT_SET_TAG(se, 0);
    if (!t->back.rb_node) {
        /* empty: link root below */
    } else {
        /* Extremum fast paths first (O(1) link when se is a new
         * backing extremum), else a plain descent.  Leftmost parent:
         * min_node (front empty) / tail-word cache; rightmost
         * parent: the cached back_rightmost field. */
        bool link_leftmost = (hints & VANE_BACK_KNOWN_LEFTMOST) != 0;
        vane_node_t *bm = NULL;
        /* Extremum dereference checks are streak-gated on plain
         * inserts (hint bits: 1=prev plain insert ended rightmost,
         * 2=ended leftmost): random inserts skip two cold extremum
         * dereferences and descend directly; monotonic/converged
         * streams keep the streak set and link O(1).  Hinted calls
         * (NOT_LEFTMOST slack path, KNOWN eviction) keep the checks
         * their hints imply. */
        const bool plain = (hints == 0);
        const uint32_t streak = plain ? VANE_HINT(t) : 3U;
        if (!link_leftmost && !(hints & VANE_BACK_NOT_LEFTMOST) &&
            (streak & 2U)) {
            bm = vane_back_leftmost(t);
            if (bm && vane_cmp_node(se, bm) < 0)
                link_leftmost = true;
        }
        if (link_leftmost) {
            parent = bm ? bm : vane_back_leftmost(t);
            link = &parent->rb_left;
            rightmost = false;
        } else {
            vane_node_t *rm = (streak & 1U) ? VANE_RMOST(t) : NULL;
            if (rm && vane_cmp_node(se, rm) > 0) {
                parent = rm;
                link = &parent->rb_right;
                leftmost = false;
            } else {
                while (*link) {
                    parent = *link;
                    vane_node_t *curr = parent;
                    if (vane_cmp_node(se, curr) < 0) {
                        link = &parent->rb_left;
                        rightmost = false;
                    } else {
                        link = &parent->rb_right;
                        leftmost = false;
                    }
                }
            }
        }
    }

    rb_link_node(se, parent, link);
    rb_insert_color(se, &t->back);
    if (leftmost) {
        if (VANE_NR(t) == 0)
            t->min_node = se;
        else
            vane_tail_cache_set(t, se);
    }
    if (rightmost)
        VANE_RMOST_SET(t, se);
    if (hints == 0)
        VANE_HINT_SET(t, (rightmost ? 1U : 0U) | (leftmost ? 2U : 0U));
}

static inline void vane_back_insert(struct vane_tree *t, vane_node_t *se) {
    vane_back_insert_hint(t, se, 0);
}

/* Successor of the backing leftmost, computed inline (no rb_next
 * call): right subtree's left spine, else climb to the parent. */
static inline vane_node_t *vane_leftmost_successor(vane_node_t *se) {
    vane_node_t *n = se->rb_right;
    if (n) {
        while (n->rb_left)
            n = n->rb_left;
        return n;
    }
    n = se;
    vane_node_t *p = rb_parent(n);
    while (p && n == p->rb_right) {
        n = p;
        p = rb_parent(n);
    }
    return p;
}

/* Predecessor of the backing rightmost, computed inline (mirror
 * of vane_leftmost_successor). */
static inline vane_node_t *vane_rightmost_predecessor(vane_node_t *se) {
    vane_node_t *n = se->rb_left;
    if (n) {
        while (n->rb_right)
            n = n->rb_right;
        return n;
    }
    n = se;
    vane_node_t *p = rb_parent(n);
    while (p && n == p->rb_left) {
        n = p;
        p = rb_parent(n);
    }
    return p;
}

VANE_CORE_INLINE void vane_back_remove(struct vane_tree *t, vane_node_t *se) {
    bool was_min = (VANE_NR(t) == 0 && t->min_node == se);
    bool was_leftmost = was_min;
    if (!was_min && VANE_NR(t) > 0 && t->back.rb_node)
        was_leftmost = (se == vane_tail_cache_ptr(t));
    bool was_rightmost = (se == VANE_RMOST(t));
    vane_node_t *succ = was_leftmost ? vane_leftmost_successor(se) : NULL;
    vane_node_t *pred = was_rightmost ? vane_rightmost_predecessor(se) : NULL;
    VANE_ENT_SET_TAG(se, 0);
    rb_erase(se, &t->back);
    if (was_min)
        t->min_node = succ;
    else if (was_leftmost)
        vane_tail_cache_set(t, succ);
    if (was_rightmost)
        VANE_RMOST_SET(t, pred);
    se->__rb_parent_color = 0;
    se->rb_left = NULL;
    se->rb_right = NULL;
}

/* Specialized removal of the global minimum (dispatch hot path):
 * se == min_node is a proven precondition (checked by caller).
 * Front-head unlink without the generic branch tree, or back-
 * leftmost erase with inline successor.  Extremum caches updated
 * exactly as in vane_front_unlink/vane_back_remove. */
static inline void vane_pop_min(struct vane_tree *t, vane_node_t *se) {
    const uint32_t nr_before = VANE_NR(t);
    if (nr_before > 0) {
        vane_node_t *next = se->rb_right;
        vane_node_t *tailw = se->rb_left; /* stored tail (head word) */
        VANE_NR_SET(t, nr_before - 1U);
        if (next) {
            next->rb_left = tailw ? tailw : next;
            t->min_node = next;
            if (nr_before > 2U) {
                unsigned long carry = se->__rb_parent_color;
                next->__rb_parent_color =
                    (carry && (vane_node_t *)(uintptr_t)carry != se) ? carry : 0;
            }
            /* nr_before==2: next is sole entity; its word is the
             * tail cache (back-leftmost ptr) - untouched. */
        } else {
            t->min_node = t->back.rb_node ? vane_back_first(t) : NULL;
        }
    } else {
        bool was_rightmost = (se == VANE_RMOST(t));
        vane_node_t *succ = vane_leftmost_successor(se);
        vane_node_t *pred = was_rightmost ? vane_rightmost_predecessor(se) : NULL;
        rb_erase(se, &t->back);
        t->min_node = succ;
        if (was_rightmost)
            VANE_RMOST_SET(t, pred);
    }
    VANE_ENT_SET_TAG(se, 0);
    se->__rb_parent_color = 0;
    se->rb_left = NULL;
    se->rb_right = NULL;
}

/* Always inlined into the adapter enqueue (measured faster than
 * the outlined form on min/mid insert pairs). */
static inline __attribute__((always_inline, unused)) void vane_insert(struct vane_tree *t, vane_node_t *se) {
    if (VANE_NR(t) < VANE_FRONT_CAP) {
        if (!t->back.rb_node) {
            vane_front_insert_sorted(t, se);
            return;
        }
        if (vane_cmp_back_min(t, se) < 0) {
            vane_front_insert_sorted(t, se);
            return;
        }
        vane_back_insert_hint(t, se, VANE_BACK_NOT_LEFTMOST);
        return;
    }
    {
        vane_node_t *last_se = vane_front_tail_of(t);
        if (vane_cmp_node(se, last_se) < 0) {
            vane_front_insert_sorted(t, se);
            vane_front_unlink(t, last_se);
            vane_back_insert_hint(t, last_se, VANE_BACK_KNOWN_LEFTMOST);
        } else {
            vane_back_insert(t, se);
        }
    }
}

static inline __attribute__((always_inline, unused)) void vane_remove(struct vane_tree *t, vane_node_t *se) {
    if (__builtin_expect(se == t->min_node, 0)) {
        vane_pop_min(t, se);
        return;
    }
    if (!VANE_ENT_TAG(se)) {
        vane_back_remove(t, se);
        return;
    }
    vane_front_unlink(t, se);
}

VANE_CORE_INLINE void vane_rebase(struct vane_tree *t, uint64_t delta) {
    bool any_clamped = false;
    for (vane_node_t *n = vane_head(t); n; n = n->rb_right) {
        if (VANE_ENT_SVC(n) < delta) {
            any_clamped = true;
            break;
        }
    }
    if (!any_clamped) {
        for (struct rb_node *n = vane_back_leftmost(t); n; n = rb_next(n)) {
            if (VANE_ENT_SVC(n) < delta) {
                any_clamped = true;
                break;
            }
        }
    }
    if (!any_clamped) {
        for (vane_node_t *n = vane_head(t); n; n = n->rb_right)
            VANE_ENT_SET_SVC(n, VANE_ENT_SVC(n) - delta);
        for (struct rb_node *n = vane_back_leftmost(t); n; n = rb_next(n))
            VANE_ENT_SET_SVC(n, VANE_ENT_SVC(n) - delta);
        vane_back_min_refresh(t); /* pointer caches: shift-invariant */
        return;
    }
    vane_node_t *list_head = NULL;
    vane_node_t *n = vane_head(t);
    while (n) {
        vane_node_t *next = n->rb_right;
        VANE_ENT_SET_SVC(n, (VANE_ENT_SVC(n) > delta) ? (VANE_ENT_SVC(n) - delta) : 0);
        n->__rb_parent_color = 0;
        n->rb_left = NULL;
        n->rb_right = list_head;
        list_head = n;
        n = next;
    }
    struct rb_node *bn = vane_back_leftmost(t);
    while (bn) {
        struct rb_node *next = rb_next(bn);
        vane_node_t *se = bn;
        VANE_ENT_SET_SVC(se, (VANE_ENT_SVC(se) > delta) ? (VANE_ENT_SVC(se) - delta) : 0);
        se->__rb_parent_color = 0;
        se->rb_left = NULL;
        se->rb_right = list_head;
        list_head = se;
        bn = next;
    }
    vane_init(t);
    while (list_head) {
        vane_node_t *se = list_head;
        list_head = se->rb_right;
        se->__rb_parent_color = 0;
        se->rb_left = NULL;
        se->rb_right = NULL;
        vane_insert(t, se);
    }
}

struct vane_iter {
    const struct vane_tree *tree;
    struct rb_node *node;
    uint32_t idx;
    bool in_back;
};

static inline vane_node_t *vane_iter_begin(const struct vane_tree *t,
                                           struct vane_iter *it) {
    it->tree = t;
    it->idx = 0;
    it->node = NULL;
    it->in_back = false;
    if (VANE_NR(t) > 0) {
        it->node = vane_head(t);
        return it->node;
    }
    it->in_back = true;
    it->node = t->min_node;         /* unified min == back leftmost */
    return it->node;
}

static inline vane_node_t *vane_iter_next(struct vane_iter *it) {
    if (!it->in_back) {
        it->node = it->node ? it->node->rb_right : NULL;
        if (it->node)
            return it->node;
        it->in_back = true;
        it->node = vane_back_leftmost(it->tree);
        return it->node;
    }
    if (it->node)
        it->node = rb_next(it->node);
    return it->node;
}

static inline bool vane_validate_core(const struct vane_tree *t,
                                      uint32_t *count_out) {
    if (!rb_validate_tree(&t->back))
        return false;
    if (VANE_NR(t) > VANE_FRONT_CAP)
        return false;
    if (t->back.rb_node != NULL) {
        if (vane_back_leftmost(t) != vane_back_first(t))
            return false;
    }
    uint32_t count = 0;
    vane_node_t *prev = NULL;
    for (vane_node_t *n = vane_head(t); n; n = n->rb_right) {
        if (VANE_ENT_TAG(n) == 0)
            return false;
        if (prev && vane_cmp_node(prev, n) >= 0)
            return false;
        if (prev && prev->rb_right != n)
            return false;
        prev = n;
        count++;
        if (count > VANE_FRONT_CAP)
            return false;
    }
    if (count != VANE_NR(t))
        return false;
    {
        vane_node_t *h = vane_head(t);
        if (h && h->rb_left != prev)
            return false; /* stored tail must be the last front node */
        if (prev) {
            /* Tail word must cache the exact extremum pointer. */
            vane_node_t *exp = NULL;
            if (t->back.rb_node)
                exp = vane_back_first(t);
            if ((vane_node_t *)(uintptr_t)prev->__rb_parent_color != exp)
                return false;
        }
        {
            /* Rightmost cache must equal the true backing maximum. */
            vane_node_t *exp = t->back.rb_node ? vane_back_last(t) : NULL;
            if (VANE_RMOST(t) != exp)
                return false;
        }
        if (h && VANE_NR(t) >= 4U && h->__rb_parent_color) {
            /* Head word anchor must be a current front member. */
            vane_node_t *a = (vane_node_t *)(uintptr_t)h->__rb_parent_color;
            if (a != h && VANE_ENT_TAG(a) == 0)
                return false;
        }
    }
    {
        vane_node_t *expected = VANE_NR(t) > 0
            ? vane_head(t)
            : (t->back.rb_node ? vane_back_first(t) : NULL);
        if (expected != t->min_node)
            return false;
    }
    struct rb_node *bn = t->back.rb_node ? vane_back_first(t) : NULL;
    vane_node_t *bprev = prev;
    while (bn) {
        vane_node_t *se = (vane_node_t *)bn;
        if (VANE_ENT_TAG(se) != 0)
            return false;
        if (bprev && vane_cmp_node(bprev, se) >= 0)
            return false;
        bprev = se;
        count++;
        bn = rb_next(bn);
    }
    if (count_out)
        *count_out = count;
    return true;
}

#else /* VANE_GENERIC: generic front core */

struct vane_entry {
    vane_node_t *se;
};

struct vane_tree {
    uint32_t front_nr;              /* valid front entries */
    uint8_t front_head;             /* physical index of front[0] */
#ifdef VANE_OPT
    vane_node_t *min_node;          /* cached global minimum */
    uint64_t min_svc;               /* cached service of min_node */
#ifndef VANE_OPT_TRIM
    uint64_t front_max_svc;         /* cached front-maximum service */
    uint64_t back_max_svc;          /* cached backing-maximum service */
#endif
#endif
    struct rb_root back;           /* exact RB tree beyond the front */
    struct rb_node *back_leftmost;
    struct rb_node *back_rightmost;
    uint64_t back_min_svc;          /* cached backing-minimum key */
    uint64_t back_min_fifo;
    struct vane_entry front[VANE_FRONT_CAP];
};

static inline void vane_init(struct vane_tree *t) {
    t->front_nr = 0;
    t->front_head = 0;
#ifdef VANE_OPT
    t->min_node = NULL;
    t->min_svc = 0;
#ifndef VANE_OPT_TRIM
    t->front_max_svc = 0;
    t->back_max_svc = 0;
#endif
#endif
    t->back = RB_ROOT;
    t->back_leftmost = NULL;
    t->back_rightmost = NULL;
    t->back_min_svc = 0;
    t->back_min_fifo = 0;
}

static inline int vane_cmp_node(const vane_node_t *a, const vane_node_t *b) {
    uint64_t as = VANE_ENT_SVC(a), bs = VANE_ENT_SVC(b);
    if (as < bs) return -1;
    if (as > bs) return 1;
    uint64_t af = VANE_ENT_FIFO(a), bf = VANE_ENT_FIFO(b);
    if (af < bf) return -1;
    if (af > bf) return 1;
    return 0;
}

/* Internal helpers moved from the PULSE monolith (v5 extraction);
 * nr_running/on_rq-style counters are adapter-owned and maintained
 * by the caller's enqueue/dequeue entry points.  Queued keys never
 * mutate in place other than rebase, which updates/rebuilds the
 * front order explicitly, so reading keys through front pointers
 * is always exact. */

static inline struct vane_entry *vane_front_entry(
    const struct vane_tree *t, uint32_t idx) {
    return (struct vane_entry *)&t->front[
        (t->front_head + idx) & (VANE_FRONT_CAP - 1U)];
}

static inline vane_node_t *vane_front_at(const struct vane_tree *t,
                                                       uint32_t idx) {
    return vane_front_entry(t, idx)->se;
}


static inline vane_node_t *vane_back_leftmost(const struct vane_tree *t) {
    return t->back_leftmost ? t->back_leftmost : NULL;
}

static inline vane_node_t *vane_back_min_ent(const struct vane_tree *t) {
    return t->back_leftmost
               ? t->back_leftmost
               : NULL;
}

static inline int vane_cmp_back_min(const struct vane_tree *t,
                                          const vane_node_t *se) {
    if (VANE_ENT_SVC(se) < t->back_min_svc)
        return -1;
    if (VANE_ENT_SVC(se) > t->back_min_svc)
        return 1;
    if (VANE_ENT_FIFO(se) < t->back_min_fifo)
        return -1;
    if (VANE_ENT_FIFO(se) > t->back_min_fifo)
        return 1;
    return 0;
}

static inline void vane_back_min_refresh(struct vane_tree *t) {
    if (t->back_leftmost) {
        vane_node_t *e = t->back_leftmost;
        t->back_min_svc = VANE_ENT_SVC(e);
        t->back_min_fifo = VANE_ENT_FIFO(e);
    } else {
        t->back_min_svc = 0;
        t->back_min_fifo = 0;
    }
}

static inline vane_node_t *vane_raw_min(const struct vane_tree *t) {
#ifdef VANE_OPT
    /* Unified cached minimum maintained at every mutation site. */
    return t->min_node;
#else
    /* Prefix invariant: a non-empty front's head is the global minimum. */
    if (t->front_nr > 0)
        return vane_front_at(t, 0);
    return vane_back_min_ent(t);
#endif
}

/* Global-minimum service for pulse_update_floor (adapter accessor;
 * V6 variant cores define the same helper over derived minima). */
static inline bool vane_min_svc_of(const struct vane_tree *t, uint64_t *out) {
#ifdef VANE_OPT
    if (t->min_node) {
        *out = t->min_svc;
        return true;
    }
    return false;
#else
    if (t->front_nr > 0) {
        *out = VANE_ENT_SVC(vane_front_at(t, 0));
        return true;
    }
    if (t->back_leftmost) {
        *out = t->back_min_svc;
        return true;
    }
    return false;
#endif
}



static inline bool vane_key_less(const vane_node_t *e,
                                       uint64_t service, uint64_t fifo_seq) {
    return VANE_ENT_SVC(e) < service ||
           (VANE_ENT_SVC(e) == service && VANE_ENT_FIFO(e) < fifo_seq);
}

static inline uint32_t vane_lower_bound(struct vane_tree *t,
                                              uint64_t service, uint64_t fifo_seq) {
    uint32_t lo = 0;
    uint32_t hi = t->front_nr;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const vane_node_t *e = vane_front_at(t, mid);
        if (vane_key_less(e, service, fifo_seq))
            lo = mid + 1U;
        else
            hi = mid;
    }
    return lo;
}

static inline void vane_front_insert_at(struct vane_tree *t,
                                              vane_node_t *se, uint32_t idx) {
    uint32_t nr = t->front_nr;
    uint32_t k;
    if (nr == 0)
        t->front_head = 0;
#ifdef VANE_SCANOPT
    if (idx == nr) {
        /* Append: single store, no shift loop setup. */
        vane_front_entry(t, idx)->se = se;
        VANE_ENT_SET_TAG(se, 1);
        t->front_nr++;
#ifdef VANE_OPT
        if (idx == 0) {
            t->min_node = se;
            t->min_svc = VANE_ENT_SVC(se);
        }
#ifndef VANE_OPT_TRIM
        t->front_max_svc = VANE_ENT_SVC(se);
#endif
#endif
        return;
    }
#endif
    if (idx * 2U <= nr) {
        /* Shift the smaller head-side segment into the free slot before
         * the head (cost idx moves; inserting a new minimum is O(1)). */
        t->front_head =
            (uint8_t)((t->front_head - 1U) & (VANE_FRONT_CAP - 1U));
        for (k = 0; k < idx; k++) {
            struct vane_entry *dst = vane_front_entry(t, k);
            *dst = *vane_front_entry(t, k + 1U);
        }
        vane_front_entry(t, idx)->se = se;
    } else {
        for (k = nr; k > idx; k--) {
            struct vane_entry *dst = vane_front_entry(t, k);
            *dst = *vane_front_entry(t, k - 1U);
        }
        vane_front_entry(t, idx)->se = se;
    }
    VANE_ENT_SET_TAG(se, 1);
    t->front_nr++;
#ifdef VANE_OPT
    if (idx == 0) {
        t->min_node = se;
        t->min_svc = VANE_ENT_SVC(se);
    }
#ifndef VANE_OPT_TRIM
    if (idx == nr)
        t->front_max_svc = VANE_ENT_SVC(se);
#endif
#endif
}

/* Insert assuming front slack.  Fast paths cover the common
 * new-minimum (wake at floor) and append (increasing requeue) cases. */
VANE_CORE_INLINE void vane_front_insert_sorted(struct vane_tree *t,
                                           vane_node_t *se) {
    uint32_t idx;
    if (t->front_nr == 0) {
        idx = 0;
#ifdef VANE_SCANOPT
    } else if (VANE_ENT_SVC(se) < t->min_svc ||
               (VANE_ENT_SVC(se) == t->min_svc &&
                VANE_ENT_FIFO(se) < VANE_ENT_FIFO(t->min_node))) {
        /* New-minimum test on the cached minimum service: no head
         * dereference unless the services tie exactly. */
        idx = 0;
    } else if (vane_cmp_node(se, vane_front_at(t, t->front_nr - 1)) > 0) {
        idx = t->front_nr;
    } else {
        idx = vane_lower_bound(t, VANE_ENT_SVC(se), VANE_ENT_FIFO(se));
    }
    vane_front_insert_at(t, se, idx);
}

#else
    } else if (vane_cmp_node(se, vane_front_at(t, 0)) < 0) {
        idx = 0;
    } else if (vane_cmp_node(se, vane_front_at(t, t->front_nr - 1)) > 0) {
        idx = t->front_nr;
    } else {
        idx = vane_lower_bound(t, VANE_ENT_SVC(se), VANE_ENT_FIFO(se));
    }
    vane_front_insert_at(t, se, idx);
}
#endif

#define VANE_BACK_NOT_LEFTMOST 1U /* caller proved se >= backing minimum */
#define VANE_BACK_KNOWN_LEFTMOST 2U /* se is below every backing key */

VANE_CORE_INLINE void vane_back_insert_hint(struct vane_tree *t,
                                        vane_node_t *se, unsigned hints) {
    struct rb_node **link = &t->back.rb_node;
    struct rb_node *parent = NULL;
    bool leftmost = true;
    bool rightmost = true;

    VANE_ENT_SET_TAG(se, 0);
    if (!t->back.rb_node) {
        /* empty: link root below */
    } else if ((hints & VANE_BACK_KNOWN_LEFTMOST) ||
               (!(hints & VANE_BACK_NOT_LEFTMOST) &&
                t->back_leftmost &&
                vane_cmp_back_min(t, se) < 0)) {
        /* Leftmost fast path: the cached minimum has a NULL left child. */
        parent = t->back_leftmost;
        link = &parent->rb_left;
        rightmost = false;
    } else if (t->back_rightmost &&
#if defined(VANE_OPT) && !defined(VANE_OPT_TRIM)
               (VANE_ENT_SVC(se) > t->back_max_svc ||
                (VANE_ENT_SVC(se) == t->back_max_svc &&
                 VANE_ENT_FIFO(se) > VANE_ENT_FIFO(t->back_rightmost)))) {
#else
               vane_cmp_node(se, t->back_rightmost) > 0) {
#endif
        /* Rightmost fast path: se exceeds every backing key. */
        parent = t->back_rightmost;
        link = &parent->rb_right;
        leftmost = false;
    } else {
        while (*link) {
            parent = *link;
            vane_node_t *curr = parent;
            if (vane_cmp_node(se, curr) < 0) {
                link = &parent->rb_left;
                rightmost = false;
            } else {
                link = &parent->rb_right;
                leftmost = false;
            }
        }
    }

    rb_link_node(se, parent, link);
    rb_insert_color(se, &t->back);
    if (leftmost) {
        t->back_leftmost = se;
        t->back_min_svc = VANE_ENT_SVC(se);
        t->back_min_fifo = VANE_ENT_FIFO(se);
#ifdef VANE_OPT
        if (t->front_nr == 0) {
            t->min_node = se;
            t->min_svc = VANE_ENT_SVC(se);
        }
#endif
    }
    if (rightmost) {
        t->back_rightmost = se;
#if defined(VANE_OPT) && !defined(VANE_OPT_TRIM)
        t->back_max_svc = VANE_ENT_SVC(se);
#endif
    }
}

static inline void vane_back_insert(struct vane_tree *t,
                                          vane_node_t *se) {
    vane_back_insert_hint(t, se, 0);
}

VANE_CORE_INLINE void vane_back_remove(struct vane_tree *t, vane_node_t *se) {
    bool was_leftmost = t->back_leftmost == se;
#if defined(VANE_OPT) && !defined(VANE_OPT_TRIM)
    bool was_rightmost = t->back_rightmost == se;
#endif
    VANE_ENT_SET_TAG(se, 0);
    if (was_leftmost)
        t->back_leftmost = rb_next(se);
    if (t->back_rightmost == se)
        t->back_rightmost = rb_prev(se);
    rb_erase(se, &t->back);
    if (was_leftmost) {
        vane_back_min_refresh(t);
#ifdef VANE_OPT
        if (t->front_nr == 0) {
            t->min_node = vane_back_min_ent(t);
            t->min_svc = t->back_min_svc;
        }
#endif
    }
#if defined(VANE_OPT) && !defined(VANE_OPT_TRIM)
    if (was_rightmost)
        t->back_max_svc = t->back_rightmost
            ? VANE_ENT_SVC(t->back_rightmost)
            : 0;
#endif
    se->__rb_parent_color = 0;
    se->rb_left = NULL;
    se->rb_right = NULL;
}

VANE_CORE_INLINE void vane_insert(struct vane_tree *t, vane_node_t *se) {
    if (t->front_nr < VANE_FRONT_CAP) {
        if (!t->back.rb_node) {
            vane_front_insert_sorted(t, se);
            return;
        }
        if (vane_cmp_back_min(t, se) < 0) {
            vane_front_insert_sorted(t, se);
            return;
        }
        /* Slack in the front, but se belongs behind the backing minimum:
         * direct backing insert (caller proved se >= backing min). */
        vane_back_insert_hint(t, se, VANE_BACK_NOT_LEFTMOST);
        return;
    }

    /* Front full (prefix): keys below the front maximum enter the front
     * and evict its maximum into the backing tree; larger keys go
     * straight there.  The evicted maximum precedes every old backing
     * key, so its backing insert is the known-leftmost fast path. */
    {
        vane_node_t *last_se =
            vane_front_at(t, VANE_FRONT_CAP - 1);
        if (vane_cmp_node(se, last_se) < 0) {
            vane_node_t *evicted = last_se;
            uint32_t idx = vane_lower_bound(t, VANE_ENT_SVC(se), VANE_ENT_FIFO(se));
            uint32_t i;
            for (i = VANE_FRONT_CAP - 1; i > idx; i--) {
                struct vane_entry *dst = vane_front_entry(t, i);
                *dst = *vane_front_entry(t, i - 1);
            }
            vane_front_entry(t, idx)->se = se;
            VANE_ENT_SET_TAG(se, 1);
#ifdef VANE_OPT
            if (idx == 0) {
                t->min_node = se;
                t->min_svc = VANE_ENT_SVC(se);
            }
#ifndef VANE_OPT_TRIM
            t->front_max_svc =
                VANE_ENT_SVC(vane_front_at(t, VANE_FRONT_CAP - 1));
#endif
#endif
            vane_back_insert_hint(t, evicted,
                                         VANE_BACK_KNOWN_LEFTMOST);
        } else {
            vane_back_insert(t, se);
        }
    }
}

static inline void vane_front_remove_at(struct vane_tree *t,
                                               vane_node_t *se, uint32_t idx) {
    uint32_t nr = t->front_nr;
    uint32_t k;
#ifdef VANE_SCANOPT
    if (idx == nr - 1U) {
        /* Tail removal: no moves at all. */
        t->front_nr--;
        if (t->front_nr == 0)
            t->front_head = 0;
#ifdef VANE_OPT
        if (idx == 0) {
            if (t->front_nr > 0) {
                t->min_node = vane_front_at(t, 0);
                t->min_svc = VANE_ENT_SVC(t->min_node);
            } else {
                t->min_node = vane_back_min_ent(t);
                t->min_svc = t->back_min_svc;
            }
        }
#ifndef VANE_OPT_TRIM
        t->front_max_svc = t->front_nr > 0
            ? VANE_ENT_SVC(vane_front_at(t, t->front_nr - 1U))
            : 0;
#endif
#endif
        VANE_ENT_SET_TAG(se, 0);
        se->__rb_parent_color = 0;
        se->rb_left = NULL;
        se->rb_right = NULL;
        return;
    }
#endif
    if (idx * 2U <= nr - 1U) {
        /* Shift the smaller head-side segment; removing the minimum
         * (idx==0) is a single head increment. */
        for (k = idx; k > 0; k--) {
            struct vane_entry *dst = vane_front_entry(t, k);
            *dst = *vane_front_entry(t, k - 1U);
        }
        t->front_head =
            (uint8_t)((t->front_head + 1U) & (VANE_FRONT_CAP - 1U));
    } else {
        for (k = idx; k + 1U < nr; k++) {
            struct vane_entry *dst = vane_front_entry(t, k);
            *dst = *vane_front_entry(t, k + 1U);
        }
    }
    t->front_nr--;
    if (t->front_nr == 0)
        t->front_head = 0;
#ifdef VANE_OPT
    if (idx == 0) {
        if (t->front_nr > 0) {
            t->min_node = vane_front_at(t, 0);
            t->min_svc = VANE_ENT_SVC(t->min_node);
        } else {
            t->min_node = vane_back_min_ent(t);
            t->min_svc = t->back_min_svc;
        }
    }
#ifndef VANE_OPT_TRIM
    if (idx == nr - 1U) {
        t->front_max_svc = t->front_nr > 0
            ? VANE_ENT_SVC(vane_front_at(t, t->front_nr - 1U))
            : 0;
    }
#endif
#endif
    VANE_ENT_SET_TAG(se, 0);
    se->__rb_parent_color = 0;
    se->rb_left = NULL;
    se->rb_right = NULL;
}

VANE_CORE_INLINE void vane_remove(struct vane_tree *t, vane_node_t *se) {
    uint32_t i;
    /* Tier tag (no entity size increase): backing entities skip the
     * front scan entirely.  This covers the dispatch-minimum and the
     * arbitrary backing-removal cases. */
    if (!VANE_ENT_TAG(se)) {
        vane_back_remove(t, se);
        return;
    }
#ifdef VANE_OPT
    {
        /* Physical two-run scan: pointer increments only, no modular
         * index arithmetic per step. */
        uint32_t head = t->front_head;
        uint32_t end = head + t->front_nr;
        uint32_t lim = end < VANE_FRONT_CAP ? end : VANE_FRONT_CAP;
        uint32_t p;
        for (p = head; p < lim; p++) {
            if (t->front[p].se == se) {
                vane_front_remove_at(t, se, p - head);
                return;
            }
        }
        if (end > VANE_FRONT_CAP) {
            uint32_t lim2 = end - VANE_FRONT_CAP;
            for (p = 0; p < lim2; p++) {
                if (t->front[p].se == se) {
                    vane_front_remove_at(t, se,
                                                 p + VANE_FRONT_CAP - head);
                    return;
                }
            }
        }
        vane_back_remove(t, se);
        return;
    }
#endif
    for (i = 0; i < t->front_nr; i++) {
        if (vane_front_at(t, i) == se) {
            /* No refill/promotion on removal (v2): the front is allowed
             * to stay partially populated or drain entirely; the global
             * minimum then comes from the backing leftmost.  Entries
             * re-enter the front only via insertion of a key preceding
             * every backing key.  This removes the v1 batch-refill
             * latency spike and promotion/demotion thrashing. */
            vane_front_remove_at(t, se, i);
            return;
        }
    }
    vane_back_remove(t, se);
}

VANE_CORE_INLINE void vane_rebase(struct vane_tree *t, uint64_t delta) {

    bool any_clamped = false;
    uint32_t i;
    for (i = 0; i < t->front_nr; i++) {
        if (VANE_ENT_SVC(vane_front_at(t, i)) < delta) {
            any_clamped = true;
            break;
        }
    }
    if (!any_clamped) {
        for (struct rb_node *n = t->back_leftmost; n; n = rb_next(n)) {
            vane_node_t *se = n;
            if (VANE_ENT_SVC(se) < delta) {
                any_clamped = true;
                break;
            }
        }
    }

    if (!any_clamped) {
        /* Uniform shift preserves order in both tiers. */
        for (i = 0; i < t->front_nr; i++) {
            VANE_ENT_SET_SVC(vane_front_at(t, i), VANE_ENT_SVC(vane_front_at(t, i)) - delta);
        }
        for (struct rb_node *n = t->back_leftmost; n; n = rb_next(n)) {
            vane_node_t *se = n;
            VANE_ENT_SET_SVC(se, VANE_ENT_SVC(se) - delta);
        }
        vane_back_min_refresh(t); /* keys shifted; cache must follow */
#ifdef VANE_OPT
        if (t->min_node)
            t->min_svc -= delta;
#ifndef VANE_OPT_TRIM
        if (t->front_nr > 0)
            t->front_max_svc -= delta;
        t->back_max_svc = t->back_rightmost
            ? VANE_ENT_SVC(t->back_rightmost)
            : 0;
#endif
#endif
        return;
    }

    /* Clamping can reorder keys: detach every queued entity onto a list
     * threaded through rb_right (no allocation, no stack array), adjust
     * services, then re-insert exactly.  Order of the list is irrelevant
     * because vane_insert restores exact order. */
    vane_node_t *list_head = NULL;
    for (i = 0; i < t->front_nr; i++) {
        vane_node_t *se = vane_front_at(t, i);
        VANE_ENT_SET_SVC(se, (VANE_ENT_SVC(se) > delta) ? (VANE_ENT_SVC(se) - delta) : 0);
        se->__rb_parent_color = 0;
        se->rb_left = NULL;
        se->rb_right = (struct rb_node *)list_head;
        list_head = se;
    }
    struct rb_node *n = t->back_leftmost;
    while (n) {
        struct rb_node *next = rb_next(n);
        vane_node_t *se = n;
        VANE_ENT_SET_SVC(se, (VANE_ENT_SVC(se) > delta) ? (VANE_ENT_SVC(se) - delta) : 0);
        se->__rb_parent_color = 0;
        se->rb_left = NULL;
        se->rb_right = (struct rb_node *)list_head;
        list_head = se;
        n = next;
    }
    t->front_nr = 0;
    t->front_head = 0;
    t->back = RB_ROOT;
    t->back_leftmost = NULL;
    t->back_rightmost = NULL;
    t->back_min_svc = 0;
    t->back_min_fifo = 0;
#ifdef VANE_OPT
    t->min_node = NULL;
    t->min_svc = 0;
#ifndef VANE_OPT_TRIM
    t->front_max_svc = 0;
    t->back_max_svc = 0;
#endif
#endif

    while (list_head) {
        vane_node_t *se = list_head;
        list_head = (vane_node_t *)se->rb_right;
        se->__rb_parent_color = 0;
        se->rb_left = NULL;
        se->rb_right = NULL;
        vane_insert(t, se);
    }
}
/* Ordered iteration: front entries in exact order, then backing
 * in-order traversal. */
struct vane_iter {
    const struct vane_tree *tree;
    struct rb_node *node;
    uint32_t idx;
    bool in_back;
};

static inline vane_node_t *vane_iter_begin(const struct vane_tree *t,
                                           struct vane_iter *it) {
    it->tree = t;
    it->idx = 0;
    it->node = NULL;
    it->in_back = false;
    if (t->front_nr > 0)
        return vane_front_at(t, 0);
    it->in_back = true;
    it->node = t->back_leftmost ? t->back_leftmost : rb_first(&t->back);
    return it->node;
}

static inline vane_node_t *vane_iter_next(struct vane_iter *it) {
    if (!it->in_back) {
        it->idx++;
        if (it->idx < it->tree->front_nr)
            return vane_front_at(it->tree, it->idx);
        it->in_back = true;
        it->node = it->tree->back_leftmost
                       ? it->tree->back_leftmost
                       : rb_first(&it->tree->back);
        return it->node;
    }
    if (it->node)
        it->node = rb_next(it->node);
    return it->node;
}

/* Structural validation (core invariants only; adapter adds its own
 * membership/floor/count checks).  On success *count_out (if non-NULL)
 * receives front+backing occupancy. */
static inline bool vane_validate_core(const struct vane_tree *t,
                                      uint32_t *count_out) {
    if (!rb_validate_tree(&t->back))
        return false;
    if (t->front_nr > VANE_FRONT_CAP)
        return false;
    if (t->back.rb_node != NULL) {
        if (t->back_leftmost != rb_first(&t->back))
            return false;
        if (t->back_rightmost != rb_last(&t->back))
            return false;
        {
            const vane_node_t *bm = t->back_leftmost;
            if (VANE_ENT_SVC(bm) != t->back_min_svc ||
                VANE_ENT_FIFO(bm) != t->back_min_fifo)
                return false;
        }
#ifndef VANE_OPT_TRIM
#ifdef VANE_OPT
        {
            const vane_node_t *bx = t->back_rightmost;
            if ((bx ? VANE_ENT_SVC(bx) : 0) != t->back_max_svc)
                return false;
        }
#endif
#endif
    } else if (t->back_leftmost != NULL || t->back_rightmost != NULL) {
        return false;
    }
    uint32_t count = 0;
    vane_node_t *prev = NULL;
    for (uint32_t i = 0; i < t->front_nr; i++) {
        vane_node_t *se = vane_front_at(t, i);
        if (!se || VANE_ENT_TAG(se) == 0)
            return false;
        if (prev && vane_cmp_node(prev, se) >= 0)
            return false;
        for (uint32_t j = 0; j < i; j++)
            if (vane_front_at(t, j) == se)
                return false;
        prev = se;
        count++;
    }
#ifdef VANE_OPT
    {
        vane_node_t *expected_min = t->front_nr > 0
            ? vane_front_at(t, 0)
            : (t->back_leftmost ? (vane_node_t *)t->back_leftmost : NULL);
        if (expected_min != t->min_node)
            return false;
        if (expected_min && t->min_svc != VANE_ENT_SVC(expected_min))
            return false;
        if (!expected_min && t->min_svc != 0 && t->front_nr == 0)
            return false;
#ifndef VANE_OPT_TRIM
        if (t->front_nr > 0 &&
            VANE_ENT_SVC(vane_front_at(t, t->front_nr - 1U)) != t->front_max_svc)
            return false;
#endif
    }
#endif
    {
        struct rb_node *n = t->back.rb_node ? rb_first(&t->back) : NULL;
        vane_node_t *bprev = prev;
        while (n) {
            vane_node_t *se = (vane_node_t *)n;
            if (VANE_ENT_TAG(se) != 0)
                return false;
            if (bprev && vane_cmp_node(bprev, se) >= 0)
                return false;
            bprev = se;
            count++;
            n = rb_next(n);
        }
    }
    if (count_out)
        *count_out = count;
    return true;
}

#endif /* VANE_GENERIC */
#endif /* LIB_VANE_TREE_H */
