/*
 * PULSE layout audit: compiler-generated struct layouts for
 * pulse_entity / pulse_rq / vane_tree under the compile-time backend
 * configuration selected on the command line (same macros as the host
 * bench targets).  Prints JSON lines: name, offset, size, cache line
 * (assuming a 64B-aligned object base).
 */
#include <ascension/sched/pulse.h>
#include <inttypes.h>
#include <stdio.h>

static const char *backend_name(void) {
#ifdef PULSE_RQ_BACKEND_BUCKET
    return "bucket";
#elif defined(PULSE_RQ_BACKEND_VANE)
    return "vane";
#else
    return "rbtree";
#endif
}

#define EMIT_ENT(field)                                                     \
    do {                                                                    \
        size_t off = offsetof(struct pulse_entity, field);                  \
        size_t sz = sizeof(((struct pulse_entity *)0)->field);              \
        printf("{\"struct\":\"pulse_entity\",\"backend\":\"%s\",\"field\":\"%s\"," \
               "\"offset\":%zu,\"size\":%zu,\"line\":%zu,\"align\":%zu}\n",  \
               backend_name(), #field, off, sz, off / 64,                    \
               _Alignof(((struct pulse_entity *)0)->field));                \
    } while (0)

#define EMIT_RQ(field)                                                      \
    do {                                                                    \
        size_t off = offsetof(struct pulse_rq, field);                      \
        size_t sz = sizeof(((struct pulse_rq *)0)->field);                  \
        printf("{\"struct\":\"pulse_rq\",\"backend\":\"%s\",\"field\":\"%s\"," \
               "\"offset\":%zu,\"size\":%zu,\"line\":%zu,\"align\":%zu}\n",  \
               backend_name(), #field, off, sz, off / 64,                    \
               _Alignof(((struct pulse_rq *)0)->field));                    \
    } while (0)

#ifdef PULSE_RQ_BACKEND_VANE
#define EMIT_VANE(field)                                                    \
    do {                                                                    \
        size_t off = offsetof(struct vane_tree, field);                     \
        size_t sz = sizeof(((struct vane_tree *)0)->field);                 \
        printf("{\"struct\":\"vane_tree\",\"backend\":\"%s\",\"field\":\"%s\"," \
               "\"offset\":%zu,\"size\":%zu,\"line\":%zu,\"align\":%zu}\n",  \
               backend_name(), #field, off, sz, off / 64,                    \
               _Alignof(((struct vane_tree *)0)->field));                   \
    } while (0)
#endif

int main(void) {
    printf("{\"meta\":\"sizeof\",\"backend\":\"%s\",\"pulse_entity\":%zu,"
           "\"pulse_rq\":%zu,\"align_entity\":%zu,\"align_rq\":%zu",
           backend_name(), sizeof(struct pulse_entity),
           sizeof(struct pulse_rq), _Alignof(struct pulse_entity),
           _Alignof(struct pulse_rq));
#ifdef PULSE_RQ_BACKEND_VANE
    printf(",\"vane_tree\":%zu,\"front_cap\":%u,\"front_entry\":%zu",
           sizeof(struct vane_tree), (unsigned)VANE_FRONT_CAP,
           sizeof(struct vane_entry));
#endif
#ifdef PULSE_ENTITY_COMPACT
    printf(",\"entity_compact\":1");
#endif
#ifdef PULSE_ENTITY_BITPACK
    printf(",\"entity_bitpack\":1");
#endif
#ifdef PULSE_RQ_SLIM
    printf(",\"rq_slim\":1");
#endif
#ifdef PULSE_RQ_SLIM48
    printf(",\"rq_slim48\":1");
#endif
    printf("}\n");

    EMIT_ENT(rb_node); EMIT_ENT(service);
#ifndef PULSE_ENTITY_COMPACT
    EMIT_ENT(block_debt);
#endif
    EMIT_ENT(fifo_seq);
#ifndef PULSE_ENTITY_COMPACT
    EMIT_ENT(exec_start_ns);
#endif
#ifdef PULSE_ENTITY_COMPACT
    EMIT_ENT(common_slot);
#endif
    EMIT_ENT(slice_ns); EMIT_ENT(remaining_ns); EMIT_ENT(prev_sum_exec_ns);
    EMIT_ENT(weight); EMIT_ENT(service_rem);
    EMIT_ENT(critical_depth); EMIT_ENT(burst_exec_us); EMIT_ENT(last_burst_us);
    EMIT_ENT(nice_value);
#ifdef PULSE_RQ_BACKEND_BUCKET
    EMIT_ENT(bucket_slot);
#endif
#ifndef PULSE_ENTITY_BITPACK
    EMIT_ENT(on_rq); EMIT_ENT(initialized); EMIT_ENT(custom_slice);
    EMIT_ENT(exec_start_valid); EMIT_ENT(was_blocked); EMIT_ENT(wake_token);
#ifdef PULSE_RQ_BACKEND_VANE
    EMIT_ENT(vane_in_front);
#endif
#else
    /* Bitfield members have no offsetof; the packed flags byte follows
     * nice_value (reported via sizeof in the meta line's field sizes). */
    printf("{\"struct\":\"pulse_entity\",\"backend\":\"%s\",\"field\":\"flags_bitfields\","
           "\"offset\":%zu,\"size\":0,\"line\":%zu,\"align\":1}\n",
           backend_name(), offsetof(struct pulse_entity, nice_value) + 1,
           (offsetof(struct pulse_entity, nice_value) + 1) / 64);
#endif

#ifdef PULSE_RQ_BACKEND_BUCKET
    EMIT_RQ(bucket_bmp); EMIT_RQ(win_idx); EMIT_RQ(overflow_tree);
    EMIT_RQ(overflow_leftmost);
#elif defined(PULSE_RQ_BACKEND_VANE)
    EMIT_RQ(vane); EMIT_RQ(floor); EMIT_RQ(nr_running); EMIT_RQ(wake_tokens);
    EMIT_RQ(curr); EMIT_RQ(next_fifo_seq); EMIT_RQ(boost_budget_ns);
    EMIT_RQ(curr_start_exec_ns);
    EMIT_RQ(budget_refill_rem); EMIT_RQ(curr_boosted);
    EMIT_RQ(vane_front_nr);
#else
    EMIT_RQ(tasks_tree); EMIT_RQ(rb_leftmost); EMIT_RQ(rb_rightmost);
    EMIT_RQ(floor); EMIT_RQ(next_fifo_seq); EMIT_RQ(nr_running); EMIT_RQ(curr);
#if !defined(PULSE_RQ_SLIM) && !defined(PULSE_RQ_SLIM48)
    EMIT_RQ(yield_skip);
#endif
    EMIT_RQ(curr_start_exec_ns);
#ifndef PULSE_RQ_SLIM48
    EMIT_RQ(rebase_count);
#endif
    EMIT_RQ(boost_budget_ns);
    EMIT_RQ(budget_refill_rem); EMIT_RQ(curr_boosted); EMIT_RQ(wake_tokens);
#endif

#ifdef PULSE_RQ_BACKEND_VANE
    EMIT_VANE(min_node);
    EMIT_VANE(back);
    EMIT_VANE(back_rightmost);
#endif
    return 0;
}
