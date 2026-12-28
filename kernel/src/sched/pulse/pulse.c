#include "pulse_internal.h"

static inline bool pulse_ptr_sane(const void *p) {
    return (uint64_t)p >= KERNEL_ADDRESS_MIN;
}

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
