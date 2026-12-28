/* Shared by pulse.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SCHED_PULSE_PULSE_INTERNAL_H
#define SRC_SCHED_PULSE_PULSE_INTERNAL_H

#include <ascension/sched/pulse.h>
#include <ascension/lib/kernel_address.h>
#ifdef PULSE_RQ_BACKEND_VANE
#include <ascension/sched/pulse_vane.h>
#endif

void pulse_set_weight(struct pulse_entity *se, uint32_t new_weight);
__attribute__((optimize("O3"))) void pulse_enqueue_entity(struct pulse_rq *rq, struct pulse_entity *se);
__attribute__((optimize("O3"))) void pulse_dequeue_entity(struct pulse_rq *rq, struct pulse_entity *se);

#ifdef PULSE_RQ_BACKEND_BUCKET
static inline uint32_t pulse_bucket_min_rel(const struct pulse_rq *rq) {
    uint32_t cur_slot = (uint32_t)(rq->win_idx & PULSE_BUCKET_MASK);
    uint64_t rot = (cur_slot == 0)
                       ? rq->bucket_bmp
                       : ((rq->bucket_bmp >> cur_slot) |
                          (rq->bucket_bmp << (64U - cur_slot)));
    return (uint32_t)__builtin_ctzll(rot);
}

static inline struct pulse_entity *pulse_bucket_raw_min(const struct pulse_rq *rq) {
    if (rq->bucket_bmp != 0) {
        uint32_t rel = pulse_bucket_min_rel(rq);
        uint32_t slot = (uint32_t)((rq->win_idx + rel) & PULSE_BUCKET_MASK);
        return rq->buckets[slot].head;
    }
    if (rq->overflow_leftmost)
        return rb_entry(rq->overflow_leftmost, struct pulse_entity, rb_node);
    return NULL;
}

static inline void pulse_bucket_insert_overflow(struct pulse_rq *rq, struct pulse_entity *se) {
    se->rb_node.__rb_parent_color = 0;
    se->rb_node.rb_left = NULL;
    se->rb_node.rb_right = NULL;
    struct rb_node **link = &rq->overflow_tree.rb_node;
    struct rb_node *parent = NULL;
    bool leftmost = true;

    while (*link) {
        parent = *link;
        struct pulse_entity *curr = rb_entry(parent, struct pulse_entity, rb_node);
        if (pulse_cmp_entity(se, curr) < 0) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            leftmost = false;
        }
    }

    rb_link_node(&se->rb_node, parent, link);
    rb_insert_color(&se->rb_node, &rq->overflow_tree);
    if (leftmost)
        rq->overflow_leftmost = &se->rb_node;
    se->bucket_slot = -1;
}

static inline void pulse_bucket_append(struct pulse_rq *rq,
                                       uint32_t slot,
                                       struct pulse_entity *se) {
    /* Phase 8E note: FIFO append retained deliberately. A sorted-insert
     * experiment (head = true bucket minimum) fixed within-bucket ordering
     * error on paper but cost 730cy/enqueue-pair at N=1024 (32-entity bucket
     * lists, pointer chasing), destroying Bucket's O(1) advantage and making
     * it slower than EEVDF at scale. Reverted before landing; see Phase 8
     * report §8E. Within-bucket FIFO ordering error (<=256us service) is a
     * documented Bucket limitation; Bucket stays experimental. */
    struct pulse_bucket_list *b = &rq->buckets[slot];
    se->q_prev = b->tail;
    se->q_next = NULL;
    if (b->tail)
        b->tail->q_next = se;
    else
        b->head = se;
    b->tail = se;
    rq->bucket_bmp |= (1ULL << slot);
    se->bucket_slot = (int8_t)slot;
}

static inline void pulse_bucket_insert(struct pulse_rq *rq, struct pulse_entity *se) {
    if (rq->nr_running == 0 && rq->bucket_bmp == 0 &&
        rq->overflow_tree.rb_node == NULL) {
        rq->win_idx = rq->floor >> PULSE_BUCKET_SHIFT;
    }
    uint64_t idx = se->service >> PULSE_BUCKET_SHIFT;
    uint64_t off = (idx >= rq->win_idx) ? (idx - rq->win_idx) : 0ULL;
    if (off < PULSE_BUCKET_COUNT) {
        uint32_t slot = (uint32_t)(idx & PULSE_BUCKET_MASK);
        pulse_bucket_append(rq, slot, se);
    } else {
        pulse_bucket_insert_overflow(rq, se);
    }
}

