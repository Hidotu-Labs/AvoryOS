#include <ascension/sched/pulse.h>
#include <ascension/lib/kernel_address.h>
#ifdef PULSE_RQ_BACKEND_VANE
#include <ascension/sched/pulse_vane.h>
#endif


static inline bool pulse_ptr_sane(const void *p) {
    return (uint64_t)p >= KERNEL_ADDRESS_MIN;
}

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

static void pulse_bucket_insert_overflow(struct pulse_rq *rq, struct pulse_entity *se) {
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

static void pulse_bucket_insert(struct pulse_rq *rq, struct pulse_entity *se) {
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

static void pulse_bucket_remove(struct pulse_rq *rq, struct pulse_entity *se) {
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

static void pulse_maybe_rebase(struct pulse_rq *rq) {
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

static void pulse_insert_tree(struct pulse_rq *rq, struct pulse_entity *se) {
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

static void pulse_maybe_rebase(struct pulse_rq *rq) {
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

void pulse_rq_init(struct pulse_rq *rq) {
    if (!rq)
        return;
#ifdef PULSE_RQ_BACKEND_BUCKET
    for (uint32_t i = 0; i < PULSE_BUCKET_COUNT; i++) {
        rq->buckets[i].head = NULL;
        rq->buckets[i].tail = NULL;
    }
    rq->bucket_bmp = 0;
    rq->win_idx = 0;
    rq->overflow_tree = RB_ROOT;
    rq->overflow_leftmost = NULL;
#elif defined(PULSE_RQ_BACKEND_VANE)
    vane_init(&rq->vane);
#else
    rq->tasks_tree = RB_ROOT;
    rq->rb_leftmost = NULL;
    rq->rb_rightmost = NULL;
#endif
    rq->floor = 0;
    rq->next_fifo_seq = 1;
    rq->nr_running = 0;
    rq->curr = NULL;
#if !defined(PULSE_RQ_BACKEND_VANE) && !defined(PULSE_RQ_SLIM) && !defined(PULSE_RQ_SLIM48)
    rq->yield_skip = NULL;
#endif
    rq->curr_start_exec_ns = 0;
#if !defined(PULSE_RQ_SLIM48) && !defined(PULSE_RQ_BACKEND_VANE)
    rq->rebase_count = 0;
#endif
    rq->boost_budget_ns = 0;
    rq->budget_refill_rem = 0;
    rq->curr_boosted = false;
    rq->wake_tokens = 0;
#ifdef PULSE_BISTABILITY_TRACE
    rq->tr_preempt_yes_svc = 0;
    rq->tr_preempt_yes_win = 0;
    rq->tr_preempt_no_mingran = 0;
    rq->tr_preempt_no_other = 0;
    rq->tr_pick_raw_min = 0;
    rq->tr_pick_win_overtake = 0;
    rq->tr_pick_nonmin_unboosted = 0;
    rq->tr_bkt_multi_head = 0;
    rq->tr_bkt_head_gt_tail = 0;
    rq->tr_floor_quantized = 0;
#endif
}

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

void pulse_entity_init(struct pulse_entity *se, int nice, uint64_t slice_ns) {
    if (!se)
        return;
    se->rb_node.__rb_parent_color = 0;
    se->rb_node.rb_left = NULL;
    se->rb_node.rb_right = NULL;
#ifdef PULSE_RQ_BACKEND_BUCKET
    se->bucket_slot = -1;
#endif
    se->service = 0;
    se->block_debt = 0;
    se->fifo_seq = 0;
    se->nice_value = (int8_t)nice;
    se->weight = nice_to_weight(nice);
    se->service_rem = 0;
#ifdef PULSE_ENTITY_SLICE32
    {
        uint64_t sl = slice_ns ? slice_ns : eevdf_calc_slice_for_nice(nice);
        if (sl > UINT32_MAX)
            sl = UINT32_MAX;
        se->slice_ns = (uint32_t)sl;
        se->remaining_ns = (uint32_t)sl;
    }
#else
    se->slice_ns = slice_ns ? slice_ns : eevdf_calc_slice_for_nice(nice);
    se->remaining_ns = se->slice_ns;
#endif
    se->exec_start_ns = 0;
    se->prev_sum_exec_ns = 0;
    se->critical_depth = 0;
    se->burst_exec_us = 0;
    se->last_burst_us = 0;
    se->on_rq = false;
    se->initialized = false;
    se->custom_slice = (slice_ns != 0);
    se->exec_start_valid = false;
    se->was_blocked = false;
    se->wake_token = false;
#ifdef PULSE_RQ_BACKEND_VANE
    se->vane_in_front = 0;
#endif
}

void pulse_set_nice(struct pulse_entity *se, int nice) {
    if (!se)
        return;
    se->nice_value = (int8_t)nice;
    int effective = se->critical_depth ? -20 : nice;
    uint32_t new_weight = nice_to_weight(effective);
    pulse_set_weight(se, new_weight);
    if (!se->custom_slice) {
        se->slice_ns = eevdf_calc_slice_for_nice(nice);
        if (se->remaining_ns > se->slice_ns)
            se->remaining_ns = se->slice_ns;
    }
}

void pulse_set_weight(struct pulse_entity *se, uint32_t new_weight) {
    if (!se)
        return;
    if (new_weight < PULSE_MIN_WEIGHT)
        new_weight = PULSE_MIN_WEIGHT;
    else if (new_weight > PULSE_MAX_WEIGHT)
        new_weight = PULSE_MAX_WEIGHT;

    uint32_t old_weight = se->weight ? se->weight : EEVDF_NICE_0_WEIGHT;
    if (new_weight != old_weight) {
        /* Rescale carried fractional remainder into [0, new_weight - 1]. */
        se->service_rem = (uint32_t)(((uint64_t)se->service_rem * new_weight) / old_weight);
        se->weight = new_weight;
    }
}

void pulse_set_slice(struct pulse_entity *se, uint64_t slice_ns) {
    if (!se)
        return;
    if (slice_ns < EEVDF_MIN_SLICE_NS)
        slice_ns = EEVDF_MIN_SLICE_NS;
    if (slice_ns > EEVDF_MAX_SLICE_NS)
        slice_ns = EEVDF_MAX_SLICE_NS;
    se->slice_ns = slice_ns;
    se->remaining_ns = slice_ns;
    se->custom_slice = true;
}

void pulse_place_new(struct pulse_rq *rq, struct pulse_entity *se) {
    if (!rq || !se || !pulse_ptr_sane(rq) || !pulse_ptr_sane(se))
        return;
    se->service = rq->floor;
    se->service_rem = 0;
    se->block_debt = 0;
    se->remaining_ns = se->slice_ns;
    se->initialized = true;
}

void pulse_wake(struct pulse_rq *dst_rq, struct pulse_entity *se) {
    if (!dst_rq || !se || !pulse_ptr_sane(dst_rq) || !pulse_ptr_sane(se))
        return;
    if (!se->initialized) {
        pulse_place_new(dst_rq, se);
        return;
    }
    se->service = dst_rq->floor + se->block_debt;
    se->remaining_ns = se->slice_ns;
    if (se->was_blocked) {
        bool tok = (se->last_burst_us <= PULSE_SHORT_BURST_US);
        if (tok && !se->wake_token && se->on_rq)
            dst_rq->wake_tokens++;
        se->wake_token = tok;
        se->was_blocked = false;
    }
}

__attribute__((optimize("O3"))) void pulse_enqueue_entity(struct pulse_rq *rq, struct pulse_entity *se) {
    if (!rq || !se || !pulse_ptr_sane(rq) || !pulse_ptr_sane(se) || se->on_rq)
        return;

    if (!se->initialized)
        pulse_place_new(rq, se);
    if (se->service < rq->floor)
        se->service = rq->floor;

    se->fifo_seq = rq->next_fifo_seq++;
#ifdef PULSE_RQ_BACKEND_BUCKET
    pulse_bucket_insert(rq, se);
#elif defined(PULSE_RQ_BACKEND_VANE)
    pulse_vane_insert(rq, se);
#else
    /* Phase-2: the former dirty-node clear here was redundant and is
     * removed.  pulse_insert_tree always calls rb_link_node(), which
     * unconditionally overwrites __rb_parent_color, rb_left and rb_right
     * (kernel/src/lib/rbtree.h) before rb_insert_color() reads them, and
     * rb_erase()/pulse_dequeue_entity already clear the node on removal.
     * No path inserts a node without going through rb_link_node(). */
    pulse_insert_tree(rq, se);
#endif
    rq->nr_running++;
    se->on_rq = true;
    if (se->wake_token)
        rq->wake_tokens++;
    pulse_update_floor(rq);
}

__attribute__((optimize("O3"))) void pulse_dequeue_entity(struct pulse_rq *rq, struct pulse_entity *se) {
    if (!rq || !se || !pulse_ptr_sane(rq) || !pulse_ptr_sane(se) || !se->on_rq)
        return;
    if (se->wake_token)
        rq->wake_tokens--;

#ifdef PULSE_RQ_BACKEND_BUCKET
    pulse_bucket_remove(rq, se);
    rq->nr_running--;
    se->on_rq = false;
    /* Phase 8B: promote is a no-op when win_idx already sits at the floor
     * bucket and nothing is in overflow (target clamped to floor_idx,
     * loop finds no overflow). Skip exactly that case. */
    if (rq->overflow_leftmost || rq->win_idx != (rq->floor >> PULSE_BUCKET_SHIFT))
        pulse_bucket_promote(rq);
#elif defined(PULSE_RQ_BACKEND_VANE)
    pulse_vane_remove(rq, se);
    rq->nr_running--;
    se->on_rq = false;
#else
    if (rq->rb_leftmost == &se->rb_node)
        rq->rb_leftmost = rb_next(&se->rb_node);
    if (rq->rb_rightmost == &se->rb_node)
        rq->rb_rightmost = rb_prev(&se->rb_node);

    rb_erase(&se->rb_node, &rq->tasks_tree);
    rq->nr_running--;
    se->on_rq = false;

    se->rb_node.__rb_parent_color = 0;
    se->rb_node.rb_left = NULL;
    se->rb_node.rb_right = NULL;
#endif
}

__attribute__((optimize("O3"))) void pulse_update_curr(struct pulse_rq *rq, uint64_t now_ns) {
    if (!rq || !rq->curr)
        return;

    struct pulse_entity *curr = rq->curr;
    if (!curr->exec_start_valid) {
        curr->exec_start_ns = now_ns;
        curr->exec_start_valid = true;
        return;
    }
    if (now_ns <= curr->exec_start_ns)
        return;

    uint64_t delta_exec_ns = now_ns - curr->exec_start_ns;
    curr->exec_start_ns = now_ns;
    curr->prev_sum_exec_ns += delta_exec_ns;

    if (curr->remaining_ns > delta_exec_ns)
        curr->remaining_ns -= delta_exec_ns;
    else
        curr->remaining_ns = 0;

    uint64_t burst = curr->burst_exec_us + (delta_exec_ns + 999ULL) / 1000ULL;
    curr->burst_exec_us = burst > UINT16_MAX ? UINT16_MAX : (uint16_t)burst;
    if (__builtin_expect(!curr->custom_slice && !curr->critical_depth, 1)) {
        /* Phase 8B: for non-custom entities slice_ns <= base slice always
         * (set at init/set_nice to base; note_block can only shorten it).
         * So burst*4000 < slice_ns proves burst*4000 < base and the calc
         * can be skipped exactly; compute base at most once. */
        uint64_t b4 = (uint64_t)curr->burst_exec_us * 4000ULL;
        /* Exact common-case skip: at nice 0, slice_ns == base slice means
         * the restore assignment would be a no-op, so omit the calc. */
        if (__builtin_expect(b4 >= curr->slice_ns &&
            !(curr->nice_value == 0 && curr->slice_ns == EEVDF_BASE_SLICE_NS), 0)) {
            uint64_t base = eevdf_calc_slice_for_nice(curr->nice_value);
            if (b4 >= base)
                curr->slice_ns = base;
        }
    }

    uint64_t delta_s = pulse_calc_delta_service(delta_exec_ns, curr->weight,
                                                &curr->service_rem);
    curr->service += delta_s;

    if (__builtin_expect(rq->curr_boosted, 0)) {
        int64_t charge = (delta_exec_ns > (uint64_t)INT64_MAX)
                             ? INT64_MAX : (int64_t)delta_exec_ns;
        int64_t next_b = rq->boost_budget_ns - charge;
        if (next_b < PULSE_BUDGET_MIN_DEBT_NS)
            next_b = PULSE_BUDGET_MIN_DEBT_NS;
        rq->boost_budget_ns = next_b;
    } else if (rq->nr_running > 0) {
        /* Contended ordinary execution: 1 ns credit per 4 ns executed. */
        uint64_t total = delta_exec_ns + (uint64_t)rq->budget_refill_rem;
        rq->budget_refill_rem = (uint8_t)(total & 3ULL);
        int64_t refill = (int64_t)(total >> 2);
        int64_t next_b = rq->boost_budget_ns + refill;
        if (next_b > PULSE_BUDGET_CAP_NS)
            next_b = PULSE_BUDGET_CAP_NS;
        rq->boost_budget_ns = next_b;
    }

    pulse_update_floor(rq);
#ifdef PULSE_RQ_BACKEND_BUCKET
    if (rq->nr_running > 0 &&
        (rq->overflow_leftmost || rq->win_idx != (rq->floor >> PULSE_BUCKET_SHIFT)))
        pulse_bucket_promote(rq);
#endif
    if (__builtin_expect(rq->floor >= PULSE_REBASE_THRESHOLD, 0))
        pulse_maybe_rebase(rq);
}

void pulse_note_block(struct pulse_rq *rq, struct pulse_entity *se) {
    if (!se)
        return;
#ifdef PULSE_ENTITY_COMPACT
    /* Shared slot: exec_start_ns (curr lifetime) must be retired before
     * block_debt (sleeping lifetime) is written into the same slot. */
    se->exec_start_ns = 0;
    se->exec_start_valid = false;
#endif
    if (rq)
        se->block_debt = (se->service > rq->floor) ? (se->service - rq->floor) : 0;
    se->last_burst_us = se->burst_exec_us;
    se->was_blocked = true;
    pulse_token_clear(rq, se);
    if (!se->custom_slice && !se->critical_depth) {
        uint64_t base = eevdf_calc_slice_for_nice(se->nice_value);
        uint64_t predicted = (uint64_t)se->burst_exec_us * 4000ULL;
        if (predicted < EEVDF_MIN_SLICE_NS)
            predicted = EEVDF_MIN_SLICE_NS;
        se->slice_ns = predicted < base ? predicted : base;
    }
    se->burst_exec_us = 0;
#ifndef PULSE_ENTITY_COMPACT
    se->exec_start_ns = 0;
    se->exec_start_valid = false;
#endif
}

void pulse_put_prev_entity(struct pulse_rq *rq, struct pulse_entity *se) {
    if (!rq || !se)
        return;
    se->exec_start_ns = 0;
    se->exec_start_valid = false;
    if (rq->curr == se)
        rq->curr = NULL;
    rq->curr_boosted = false;
    /* Do NOT call pulse_update_floor(rq) here: prev may be in a transient
     * state before re-enqueue in sched_schedule(). Advancing floor while prev
     * is absent from both curr and tasks_tree would jump floor to a queued
     * low-weight peer and erase prev's service advantage. */
}

void pulse_prepare_requeue(struct pulse_rq *rq, struct pulse_entity *se, bool voluntary_yield) {
    if (!rq || !se)
        return;
    se->was_blocked = false;
    pulse_token_clear(rq, se);
    if (voluntary_yield) {
        /* Phase 8A: a voluntary yield surrenders the remaining quantum but
         * grants nothing. The entity is requeued at its real service
         * position and selection stays pure min-service (+Window). The
         * pre-Phase-8 one-shot yield_skip bypass let a frequently-yielding
         * heavy task force a full peer dispatch on every yield, collapsing
         * weighted fairness (ratio 4.0 -> ~1.0 at 1ms yield intervals,
         * host-simulated on the real pulse.c). No service charge is added
         * and no debt is forgiven: exec time already accounted via
         * pulse_update_curr remains fully in se->service. */
        se->remaining_ns = se->slice_ns;
    } else if (se->remaining_ns == 0) {
        se->remaining_ns = se->slice_ns;
    }
}

#if defined(PULSE_RQ_BACKEND_BUCKET) && PULSE_WINDOW_ENABLED
static struct pulse_entity *pulse_bucket_next_entity(const struct pulse_rq *rq,
                                                     const struct pulse_entity *se) {
    if (!se)
        return NULL;
    if (se->bucket_slot >= 0) {
        if (se->q_next)
            return se->q_next;
        uint32_t slot = (uint32_t)se->bucket_slot;
        uint32_t cur_slot = (uint32_t)(rq->win_idx & PULSE_BUCKET_MASK);
        uint32_t rel = (slot - cur_slot) & PULSE_BUCKET_MASK;
        uint64_t rot = (cur_slot == 0)
                           ? rq->bucket_bmp
                           : ((rq->bucket_bmp >> cur_slot) |
                              (rq->bucket_bmp << (64U - cur_slot)));
        uint64_t mask = (rel < 63U) ? (~0ULL << (rel + 1U)) : 0ULL;
        uint64_t rem = rot & mask;
        if (rem) {
            uint32_t nrel = (uint32_t)__builtin_ctzll(rem);
            uint32_t nslot = (uint32_t)((rq->win_idx + nrel) & PULSE_BUCKET_MASK);
            return rq->buckets[nslot].head;
        }
        return rq->overflow_leftmost
                   ? rb_entry(rq->overflow_leftmost, struct pulse_entity, rb_node)
                   : NULL;
    }
    struct rb_node *next = rb_next(&se->rb_node);
    return next ? rb_entry(next, struct pulse_entity, rb_node) : NULL;
}
#endif

static struct pulse_entity *pulse_select_candidate(const struct pulse_rq *rq,
                                                   struct pulse_entity *min_se) {
#if PULSE_WINDOW_ENABLED
    /* Phase 8D: no queued wake tokens -> no candidate can be boosted;
     * skip budget check and successor traversal entirely. */
    if (!min_se || rq->wake_tokens == 0)
        return min_se;
    if (rq->boost_budget_ns < PULSE_MIN_BOOST_SLICE_NS)
        return min_se;
    if (min_se->wake_token && min_se->last_burst_us <= PULSE_SHORT_BURST_US)
        return min_se;

    uint64_t limit = (min_se->service <= UINT64_MAX - PULSE_WINDOW_NS)
                         ? (min_se->service + PULSE_WINDOW_NS) : UINT64_MAX;
#ifdef PULSE_RQ_BACKEND_BUCKET
    {
    struct pulse_entity *cand = pulse_bucket_next_entity(rq, min_se);
    for (uint32_t k = 0; k < PULSE_LOOKAHEAD_K && cand;
         k++, cand = pulse_bucket_next_entity(rq, cand)) {
        if (cand->service > limit)
            break;
        if (cand->wake_token && cand->last_burst_us <= PULSE_SHORT_BURST_US)
            return cand;
    }
    }
#elif defined(PULSE_RQ_BACKEND_VANE)
    {
    struct pulse_entity *cand = pulse_vane_window_candidate(rq, min_se, limit);
    if (cand)
        return cand;
    }
#else
    {
    struct rb_node *n = rb_next(&min_se->rb_node);
    for (uint32_t k = 0; k < PULSE_LOOKAHEAD_K && n; k++, n = rb_next(n)) {
        struct pulse_entity *cand = rb_entry(n, struct pulse_entity, rb_node);
        if (cand->service > limit)
            break;
        if (cand->wake_token && cand->last_burst_us <= PULSE_SHORT_BURST_US)
            return cand;
    }
    }
#endif
#else
    (void)rq;
#endif
    return min_se;
}

struct pulse_entity *pulse_peek_next_entity(struct pulse_rq *rq) {
    if (!rq)
        return NULL;
#ifdef PULSE_RQ_BACKEND_BUCKET
    struct pulse_entity *min_se = pulse_bucket_raw_min(rq);
    if (!min_se)
        return NULL;
#elif defined(PULSE_RQ_BACKEND_VANE)
    struct pulse_entity *min_se = pulse_vane_raw_min(rq);
    if (!min_se)
        return NULL;
#else
    if (!rq->rb_leftmost)
        return NULL;
    struct pulse_entity *min_se = rb_entry(rq->rb_leftmost, struct pulse_entity, rb_node);
#endif
    return pulse_select_candidate(rq, min_se);
}

__attribute__((optimize("O3"))) struct pulse_entity *pulse_pick_next_entity(struct pulse_rq *rq) {
    if (!rq)
        return NULL;
#ifdef PULSE_RQ_BACKEND_BUCKET
    struct pulse_entity *min_se = pulse_bucket_raw_min(rq);
    if (!min_se)
        return NULL;
#elif defined(PULSE_RQ_BACKEND_VANE)
    struct pulse_entity *min_se = pulse_vane_raw_min(rq);
    if (!min_se)
        return NULL;
#else
    if (!rq->rb_leftmost)
        return NULL;
    struct pulse_entity *min_se = rb_entry(rq->rb_leftmost, struct pulse_entity, rb_node);
#endif
    return pulse_select_candidate(rq, min_se);
}

__attribute__((optimize("O3"))) void pulse_set_next_entity(struct pulse_rq *rq, struct pulse_entity *se, uint64_t now_ns) {
    if (!rq || !se)
        return;
    bool boosted = false;
    if (PULSE_WINDOW_ENABLED && __builtin_expect(se->wake_token, 0) &&
        se->last_burst_us <= PULSE_SHORT_BURST_US &&
        rq->boost_budget_ns >= PULSE_MIN_BOOST_SLICE_NS) {
#ifdef PULSE_RQ_BACKEND_BUCKET
        struct pulse_entity *raw_min = pulse_bucket_raw_min(rq);
        boosted = (raw_min && se != raw_min);
#elif defined(PULSE_RQ_BACKEND_VANE)
        struct pulse_entity *raw_min = pulse_vane_raw_min(rq);
        boosted = (raw_min && se != raw_min);
#else
        boosted = (rq->rb_leftmost && &se->rb_node != rq->rb_leftmost);
#endif
    }
#ifdef PULSE_BISTABILITY_TRACE
#ifdef PULSE_RQ_BACKEND_BUCKET
    struct pulse_entity *raw_min_tr = pulse_bucket_raw_min(rq);
    bool overtook_tr = (raw_min_tr && se != raw_min_tr);
    if (raw_min_tr && raw_min_tr->bucket_slot >= 0) {
        struct pulse_bucket_list *b = &rq->buckets[(uint32_t)raw_min_tr->bucket_slot];
        if (b->head && b->head != b->tail) {
            rq->tr_bkt_multi_head++;
            if (b->head->service > b->tail->service)
                rq->tr_bkt_head_gt_tail++;
        }
    }
#elif defined(PULSE_RQ_BACKEND_VANE)
    struct pulse_entity *raw_min_tr = pulse_vane_raw_min(rq);
    bool overtook_tr = (raw_min_tr && se != raw_min_tr);
#else
    bool overtook_tr = (rq->rb_leftmost && &se->rb_node != rq->rb_leftmost);
#endif
    if (!overtook_tr)
        rq->tr_pick_raw_min++;
    else if (boosted)
        rq->tr_pick_win_overtake++;
    else
        rq->tr_pick_nonmin_unboosted++;
#endif
    pulse_token_clear(rq, se);

    if (se->on_rq)
        pulse_dequeue_entity(rq, se);
    rq->curr = se;
    rq->curr_boosted = boosted;
    rq->curr_start_exec_ns = se->prev_sum_exec_ns;
    se->exec_start_ns = now_ns;
    se->exec_start_valid = true;
    if (se->remaining_ns == 0)
        se->remaining_ns = se->slice_ns;
    if (boosted) {
        uint64_t cap = (uint64_t)rq->boost_budget_ns;
        if (cap > PULSE_BOOST_CAP_NS)
            cap = PULSE_BOOST_CAP_NS;
        if (se->remaining_ns > cap)
            se->remaining_ns = cap;
    }
    pulse_update_floor(rq);
}

uint64_t pulse_remaining_quantum_ns(const struct pulse_rq *rq,
                                    const struct pulse_entity *se,
                                    uint64_t now_ns) {
    if (!se)
        return 0;
    if (rq && rq->curr == se) {
        if (se->remaining_ns == 0)
            return 0ULL;
        uint64_t tail = (se->exec_start_valid && now_ns > se->exec_start_ns)
                            ? (now_ns - se->exec_start_ns) : 0ULL;
        return (tail < se->remaining_ns) ? (se->remaining_ns - tail) : 0ULL;
    }
    return se->remaining_ns ? se->remaining_ns : se->slice_ns;
}

bool pulse_check_preempt(struct pulse_rq *rq, struct pulse_entity *curr,
                         struct pulse_entity *woken, uint64_t now_ns) {
    if (!rq || !curr || !woken)
        return false;

    /* Current task exhausted its physical request. */
    uint64_t tail = (rq->curr == curr && curr->exec_start_valid && now_ns > curr->exec_start_ns)
                        ? (now_ns - curr->exec_start_ns) : 0;
    if (curr->remaining_ns <= tail)
        return true;

    bool interactive = (woken->weight > curr->weight ||
                        woken->nice_value < 0 ||
                        woken->slice_ns < curr->slice_ns);

    uint64_t min_gran = interactive ? EEVDF_INTERACTIVE_MIN_GRANULARITY_NS
                                    : EEVDF_MIN_GRANULARITY_NS;
    if (pulse_curr_runtime(rq, curr, now_ns) < min_gran) {
#ifdef PULSE_BISTABILITY_TRACE
        rq->tr_preempt_no_mingran++;
#endif
        return false;
    }

    uint32_t rem_tmp = 0;
    uint64_t gran_s = interactive
                          ? 0
                          : pulse_calc_delta_service(EEVDF_WAKEUP_GRANULARITY_NS,
                                                     woken->weight, &rem_tmp);
    if ((woken->service + gran_s) <= curr->service) {
#ifdef PULSE_BISTABILITY_TRACE
        rq->tr_preempt_yes_svc++;
#endif
        return true;
    }

#if PULSE_WINDOW_ENABLED
    if (!rq->curr_boosted && woken->wake_token &&
        woken->last_burst_us <= PULSE_SHORT_BURST_US &&
        rq->boost_budget_ns >= PULSE_MIN_BOOST_SLICE_NS &&
        pulse_curr_runtime(rq, curr, now_ns) >= EEVDF_INTERACTIVE_MIN_GRANULARITY_NS) {
        uint64_t win_limit = (curr->service <= UINT64_MAX - PULSE_WINDOW_NS)
                                 ? (curr->service + PULSE_WINDOW_NS) : UINT64_MAX;
        if (woken->service <= win_limit) {
#ifdef PULSE_BISTABILITY_TRACE
            rq->tr_preempt_yes_win++;
#endif
            return true;
        }
    }
#endif
#ifdef PULSE_BISTABILITY_TRACE
    rq->tr_preempt_no_other++;
#endif
    return false;
}

void pulse_migrate_queued(struct pulse_rq *src_rq, struct pulse_rq *dst_rq,
                          struct pulse_entity *se) {
    if (!se || !dst_rq)
        return;
    uint64_t debt = (src_rq && se->service > src_rq->floor)
                        ? (se->service - src_rq->floor) : 0;
    if (src_rq && se->on_rq) {
        pulse_dequeue_entity(src_rq, se);
        pulse_update_floor(src_rq);
    }
    se->service = dst_rq->floor + debt;
}

void pulse_critical_change(struct pulse_rq *rq, struct pulse_entity *se,
                           bool enter, uint32_t eff_weight) {
    if (!rq || !se)
        return;
    bool change = false;
    if (enter) {
        if (se->critical_depth != UINT16_MAX)
            change = (se->critical_depth++ == 0);
    } else if (se->critical_depth) {
        change = (--se->critical_depth == 0);
    }
    if (!change)
        return;

    bool queued = se->on_rq;
    if (queued)
        pulse_dequeue_entity(rq, se);
    pulse_set_weight(se, eff_weight);
    se->service = rq->floor;
    se->service_rem = 0;
#ifdef PULSE_ENTITY_COMPACT
    /* Curr entity: exec_start_ns is live in the shared slot and
     * block_debt is dead while running (next note_block rewrites it);
     * clearing it here would corrupt the running timestamp.  Queued
     * entities were dequeued above and off-rq entities have no live
     * exec_start, so the clear is safe exactly when !valid. */
    if (!se->exec_start_valid)
        se->block_debt = 0;
#else
    se->block_debt = 0;
#endif
    if (queued)
        pulse_enqueue_entity(rq, se);
    else
        pulse_update_floor(rq);
}

bool pulse_validate_rq(const struct pulse_rq *rq) {
    if (!rq)
        return false;
    if (rq->curr && rq->curr->on_rq)
        return false;
    if (rq->curr && rq->curr->service < rq->floor)
        return false;

#ifdef PULSE_RQ_BACKEND_BUCKET
    if (!rb_validate_tree(&rq->overflow_tree))
        return false;
    if (rq->nr_running == 0) {
        if (rq->bucket_bmp != 0 || rq->overflow_tree.rb_node != NULL ||
            rq->overflow_leftmost != NULL)
            return false;
    }
    uint32_t count = 0;
    uint32_t cur_slot = (uint32_t)(rq->win_idx & PULSE_BUCKET_MASK);
    for (uint32_t rel = 0; rel < PULSE_BUCKET_COUNT; rel++) {
        uint32_t slot = (cur_slot + rel) & PULSE_BUCKET_MASK;
        const struct pulse_bucket_list *b = &rq->buckets[slot];
        bool bit = (rq->bucket_bmp & (1ULL << slot)) != 0;
        if (bit != (b->head != NULL))
            return false;
        if (!b->head && b->tail)
            return false;
        struct pulse_entity *se = b->head;
        struct pulse_entity *prev_se = NULL;
        while (se) {
            if (!se->on_rq || se->bucket_slot != (int8_t)slot)
                return false;
            if (se->q_prev != prev_se)
                return false;
            if (se->service < rq->floor)
                return false;
            if ((se->service >> PULSE_BUCKET_SHIFT) != rq->win_idx + rel)
                return false;
            prev_se = se;
            count++;
            se = se->q_next;
        }
        if (prev_se != b->tail)
            return false;
    }

    if (rq->overflow_tree.rb_node == NULL) {
        if (rq->overflow_leftmost != NULL)
            return false;
    } else {
        struct rb_node *n = rb_first(&rq->overflow_tree);
        if (n != rq->overflow_leftmost)
            return false;
        struct pulse_entity *prev = NULL;
        while (n) {
            struct pulse_entity *se = rb_entry(n, struct pulse_entity, rb_node);
            if (!se->on_rq || se->bucket_slot != -1)
                return false;
            if (se->service < rq->floor)
                return false;
            if ((se->service >> PULSE_BUCKET_SHIFT) < rq->win_idx + PULSE_BUCKET_COUNT)
                return false;
            if (prev && pulse_cmp_entity(prev, se) >= 0)
                return false;
            prev = se;
            count++;
            n = rb_next(n);
        }
    }
    return count == rq->nr_running;
#elif defined(PULSE_RQ_BACKEND_VANE)
    return pulse_vane_validate(rq);
#else
    if (!rb_validate_tree(&rq->tasks_tree))
        return false;
    if (rq->tasks_tree.rb_node == NULL)
        return (rq->nr_running == 0 && rq->rb_leftmost == NULL &&
                rq->rb_rightmost == NULL);

    struct rb_node *n = rb_first(&rq->tasks_tree);
    if (n != rq->rb_leftmost)
        return false;
    if (rb_last(&rq->tasks_tree) != rq->rb_rightmost)
        return false;

    uint32_t count = 0;
    struct pulse_entity *prev = NULL;
    while (n) {
        struct pulse_entity *se = rb_entry(n, struct pulse_entity, rb_node);
        if (!se->on_rq)
            return false;
        if (se->service < rq->floor)
            return false;
        if (prev && pulse_cmp_entity(prev, se) >= 0)
            return false;
        prev = se;
        count++;
        n = rb_next(n);
    }

    return count == rq->nr_running;
#endif
}

struct pulse_entity *pulse_iter_begin(const struct pulse_rq *rq, struct pulse_iter *it) {
    if (!rq || !it)
        return NULL;
#ifdef PULSE_RQ_BACKEND_BUCKET
    it->rq = rq;
    it->curr = NULL;
    it->ov_node = NULL;
    it->rel = 0;
    it->in_overflow = false;
    for (uint32_t rel = 0; rel < PULSE_BUCKET_COUNT; rel++) {
        uint32_t slot = (uint32_t)((rq->win_idx + rel) & PULSE_BUCKET_MASK);
        if (rq->buckets[slot].head) {
            it->rel = rel;
            it->curr = rq->buckets[slot].head;
            return it->curr;
        }
    }
    it->in_overflow = true;
    it->ov_node = rq->overflow_leftmost ? rq->overflow_leftmost
                                        : rb_first(&rq->overflow_tree);
    return it->ov_node ? rb_entry(it->ov_node, struct pulse_entity, rb_node) : NULL;
#elif defined(PULSE_RQ_BACKEND_VANE)
    return pulse_vane_iter_begin(rq, it);
#else
    it->node = rb_first(&rq->tasks_tree);
    return it->node ? rb_entry(it->node, struct pulse_entity, rb_node) : NULL;
#endif
}

struct pulse_entity *pulse_iter_next(struct pulse_iter *it) {
    if (!it)
        return NULL;
#ifdef PULSE_RQ_BACKEND_BUCKET
    if (!it->in_overflow) {
        if (it->curr && it->curr->q_next) {
            it->curr = it->curr->q_next;
            return it->curr;
        }
        for (uint32_t rel = it->rel + 1U; rel < PULSE_BUCKET_COUNT; rel++) {
            uint32_t slot = (uint32_t)((it->rq->win_idx + rel) & PULSE_BUCKET_MASK);
            if (it->rq->buckets[slot].head) {
                it->rel = rel;
                it->curr = it->rq->buckets[slot].head;
                return it->curr;
            }
        }
        it->in_overflow = true;
        it->curr = NULL;
        it->ov_node = it->rq->overflow_leftmost
                          ? it->rq->overflow_leftmost
                          : rb_first(&it->rq->overflow_tree);
        return it->ov_node ? rb_entry(it->ov_node, struct pulse_entity, rb_node) : NULL;
    }
    if (it->ov_node)
        it->ov_node = rb_next(it->ov_node);
    return it->ov_node ? rb_entry(it->ov_node, struct pulse_entity, rb_node) : NULL;
#elif defined(PULSE_RQ_BACKEND_VANE)
    return pulse_vane_iter_next(it);
#else
    if (it->node)
        it->node = rb_next(it->node);
    return it->node ? rb_entry(it->node, struct pulse_entity, rb_node) : NULL;
#endif
}
