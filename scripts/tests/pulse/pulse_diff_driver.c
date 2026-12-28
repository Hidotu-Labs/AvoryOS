#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#ifdef DIFF_BACKEND_BUCKET
#define PULSE_RQ_BACKEND_BUCKET 1
#define DIFF_SYM(name) bkt_##name
#elif defined(DIFF_BACKEND_VANE)
#define PULSE_RQ_BACKEND_VANE 1
#define DIFF_SYM(name) vane_##name
#else
#define PULSE_RQ_BACKEND_RBTREE 1
#define DIFF_SYM(name) rb_##name
#endif

/* Rename pulse types and functions so both backends link into one binary. */
#define pulse_entity          DIFF_SYM(pulse_entity)
#define pulse_entity_t        DIFF_SYM(pulse_entity_t)
#define pulse_bucket_list     DIFF_SYM(pulse_bucket_list)
#define pulse_rq              DIFF_SYM(pulse_rq)
#define pulse_rq_t            DIFF_SYM(pulse_rq_t)
#define pulse_iter            DIFF_SYM(pulse_iter)
#define pulse_calc_delta_service DIFF_SYM(pulse_calc_delta_service)
#define pulse_curr_runtime    DIFF_SYM(pulse_curr_runtime)
#define pulse_rq_init         DIFF_SYM(pulse_rq_init)
#define pulse_entity_init     DIFF_SYM(pulse_entity_init)
#define pulse_set_nice        DIFF_SYM(pulse_set_nice)
#define pulse_set_weight      DIFF_SYM(pulse_set_weight)
#define pulse_set_slice       DIFF_SYM(pulse_set_slice)
#define pulse_place_new       DIFF_SYM(pulse_place_new)
#define pulse_wake            DIFF_SYM(pulse_wake)
#define pulse_enqueue_entity  DIFF_SYM(pulse_enqueue_entity)
#define pulse_dequeue_entity  DIFF_SYM(pulse_dequeue_entity)
#define pulse_update_curr     DIFF_SYM(pulse_update_curr)
#define pulse_note_block      DIFF_SYM(pulse_note_block)
#define pulse_put_prev_entity DIFF_SYM(pulse_put_prev_entity)
#define pulse_prepare_requeue DIFF_SYM(pulse_prepare_requeue)
#define pulse_peek_next_entity DIFF_SYM(pulse_peek_next_entity)
#define pulse_pick_next_entity DIFF_SYM(pulse_pick_next_entity)
#define pulse_set_next_entity DIFF_SYM(pulse_set_next_entity)
#define pulse_remaining_quantum_ns DIFF_SYM(pulse_remaining_quantum_ns)
#define pulse_check_preempt   DIFF_SYM(pulse_check_preempt)
#define pulse_migrate_queued  DIFF_SYM(pulse_migrate_queued)
#define pulse_critical_change DIFF_SYM(pulse_critical_change)
#define pulse_validate_rq     DIFF_SYM(pulse_validate_rq)
#define pulse_iter_begin      DIFF_SYM(pulse_iter_begin)
#define pulse_iter_next       DIFF_SYM(pulse_iter_next)

#include "../../../kernel/src/sched/pulse/pulse.c"
#include "../../../kernel/src/sched/pulse/pulse_pick.c"
#ifdef PULSE_RQ_BACKEND_VANE
#include "../../../kernel/src/sched/pulse/pulse_vane.c"
#endif
#include "pulse_diff_ops.h"

struct diff_ctx {
    struct pulse_rq rq[2];
    struct pulse_entity *ents;
    uint32_t max_ents;
    uint32_t *cpu_of;
};

static void *DIFF_SYM(create)(uint32_t max_ents) {
    struct diff_ctx *c = calloc(1, sizeof(*c));
    c->ents = calloc(max_ents, sizeof(*c->ents));
    c->cpu_of = calloc(max_ents, sizeof(*c->cpu_of));
    c->max_ents = max_ents;
    pulse_rq_init(&c->rq[0]);
    pulse_rq_init(&c->rq[1]);
    return c;
}

