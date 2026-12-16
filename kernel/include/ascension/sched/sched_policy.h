#ifndef SCHED_POLICY_H
#define SCHED_POLICY_H

#if defined(SCHED_POLICY_BACKEND_PULSE)
#include "pulse.h"
typedef struct pulse_rq sched_rq_t;
typedef struct pulse_entity sched_entity_t;
#else
#include <ascension/sched/eevdf.h>
typedef struct eevdf_rq sched_rq_t;
typedef struct sched_entity sched_entity_t;
#endif

static inline void sched_pol_rq_init(sched_rq_t *rq) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_rq_init(rq);
#else
    eevdf_rq_init(rq);
#endif
}

static inline void sched_pol_entity_init(sched_entity_t *se, int nice, uint64_t slice_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_entity_init(se, nice, slice_ns);
#else
    eevdf_entity_init(se, nice, slice_ns);
#endif
}

static inline void sched_pol_set_nice(sched_entity_t *se, int nice) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_set_nice(se, nice);
#else
    eevdf_set_nice(se, nice);
#endif
}

static inline void sched_pol_set_slice(sched_entity_t *se, uint64_t slice_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_set_slice(se, slice_ns);
#else
    eevdf_set_slice(se, slice_ns);
#endif
}

static inline void sched_pol_sync_weight(sched_entity_t *se, uint32_t eff_w, uint32_t base_w, int effective_nice) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    (void)base_w;
    (void)effective_nice;
    pulse_set_weight(se, eff_w);
#else
    if (eff_w != se->weight) {
        se->weight = eff_w;
        se->wmult = (eff_w == base_w) ? nice_to_wmult(effective_nice)
                                      : eevdf_calc_wmult(eff_w);
        se->deadline = calc_deadline(se->vruntime, se->slice_ns, se->weight, se->wmult);
        se->min_deadline = se->deadline;
    }
#endif
}

static inline void sched_pol_inherit(sched_entity_t *child, const sched_entity_t *parent,
                                     int nice, bool inherit_custom_slice) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    child->custom_slice = false;
    pulse_set_nice(child, nice);
    if (parent->custom_slice && inherit_custom_slice)
        pulse_set_slice(child, parent->slice_ns);
#else
    child->custom_slice = false;
    eevdf_set_nice(child, nice);
    if (parent->custom_slice && inherit_custom_slice)
        eevdf_set_slice(child, parent->slice_ns);
#endif
}

static inline void sched_pol_place_new(sched_rq_t *rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_place_new(rq, se);
#else
    eevdf_place_entity(rq, se, true);
#endif
}

static inline void sched_pol_wake(sched_rq_t *dst_rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_wake(dst_rq, se);
#else
    eevdf_place_entity(dst_rq, se, false);
#endif
}

static inline void sched_pol_enqueue(sched_rq_t *rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_enqueue_entity(rq, se);
#else
    eevdf_enqueue_entity(rq, se);
#endif
}

static inline void sched_pol_dequeue(sched_rq_t *rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_dequeue_entity(rq, se);
#else
    eevdf_dequeue_entity(rq, se);
#endif
}

static inline void sched_pol_account_curr(sched_rq_t *rq, uint64_t now_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_update_curr(rq, now_ns);
#else
    eevdf_update_curr(rq, now_ns);
#endif
}

static inline void sched_pol_block(sched_rq_t *rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_note_block(rq, se);
#else
    eevdf_note_block(rq, se);
#endif
}

static inline void sched_pol_put_prev(sched_rq_t *rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_put_prev_entity(rq, se);
#else
    eevdf_put_prev_entity(rq, se);
#endif
}