static inline void pulse_bucket_remove(struct pulse_rq *rq, struct pulse_entity *se) {
    if (se->bucket_slot >= 0) {
        uint32_t slot = (uint32_t)se->bucket_slot;
        struct pulse_bucket_list *b = &rq->buckets[slot];
        if (se->q_prev)
            se->q_prev->q_next = se->q_next;
        else
            b->head = se->q_next;
        if (se->q_next)
            se->q_next->q_prev = se->q_prev;
        else
            b->tail = se->q_prev;
        if (!b->head)
            rq->bucket_bmp &= ~(1ULL << slot);
        se->q_next = NULL;
        se->q_prev = NULL;
        se->bucket_slot = -1;
    } else {
        if (rq->overflow_leftmost == &se->rb_node)
            rq->overflow_leftmost = rb_next(&se->rb_node);
        rb_erase(&se->rb_node, &rq->overflow_tree);
        se->rb_node.__rb_parent_color = 0;
        se->rb_node.rb_left = NULL;
        se->rb_node.rb_right = NULL;
        se->bucket_slot = -1;
    }
}

static inline __attribute__((always_inline)) void pulse_bucket_promote(struct pulse_rq *rq) {
    if (rq->nr_running == 0) {
        rq->win_idx = rq->floor >> PULSE_BUCKET_SHIFT;
        return;
    }
    uint64_t floor_idx = rq->floor >> PULSE_BUCKET_SHIFT;
    uint64_t target_idx = rq->win_idx;
    if (rq->bucket_bmp != 0) {
        target_idx = rq->win_idx + pulse_bucket_min_rel(rq);
    } else if (rq->overflow_leftmost) {
        struct pulse_entity *ov = rb_entry(rq->overflow_leftmost,
                                           struct pulse_entity, rb_node);
        target_idx = ov->service >> PULSE_BUCKET_SHIFT;
    }
    if (target_idx > floor_idx)
        target_idx = floor_idx;
    if (target_idx > rq->win_idx)
        rq->win_idx = target_idx;

    for (uint32_t n = 0; n < PULSE_PROMOTE_BATCH && rq->overflow_leftmost; n++) {
        struct pulse_entity *ov = rb_entry(rq->overflow_leftmost,
                                           struct pulse_entity, rb_node);
        uint64_t ov_idx = ov->service >> PULSE_BUCKET_SHIFT;
        if (ov_idx >= rq->win_idx + PULSE_BUCKET_COUNT)
            break;
        rq->overflow_leftmost = rb_next(&ov->rb_node);
        rb_erase(&ov->rb_node, &rq->overflow_tree);
        ov->rb_node.__rb_parent_color = 0;
        ov->rb_node.rb_left = NULL;
        ov->rb_node.rb_right = NULL;
        uint32_t slot = (uint32_t)(ov_idx & PULSE_BUCKET_MASK);
        pulse_bucket_append(rq, slot, ov);
    }
}

static inline __attribute__((always_inline)) void pulse_update_floor(struct pulse_rq *rq) {
    if (rq->nr_running == 0) {
        if (rq->curr && rq->curr->service > rq->floor)
            rq->floor = rq->curr->service;
        return;
    }
    uint64_t min_q = UINT64_MAX;
    if (rq->bucket_bmp != 0) {
        uint32_t rel = pulse_bucket_min_rel(rq);
        uint32_t slot = (uint32_t)((rq->win_idx + rel) & PULSE_BUCKET_MASK);
        struct pulse_bucket_list *b = &rq->buckets[slot];
        if (b->head && b->head == b->tail)
            min_q = b->head->service;
        else {
            min_q = (rq->win_idx + rel) << PULSE_BUCKET_SHIFT;
#ifdef PULSE_BISTABILITY_TRACE
            ((struct pulse_rq *)rq)->tr_floor_quantized++;
#endif
        }
    } else if (rq->overflow_leftmost) {
        min_q = rb_entry(rq->overflow_leftmost, struct pulse_entity, rb_node)->service;
    }

    uint64_t minimum = rq->curr ? rq->curr->service : min_q;
    if (min_q < minimum)
        minimum = min_q;
    if (minimum > rq->floor)
        rq->floor = minimum;
}

