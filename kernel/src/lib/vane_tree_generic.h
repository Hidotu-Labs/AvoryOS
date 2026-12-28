/* Included by vane_tree.h only: the generic front core (VANE_GENERIC). */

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