static inline void sched_pol_prepare_requeue(sched_rq_t *rq, sched_entity_t *se, bool voluntary_yield) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_prepare_requeue(rq, se, voluntary_yield);
#else
    if (voluntary_yield) {
        if (rq->rb_leftmost) {
            struct sched_entity *left = rb_entry(rq->rb_leftmost, struct sched_entity, rb_node);
            if (se->vruntime < left->vruntime + se->slice_ns)
                se->vruntime = left->vruntime + se->slice_ns;
        }
        se->deadline = calc_deadline(se->vruntime, se->slice_ns, se->weight, se->wmult);
        se->min_deadline = se->deadline;
    } else if (se->deadline <= se->vruntime) {
        se->deadline = calc_deadline(se->vruntime, se->slice_ns, se->weight, se->wmult);
        se->min_deadline = se->deadline;
    }
#endif
}

static inline sched_entity_t *sched_pol_peek(sched_rq_t *rq) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_peek_next_entity(rq);
#else
    return eevdf_peek_eligible_entity(rq);
#endif
}

static inline sched_entity_t *sched_pol_pick(sched_rq_t *rq) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_pick_next_entity(rq);
#else
    return eevdf_pick_next_entity(rq);
#endif
}

static inline void sched_pol_dispatch(sched_rq_t *rq, sched_entity_t *se, uint64_t now_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_set_next_entity(rq, se, now_ns);
#else
    eevdf_set_next_entity(rq, se);
    se->exec_start_ns = now_ns;
#endif
}

static inline uint64_t sched_pol_remaining_quantum_ns(const sched_rq_t *rq,
                                                      const sched_entity_t *se,
                                                      uint64_t now_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_remaining_quantum_ns(rq, se, now_ns);
#else
    uint64_t remaining_ns = se->slice_ns;
    if (rq->nr_running) {
        uint64_t used = eevdf_curr_runtime(rq, se, now_ns);
        remaining_ns = used < remaining_ns ? remaining_ns - used : 1;
        uint64_t virtual_left = se->deadline > se->vruntime
                                    ? se->deadline - se->vruntime : 0;
        uint64_t request_left = (uint64_t)(((__uint128_t)virtual_left *
                                            se->weight) / EEVDF_NICE_0_WEIGHT);
        if (request_left < remaining_ns)
            remaining_ns = request_left ? request_left : 1;
    }
    return remaining_ns;
#endif
}

static inline bool sched_pol_should_preempt(sched_rq_t *rq, sched_entity_t *curr,
                                            sched_entity_t *woken, uint64_t now_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_check_preempt(rq, curr, woken, now_ns);
#else
    (void)now_ns;
    return eevdf_check_preempt(rq, curr, woken);
#endif
}

static inline bool sched_pol_tick_needs_preempt(sched_rq_t *rq, sched_entity_t *curr, uint64_t now_ns) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    if (pulse_remaining_quantum_ns(rq, curr, now_ns) == 0ULL)
        return true;
    struct pulse_entity *cand = pulse_peek_next_entity(rq);
    return (cand && pulse_check_preempt(rq, curr, cand, now_ns));
#else
    uint64_t exec_delta = eevdf_curr_runtime(rq, curr, now_ns);
    if (curr->vruntime >= curr->deadline || exec_delta >= curr->slice_ns)
        return true;
    if (exec_delta >= EEVDF_INTERACTIVE_MIN_GRANULARITY_NS) {
        struct sched_entity *cand = eevdf_peek_eligible_entity(rq);
        if (cand && eevdf_check_preempt(rq, curr, cand))
            return true;
    }
    return false;
#endif
}

static inline void sched_pol_single_task_tick(sched_rq_t *rq, sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    if (rq && se && rq->nr_running == 0 && se->remaining_ns == 0)
        se->remaining_ns = se->slice_ns;
#else
    (void)rq;
    (void)se;
#endif
}

static inline void sched_pol_migrate_queued(sched_rq_t *src_rq, sched_rq_t *dst_rq,
                                          sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    pulse_migrate_queued(src_rq, dst_rq, se);
#else
    if (src_rq && se->on_rq)
        eevdf_dequeue_entity(src_rq, se);
    eevdf_migrate_entity(src_rq, dst_rq, se);
#endif
}

static inline bool sched_pol_validate_rq(const sched_rq_t *rq) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_validate_rq(rq);
#else
    return eevdf_validate_rq(rq);
#endif
}