static inline void pulse_maybe_rebase(struct pulse_rq *rq) {
    if (rq->floor < PULSE_REBASE_THRESHOLD || rq->floor == 0)
        return;

    uint64_t delta = rq->floor;
    if (rq->curr)
        rq->curr->service = (rq->curr->service > delta) ? (rq->curr->service - delta) : 0;

    /* Detach all queued entities into a temporary list, subtract delta, and re-insert. */
    struct pulse_entity *list_head = NULL;
    struct pulse_entity *list_tail = NULL;

    for (uint32_t b = 0; b < PULSE_BUCKET_COUNT; b++) {
        struct pulse_entity *se = rq->buckets[b].head;
        while (se) {
            struct pulse_entity *next = se->q_next;
            se->service = (se->service > delta) ? (se->service - delta) : 0;
            se->q_prev = list_tail;
            se->q_next = NULL;
            if (list_tail)
                list_tail->q_next = se;
            else
                list_head = se;
            list_tail = se;
            se->bucket_slot = -1;
            se = next;
        }
        rq->buckets[b].head = NULL;
        rq->buckets[b].tail = NULL;
    }
    rq->bucket_bmp = 0;

    struct rb_node *ov_n = rq->overflow_leftmost;
    while (ov_n) {
        struct rb_node *next_n = rb_next(ov_n);
        struct pulse_entity *se = rb_entry(ov_n, struct pulse_entity, rb_node);
        se->service = (se->service > delta) ? (se->service - delta) : 0;
        se->rb_node.__rb_parent_color = 0;
        se->rb_node.rb_left = NULL;
        se->rb_node.rb_right = NULL;
        se->q_prev = list_tail;
        se->q_next = NULL;
        if (list_tail)
            list_tail->q_next = se;
        else
            list_head = se;
        list_tail = se;
        se->bucket_slot = -1;
        ov_n = next_n;
    }
    rq->overflow_tree = RB_ROOT;
    rq->overflow_leftmost = NULL;
    rq->win_idx = 0;
    rq->floor = 0;

    uint32_t saved_nr = rq->nr_running;
    rq->nr_running = 0;
    struct pulse_entity *se = list_head;
    while (se) {
        struct pulse_entity *next = se->q_next;
        se->q_next = NULL;
        se->q_prev = NULL;
        pulse_bucket_insert(rq, se);
        rq->nr_running++;
        se = next;
    }
    (void)saved_nr;
#ifndef PULSE_RQ_SLIM48
    rq->rebase_count++;
#endif
}
#elif defined(PULSE_RQ_BACKEND_VANE)
/* VANE core: see lib/vane_tree.h + pulse_vane.h. */
#else
static inline __attribute__((always_inline)) void pulse_update_floor(struct pulse_rq *rq) {
    struct pulse_entity *left = rq->rb_leftmost
        ? rb_entry(rq->rb_leftmost, struct pulse_entity, rb_node) : NULL;
    if (!rq->curr && !left)
        return;

    uint64_t minimum = rq->curr ? rq->curr->service : left->service;
    if (left && left->service < minimum)
        minimum = left->service;
    if (minimum > rq->floor)
        rq->floor = minimum;
}

