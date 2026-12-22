#ifndef PULSE_DIFF_OPS_H
#define PULSE_DIFF_OPS_H

#include <stdbool.h>
#include <stdint.h>

struct diff_rq_state {
    uint32_t nr_running;
    uint64_t floor;
    uint64_t rebase_count;
    int64_t  boost_budget_ns;
    int32_t  curr_idx;
    uint64_t curr_service;
    int32_t  peek_idx;
    uint64_t peek_service;
    uint32_t iter_count;
    uint64_t iter_xor;
    uint64_t iter_hash; /* order-sensitive FNV-1a over entity indices */
};

struct pulse_diff_ops {
    void *(*create)(uint32_t max_ents);
    void (*destroy)(void *ctx);
    void (*init_ent)(void *ctx, uint32_t idx, int nice, uint64_t slice_ns);
    void (*place_wake_enq)(void *ctx, uint32_t cpu, uint32_t idx, bool is_wake);
    void (*deq_block)(void *ctx, uint32_t cpu, uint32_t idx, bool do_block);
    int32_t (*step_tick)(void *ctx, uint32_t cpu, uint64_t now_ns, bool do_requeue, bool voluntary_yield);
    void (*migrate)(void *ctx, uint32_t src_cpu, uint32_t dst_cpu, uint32_t idx);
    void (*reweight)(void *ctx, uint32_t cpu, uint32_t idx, int nice);
    void (*critical)(void *ctx, uint32_t cpu, uint32_t idx, bool enter, uint32_t w);
    void (*force_rebase_test)(void *ctx, uint32_t cpu, uint64_t now_ns);
    bool (*validate)(void *ctx, uint32_t cpu);
    void (*inspect)(void *ctx, uint32_t cpu, struct diff_rq_state *out);
    uint64_t (*ent_runtime)(void *ctx, uint32_t idx);
    bool (*ent_on_rq)(void *ctx, uint32_t idx);
    uint64_t (*ent_service)(void *ctx, uint32_t idx);
    uint64_t (*ent_fifo)(void *ctx, uint32_t idx);
};

extern const struct pulse_diff_ops rb_ops;
extern const struct pulse_diff_ops bkt_ops;
extern const struct pulse_diff_ops vane_ops;

#endif