#if defined(SCHED_POLICY_BACKEND_PULSE)
typedef struct pulse_iter sched_pol_iter_t;
#else
typedef struct {
    struct rb_node *node;
} sched_pol_iter_t;
#endif

static inline sched_entity_t *sched_pol_iter_begin(const sched_rq_t *rq, sched_pol_iter_t *it) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_iter_begin(rq, it);
#else
    it->node = rb_first(&rq->tasks_tree);
    return it->node ? rb_entry(it->node, sched_entity_t, rb_node) : NULL;
#endif
}

static inline sched_entity_t *sched_pol_iter_next(sched_pol_iter_t *it) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return pulse_iter_next(it);
#else
    if (it->node)
        it->node = rb_next(it->node);
    return it->node ? rb_entry(it->node, sched_entity_t, rb_node) : NULL;
#endif
}

/* Inspection / lifecycle getters */
static inline uint32_t sched_pol_rq_nr_running(const sched_rq_t *rq) { return rq->nr_running; }
static inline uint64_t sched_pol_rq_floor(const sched_rq_t *rq) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return rq->floor;
#else
    return rq->vtime;
#endif
}
static inline uint64_t sched_pol_rq_total_weight(const sched_rq_t *rq) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    (void)rq;
    return 0;
#else
    return rq->total_weight;
#endif
}
static inline bool sched_pol_se_on_rq(const sched_entity_t *se) { return se->on_rq; }
static inline bool sched_pol_se_initialized(const sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return se->initialized;
#else
    return se->vruntime != 0;
#endif
}
static inline uint32_t sched_pol_se_weight(const sched_entity_t *se) { return se->weight; }
static inline uint64_t sched_pol_se_service(const sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return se->service;
#else
    return se->vruntime;
#endif
}
static inline uint64_t sched_pol_se_deadline(const sched_entity_t *se) {
#if defined(SCHED_POLICY_BACKEND_PULSE)
    return se->service + se->remaining_ns;
#else
    return se->deadline;
#endif
}
static inline uint64_t sched_pol_se_slice_ns(const sched_entity_t *se) { return se->slice_ns; }
static inline uint16_t sched_pol_se_critical_depth(const sched_entity_t *se) { return se->critical_depth; }
static inline bool sched_pol_se_custom_slice(const sched_entity_t *se) { return se->custom_slice; }
static inline uint64_t sched_pol_se_sum_exec_ns(const sched_entity_t *se) { return se->prev_sum_exec_ns; }
/* Exact runtime including the not-yet-accounted tail of the running entity.
 * Caller keeps IRQs masked on se's CPU so update_curr cannot interleave. */
static inline uint64_t sched_pol_se_runtime_now_ns(const sched_rq_t *rq,
                                                   const sched_entity_t *se,
                                                   uint64_t now_ns) {
    uint64_t sum = se->prev_sum_exec_ns;
#if defined(SCHED_POLICY_BACKEND_PULSE)
    bool valid = se->exec_start_valid;
#else
    bool valid = se->exec_start_ns != 0;
#endif
    if (rq && rq->curr == se && valid && now_ns > se->exec_start_ns)
        sum += now_ns - se->exec_start_ns;
    return sum;
}
static inline bool sched_pol_rq_is_curr(const sched_rq_t *rq, const sched_entity_t *se) { return rq->curr == se; }
static inline void sched_pol_clear_curr_if(sched_rq_t *rq, const sched_entity_t *se) {
    if (rq->curr == se)
        rq->curr = NULL;
}
static inline void sched_pol_resume_exec_start(sched_rq_t *rq, sched_entity_t *se, uint64_t now_ns) {
    if (se) {
        se->exec_start_ns = now_ns;
#if defined(SCHED_POLICY_BACKEND_PULSE)
        se->exec_start_valid = true;
#endif
    }
    if (rq && rq->curr) {
        rq->curr->exec_start_ns = now_ns;
#if defined(SCHED_POLICY_BACKEND_PULSE)
        rq->curr->exec_start_valid = true;
#endif
    }
}

#endif /* SCHED_POLICY_H */