static inline void pulse_insert_tree(struct pulse_rq *rq, struct pulse_entity *se) {
    struct rb_node **link = &rq->tasks_tree.rb_node;
    struct rb_node *parent = NULL;
    bool leftmost = true;
    bool rightmost = true;

    if (rq->tasks_tree.rb_node && rq->rb_rightmost &&
        pulse_cmp_entity(se, rb_entry(rq->rb_rightmost,
                                      struct pulse_entity, rb_node)) > 0) {
        /* Rightmost fast path (Phase-2 RB optimization): the cached
         * maximum has a NULL right child, so the descent is O(1). */
        parent = rq->rb_rightmost;
        link = &parent->rb_right;
        leftmost = false;
    } else if (rq->tasks_tree.rb_node && rq->rb_leftmost &&
               pulse_cmp_entity(se, rb_entry(rq->rb_leftmost,
                                             struct pulse_entity, rb_node)) < 0) {
        /* Leftmost fast path: same reasoning on the cached minimum. */
        parent = rq->rb_leftmost;
        link = &parent->rb_left;
        rightmost = false;
    } else {
        while (*link) {
            parent = *link;
            struct pulse_entity *curr = rb_entry(parent, struct pulse_entity, rb_node);
            if (pulse_cmp_entity(se, curr) < 0) {
                link = &parent->rb_left;
                rightmost = false;
            } else {
                link = &parent->rb_right;
                leftmost = false;
            }
        }
    }

    rb_link_node(&se->rb_node, parent, link);
    rb_insert_color(&se->rb_node, &rq->tasks_tree);
    if (leftmost)
        rq->rb_leftmost = &se->rb_node;
    if (rightmost)
        rq->rb_rightmost = &se->rb_node;
}

static inline void pulse_maybe_rebase(struct pulse_rq *rq) {
    if (rq->floor < PULSE_REBASE_THRESHOLD || rq->floor == 0)
        return;

    uint64_t delta = rq->floor;
    if (rq->curr)
        rq->curr->service = (rq->curr->service > delta) ? (rq->curr->service - delta) : 0;

    bool any_clamped = false;
    for (struct rb_node *n = rq->rb_leftmost; n; n = rb_next(n)) {
        struct pulse_entity *se = rb_entry(n, struct pulse_entity, rb_node);
        if (se->service < delta) {
            se->service = 0;
            any_clamped = true;
        } else {
            se->service -= delta;
        }
    }

    if (any_clamped && rq->nr_running > 1) {
        struct rb_root new_tree = RB_ROOT;
        struct rb_node *new_leftmost = NULL;
        struct rb_node *new_rightmost = NULL;
        struct rb_node *n = rq->rb_leftmost;
        while (n) {
            struct rb_node *next = rb_next(n);
            struct pulse_entity *se = rb_entry(n, struct pulse_entity, rb_node);
            se->rb_node.__rb_parent_color = 0;
            se->rb_node.rb_left = NULL;
            se->rb_node.rb_right = NULL;

            struct rb_node **link = &new_tree.rb_node;
            struct rb_node *parent = NULL;
            bool leftmost = true;
            bool rightmost = true;
            while (*link) {
                parent = *link;
                struct pulse_entity *c = rb_entry(parent, struct pulse_entity, rb_node);
                if (pulse_cmp_entity(se, c) < 0) {
                    link = &parent->rb_left;
                    rightmost = false;
                } else {
                    link = &parent->rb_right;
                    leftmost = false;
                }
            }
            rb_link_node(&se->rb_node, parent, link);
            rb_insert_color(&se->rb_node, &new_tree);
            if (leftmost)
                new_leftmost = &se->rb_node;
            if (rightmost)
                new_rightmost = &se->rb_node;
            n = next;
        }
        rq->tasks_tree = new_tree;
        rq->rb_leftmost = new_leftmost;
        rq->rb_rightmost = new_rightmost;
    }

    rq->floor = 0;
#ifndef PULSE_RQ_SLIM48
    rq->rebase_count++;
#endif
}
#endif

/* Phase 8D token accounting: wake_tokens counts queued entities whose
 * wake_token is set. Kept exact at every transition site:
 * wake-set (pulse_wake, defensive if already queued), enqueue (+1),
 * dequeue (-1), and clears while queued (set_next/prepare_requeue/
 * note_block via this helper). set_next clears before its dequeue, so
 * the dequeue hook then sees no token: exactly one decrement total. */
static inline void pulse_token_clear(struct pulse_rq *rq, struct pulse_entity *se) {
    if (!se)
        return;
    if (se->wake_token) {
        se->wake_token = false;
        if (rq && se->on_rq)
            rq->wake_tokens--;
    }
}

#endif
