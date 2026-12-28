#include "pulse_internal.h"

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
                        /* Short bursts predict a short slice. Clearly
                         * shorter only: workers with nearly equal bursts
                         * would keep interrupting each other. */
                        woken->slice_ns <= curr->slice_ns / 2);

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