static void DIFF_SYM(destroy)(void *vc) {
    struct diff_ctx *c = vc;
    free(c->cpu_of);
    free(c->ents);
    free(c);
}

static void DIFF_SYM(init_ent)(void *vc, uint32_t idx, int nice, uint64_t slice_ns) {
    struct diff_ctx *c = vc;
    pulse_entity_init(&c->ents[idx], nice, slice_ns);
    c->cpu_of[idx] = 0;
}

static void DIFF_SYM(place_wake_enq)(void *vc, uint32_t cpu, uint32_t idx, bool is_wake) {
    struct diff_ctx *c = vc;
    if (is_wake)
        pulse_wake(&c->rq[cpu], &c->ents[idx]);
    pulse_enqueue_entity(&c->rq[cpu], &c->ents[idx]);
    c->cpu_of[idx] = cpu;
}

static void DIFF_SYM(deq_block)(void *vc, uint32_t cpu, uint32_t idx, bool do_block) {
    struct diff_ctx *c = vc;
    if (c->ents[idx].on_rq)
        pulse_dequeue_entity(&c->rq[cpu], &c->ents[idx]);
    if (do_block)
        pulse_note_block(&c->rq[cpu], &c->ents[idx]);
}

static int32_t DIFF_SYM(step_tick)(void *vc, uint32_t cpu, uint64_t now_ns, bool do_requeue, bool voluntary_yield) {
    struct diff_ctx *c = vc;
    struct pulse_rq *rq = &c->rq[cpu];
    if (rq->curr) {
        pulse_update_curr(rq, now_ns);
        if (do_requeue) {
            struct pulse_entity *prev = rq->curr;
            pulse_put_prev_entity(rq, prev);
            pulse_prepare_requeue(rq, prev, voluntary_yield);
            pulse_enqueue_entity(rq, prev);
        }
    }
    if (!rq->curr) {
        struct pulse_entity *next = pulse_pick_next_entity(rq);
        if (next)
            pulse_set_next_entity(rq, next, now_ns);
    }
    return rq->curr ? (int32_t)(rq->curr - c->ents) : -1;
}

static void DIFF_SYM(migrate)(void *vc, uint32_t src_cpu, uint32_t dst_cpu, uint32_t idx) {
    struct diff_ctx *c = vc;
    if (c->ents[idx].on_rq) {
        pulse_migrate_queued(&c->rq[src_cpu], &c->rq[dst_cpu], &c->ents[idx]);
        pulse_enqueue_entity(&c->rq[dst_cpu], &c->ents[idx]);
        c->cpu_of[idx] = dst_cpu;
    }
}

static void DIFF_SYM(reweight)(void *vc, uint32_t cpu, uint32_t idx, int nice) {
    struct diff_ctx *c = vc;
    struct pulse_entity *se = &c->ents[idx];
    bool was_on = se->on_rq;
    if (was_on)
        pulse_dequeue_entity(&c->rq[cpu], se);
    pulse_set_nice(se, nice);
    if (was_on)
        pulse_enqueue_entity(&c->rq[cpu], se);
}

static void DIFF_SYM(critical)(void *vc, uint32_t cpu, uint32_t idx, bool enter, uint32_t w) {
    struct diff_ctx *c = vc;
    pulse_critical_change(&c->rq[cpu], &c->ents[idx], enter, w);
}

static void DIFF_SYM(force_rebase_test)(void *vc, uint32_t cpu, uint64_t now_ns) {
    struct diff_ctx *c = vc;
    struct pulse_rq *rq = &c->rq[cpu];
    uint64_t high = PULSE_REBASE_THRESHOLD + 5000000ULL;
    rq->floor = high;
    if (rq->curr)
        rq->curr->service = high + 100000ULL;
    for (uint32_t i = 0; i < c->max_ents; i++) {
        if (c->ents[i].on_rq && c->cpu_of[i] == cpu) {
            pulse_dequeue_entity(rq, &c->ents[i]);
            c->ents[i].service = high + (uint64_t)i * 1000000ULL;
            pulse_enqueue_entity(rq, &c->ents[i]);
        }
    }
    if (rq->curr)
        pulse_update_curr(rq, now_ns);
}

