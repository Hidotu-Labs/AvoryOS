#ifndef SCHED_PULSE_VANE_H
#define SCHED_PULSE_VANE_H

#include <ascension/sched/pulse.h>

/*
 * PULSE adapter for the generic VANE Tree core (lib/vane_tree.h).
 *
 * The core (front buffer, RB backing, cached minimum, ordering,
 * iteration, structural validation) is fully specialized here to
 * pulse_entity via the VANE_ENT_* hooks defined in pulse.h.  This
 * header owns only the scheduler-facing glue that must stay visibly
 * paired with pulse.c's common enqueue/dequeue/dispatch paths:
 * insert/remove entry points (zero-cost wrappers over the core),
 * the floor update (scheduler accounting), the raw-minimum accessor
 * used by pick/peek/set-next, and iteration entry points.
 * Cold paths (rebase wrapper, structural validation with
 * scheduler checks, Window successor walk) live in pulse_vane.c.
 */
#ifdef PULSE_RQ_BACKEND_VANE

/* Accessors vane_nr_get/set are defined in pulse.h (after struct
 * pulse_rq) so every TU including pulse.h satisfies the core. */
#define PULSE_VANE_FRONT_NR(rq) ((rq)->vane_front_nr)

static inline __attribute__((always_inline)) void pulse_vane_insert(
    struct pulse_rq *rq, struct pulse_entity *se) {
    vane_insert(&rq->vane, (vane_node_t *)se);
}

static inline __attribute__((always_inline)) void pulse_vane_remove(
    struct pulse_rq *rq, struct pulse_entity *se) {
    vane_remove(&rq->vane, (vane_node_t *)se);
}

static inline struct pulse_entity *pulse_vane_raw_min(const struct pulse_rq *rq) {
    return (struct pulse_entity *)vane_raw_min(&rq->vane);
}

static inline __attribute__((always_inline)) void pulse_update_floor(struct pulse_rq *rq) {
    uint64_t min_svc = 0;
    /* Core accessor: the core's cached global minimum. */
    bool have_q = vane_min_svc_of(&rq->vane, &min_svc);
    if (!rq->curr && !have_q)
        return;
    uint64_t minimum = rq->curr ? rq->curr->service : min_svc;
    if (have_q && min_svc < minimum)
        minimum = min_svc;
    if (minimum > rq->floor)
        rq->floor = minimum;
}

static inline struct pulse_entity *pulse_vane_iter_begin(const struct pulse_rq *rq,
                                                         struct pulse_iter *it) {
    return (struct pulse_entity *)vane_iter_begin(&rq->vane, &it->vane_it);
}

static inline struct pulse_entity *pulse_vane_iter_next(struct pulse_iter *it) {
    return (struct pulse_entity *)vane_iter_next(&it->vane_it);
}

/* Cold adapter paths (pulse_vane.c). */
void pulse_maybe_rebase(struct pulse_rq *rq);
bool pulse_vane_validate(const struct pulse_rq *rq);
static inline struct pulse_entity *pulse_vane_window_candidate(
    const struct pulse_rq *rq, struct pulse_entity *min_se, uint64_t limit) {
/* Direct successor walk from the minimum: rb_right links while
     * in the front (the minimum is the front head when the front is
     * non-empty), one transition to the backing leftmost, then RB
     * successors.  Same successor sequence/K/limit semantics as the
     * iterator walk; no iterator state or setup. */
    if (min_se != (struct pulse_entity *)vane_raw_min(&rq->vane))
        return NULL;
    struct pulse_entity *cand = min_se;
    bool in_front = rq->vane_front_nr > 0;
    for (uint32_t looked = 0; looked < PULSE_LOOKAHEAD_K; looked++) {
        struct pulse_entity *nxt;
        if (__builtin_expect(in_front, 1)) {
            nxt = (struct pulse_entity *)cand->rb_node.rb_right;
            if (!nxt) {
                in_front = false;
                nxt = (struct pulse_entity *)vane_back_leftmost(&rq->vane);
            }
        } else {
            struct rb_node *nn = rb_next(&cand->rb_node);
            nxt = nn ? rb_entry(nn, struct pulse_entity, rb_node) : NULL;
        }
        if (!nxt || nxt->service > limit)
            return NULL;
        if (nxt->wake_token && nxt->last_burst_us <= PULSE_SHORT_BURST_US)
            return nxt;
        cand = nxt;
    }
    return NULL;
}

#endif /* PULSE_RQ_BACKEND_VANE */
#endif /* SCHED_PULSE_VANE_H */
