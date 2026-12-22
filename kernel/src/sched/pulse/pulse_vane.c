/*
 * PULSE adapter implementation for the generic VANE Tree core.
 * Hot paths are in pulse_vane.h / lib/vane_tree.h (static inline);
 * this TU owns the cold scheduler-facing paths: rebase wrapper
 * (curr/floor/rebase-count accounting stays PULSE-owned),
 * structural validation with scheduler membership checks, and the
 * Window successor walk used by pulse_select_candidate.
 */
#include <ascension/sched/pulse_vane.h>

#ifdef PULSE_RQ_BACKEND_VANE

void pulse_maybe_rebase(struct pulse_rq *rq) {
    if (rq->floor < PULSE_REBASE_THRESHOLD || rq->floor == 0)
        return;

    uint64_t delta = rq->floor;
    if (rq->curr)
        rq->curr->service = (rq->curr->service > delta) ? (rq->curr->service - delta) : 0;
    vane_rebase(&rq->vane, delta);
    rq->floor = 0;
}

bool pulse_vane_validate(const struct pulse_rq *rq) {
    if (!rq)
        return false;
    if (rq->curr && rq->curr->on_rq)
        return false;
    if (rq->curr && rq->curr->service < rq->floor)
        return false;
    if (rq->nr_running == 0) {
        return PULSE_VANE_FRONT_NR(rq) == 0 && rq->vane.back.rb_node == NULL &&
               vane_back_leftmost(&rq->vane) == NULL &&
               rq->vane.back_rightmost == NULL &&
               vane_raw_min(&rq->vane) == NULL;
    }
    uint32_t count = 0;
    if (!vane_validate_core(&rq->vane, &count))
        return false;
    /* Scheduler membership checks the generic core cannot know. */
    for (uint32_t i = 0; i < PULSE_VANE_FRONT_NR(rq); i++) {
        const struct pulse_entity *se =
            (const struct pulse_entity *)vane_front_at(&rq->vane, i);
        if (!se->on_rq || se->service < rq->floor)
            return false;
    }
    {
        struct rb_node *n = rq->vane.back.rb_node ? rb_first(&rq->vane.back) : NULL;
        while (n) {
            const struct pulse_entity *se =
                rb_entry(n, struct pulse_entity, rb_node);
            if (!se->on_rq || se->service < rq->floor)
                return false;
            n = rb_next(n);
        }
    }
    return count == rq->nr_running;
}

#endif /* PULSE_RQ_BACKEND_VANE */