static bool DIFF_SYM(validate)(void *vc, uint32_t cpu) {
    struct diff_ctx *c = vc;
    return pulse_validate_rq(&c->rq[cpu]);
}

static void DIFF_SYM(inspect)(void *vc, uint32_t cpu, struct diff_rq_state *out) {
    struct diff_ctx *c = vc;
    struct pulse_rq *rq = &c->rq[cpu];
    out->nr_running = rq->nr_running;
    out->floor = rq->floor;
#if defined(PULSE_RQ_SLIM48) || defined(PULSE_RQ_BACKEND_VANE)
    out->rebase_count = 0;   /* slim48/vane layouts have no counter field */
#else
    out->rebase_count = rq->rebase_count;
#endif
    out->boost_budget_ns = rq->boost_budget_ns;
    out->curr_idx = rq->curr ? (int32_t)(rq->curr - c->ents) : -1;
    out->curr_service = rq->curr ? rq->curr->service : 0;
    struct pulse_entity *pk = pulse_peek_next_entity(rq);
    out->peek_idx = pk ? (int32_t)(pk - c->ents) : -1;
    out->peek_service = pk ? pk->service : 0;
    out->iter_count = 0;
    out->iter_xor = 0;
    out->iter_hash = 1469598103934665603ULL;
    struct pulse_iter it;
    for (struct pulse_entity *se = pulse_iter_begin(rq, &it); se; se = pulse_iter_next(&it)) {
        out->iter_count++;
        out->iter_xor ^= (uint64_t)(se - c->ents) + 0x9e3779b97f4a7c15ULL;
        out->iter_hash ^= (uint64_t)(se - c->ents) + 0x9e3779b97f4a7c15ULL +
                          (se->service << 1) + se->fifo_seq;
        out->iter_hash *= 1099511628211ULL;
    }
}

static uint64_t DIFF_SYM(ent_runtime)(void *vc, uint32_t idx) {
    struct diff_ctx *c = vc;
    return c->ents[idx].prev_sum_exec_ns;
}

static bool DIFF_SYM(ent_on_rq)(void *vc, uint32_t idx) {
    struct diff_ctx *c = vc;
    return c->ents[idx].on_rq;
}

static uint64_t DIFF_SYM(ent_service)(void *vc, uint32_t idx) {
    struct diff_ctx *c = vc;
    return c->ents[idx].service;
}

static uint64_t DIFF_SYM(ent_fifo)(void *vc, uint32_t idx) {
    struct diff_ctx *c = vc;
    return c->ents[idx].fifo_seq;
}

const struct pulse_diff_ops DIFF_SYM(ops) = {
    .create = DIFF_SYM(create),
    .destroy = DIFF_SYM(destroy),
    .init_ent = DIFF_SYM(init_ent),
    .place_wake_enq = DIFF_SYM(place_wake_enq),
    .deq_block = DIFF_SYM(deq_block),
    .step_tick = DIFF_SYM(step_tick),
    .migrate = DIFF_SYM(migrate),
    .reweight = DIFF_SYM(reweight),
    .critical = DIFF_SYM(critical),
    .force_rebase_test = DIFF_SYM(force_rebase_test),
    .validate = DIFF_SYM(validate),
    .inspect = DIFF_SYM(inspect),
    .ent_runtime = DIFF_SYM(ent_runtime),
    .ent_on_rq = DIFF_SYM(ent_on_rq),
    .ent_service = DIFF_SYM(ent_service),
    .ent_fifo = DIFF_SYM(ent_fifo),
};
