#include "pulse_diff_ops.h"
#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define BUCKET_QUANT_BOUND_NS (1ULL << 18) /* 262,144 ns */

static uint64_t rng_state = 0x5150ULL;
static uint32_t rng_next(void) {
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(rng_state >> 32);
}

static void assert_both_valid(void *rb, void *bkt) {
    for (uint32_t cpu = 0; cpu < 2; cpu++) {
        assert(rb_ops.validate(rb, cpu));
        assert(bkt_ops.validate(bkt, cpu));
        struct diff_rq_state sr, sb;
        rb_ops.inspect(rb, cpu, &sr);
        bkt_ops.inspect(bkt, cpu, &sb);
        assert(sr.iter_count == sr.nr_running);
        assert(sb.iter_count == sb.nr_running);
    }
}

/* 0. Exact set-for-set differential check: iter_xor matches & peek within 262,143 ns */
static void test_exact_set_differential(void) {
    enum { N = 128 };
    void *rb = rb_ops.create(N);
    void *bkt = bkt_ops.create(N);
    bool on[N] = { false };

    for (uint32_t i = 0; i < N; i++) {
        rb_ops.init_ent(rb, i, 0, 0);
        bkt_ops.init_ent(bkt, i, 0, 0);
    }

    for (uint32_t step = 0; step < 2000; step++) {
        uint32_t idx = rng_next() % N;
        if (!on[idx]) {
            rb_ops.place_wake_enq(rb, 0, idx, false);
            bkt_ops.place_wake_enq(bkt, 0, idx, false);
            on[idx] = true;
        } else {
            rb_ops.deq_block(rb, 0, idx, false);
            bkt_ops.deq_block(bkt, 0, idx, false);
            on[idx] = false;
        }
        assert(rb_ops.validate(rb, 0));
        assert(bkt_ops.validate(bkt, 0));
        struct diff_rq_state sr, sb;
        rb_ops.inspect(rb, 0, &sr);
        bkt_ops.inspect(bkt, 0, &sb);
        assert(sr.nr_running == sb.nr_running);
        assert(sr.iter_count == sr.nr_running);
        assert(sb.iter_count == sb.nr_running);
        assert(sr.iter_xor == sb.iter_xor);
        if (sr.nr_running > 0) {
            uint64_t diff = (sb.peek_service >= sr.peek_service)
                                ? (sb.peek_service - sr.peek_service)
                                : (sr.peek_service - sb.peek_service);
            assert(diff < BUCKET_QUANT_BOUND_NS);
        }
    }
    printf("[PASS] test_exact_set_differential: 2000 ops, exact iter_xor match, peek diff < %llu ns\n",
           (unsigned long long)BUCKET_QUANT_BOUND_NS);
    rb_ops.destroy(rb);
    bkt_ops.destroy(bkt);
}

/* 1. Randomized differential trace across 6000 steps on 2 CPUs */
static void test_differential_randomized(void) {
    enum { N = 48 };
    void *rb = rb_ops.create(N);
    void *bkt = bkt_ops.create(N);
    const int nices[5] = { -20, -5, 0, 10, 19 };
    bool active[N] = { false };
    uint32_t cpu_of[N] = { 0 };

    for (uint32_t i = 0; i < N; i++) {
        int nice = nices[i % 5];
        rb_ops.init_ent(rb, i, nice, 0);
        bkt_ops.init_ent(bkt, i, nice, 0);
    }

    uint64_t now_ns = 1000000ULL;
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t cpu = i & 1U;
        rb_ops.place_wake_enq(rb, cpu, i, false);
        bkt_ops.place_wake_enq(bkt, cpu, i, false);
        active[i] = true;
        cpu_of[i] = cpu;
    }
    assert_both_valid(rb, bkt);

    uint64_t max_floor_diff = 0;
    for (uint32_t step = 0; step < 6000; step++) {
        now_ns += 50000ULL + (rng_next() % 450000ULL);
        uint32_t op = rng_next() % 100;
        uint32_t cpu = rng_next() & 1U;

        if (op < 45) {
            bool req = (rng_next() % 3) != 0;
            bool yld = req && ((rng_next() % 5) == 0);
            rb_ops.step_tick(rb, cpu, now_ns, req, yld);
            bkt_ops.step_tick(bkt, cpu, now_ns, req, yld);
        } else if (op < 65) {
            uint32_t idx = rng_next() % N;
            if (!active[idx]) {
                rb_ops.place_wake_enq(rb, cpu, idx, true);
                bkt_ops.place_wake_enq(bkt, cpu, idx, true);
                active[idx] = true;
                cpu_of[idx] = cpu;
            }
        } else if (op < 80) {
            uint32_t idx = rng_next() % N;
            if (active[idx] && rb_ops.ent_on_rq(rb, idx) && bkt_ops.ent_on_rq(bkt, idx)) {
                rb_ops.deq_block(rb, cpu_of[idx], idx, true);
                bkt_ops.deq_block(bkt, cpu_of[idx], idx, true);
                active[idx] = false;
            }
        } else if (op < 90) {
            uint32_t idx = rng_next() % N;
            if (active[idx] && rb_ops.ent_on_rq(rb, idx) && bkt_ops.ent_on_rq(bkt, idx)) {
                uint32_t dst = cpu_of[idx] ^ 1U;
                rb_ops.migrate(rb, cpu_of[idx], dst, idx);
                bkt_ops.migrate(bkt, cpu_of[idx], dst, idx);
                cpu_of[idx] = dst;
            }
        } else {
            uint32_t idx = rng_next() % N;
            if (active[idx] && rb_ops.ent_on_rq(rb, idx) && bkt_ops.ent_on_rq(bkt, idx)) {
                int new_nice = nices[rng_next() % 5];
                rb_ops.reweight(rb, cpu_of[idx], idx, new_nice);
                bkt_ops.reweight(bkt, cpu_of[idx], idx, new_nice);
            }
        }

        assert_both_valid(rb, bkt);
        struct diff_rq_state sr, sb;
        rb_ops.inspect(rb, cpu, &sr);
        bkt_ops.inspect(bkt, cpu, &sb);
        uint64_t fdiff = (sr.floor > sb.floor) ? (sr.floor - sb.floor) : (sb.floor - sr.floor);
        if (fdiff > max_floor_diff)
            max_floor_diff = fdiff;
    }

    printf("[PASS] test_differential_randomized: 6000 steps valid, max_floor_diff=%" PRIu64 " ns\n",
           max_floor_diff);
    rb_ops.destroy(rb);
    bkt_ops.destroy(bkt);
}

/* 2. Extreme weight overflow (-20 vs +19) & weighted share convergence */
static void test_overflow_extreme_weights_and_fairness(void) {
    enum { N = 4 };
    void *rb = rb_ops.create(N);
    void *bkt = bkt_ops.create(N);

    /* Task 0: nice -20 (w=88761), Task 1: nice +19 (w=15) -> massive service jump into overflow_tree */
    rb_ops.init_ent(rb, 0, -20, 0);
    bkt_ops.init_ent(bkt, 0, -20, 0);
    rb_ops.init_ent(rb, 1, 19, 0);
    bkt_ops.init_ent(bkt, 1, 19, 0);

    rb_ops.place_wake_enq(rb, 0, 0, false);
    bkt_ops.place_wake_enq(bkt, 0, 0, false);
    rb_ops.place_wake_enq(rb, 0, 1, false);
    bkt_ops.place_wake_enq(bkt, 0, 1, false);

    uint64_t now_ns = 1000000ULL;
    rb_ops.step_tick(rb, 0, now_ns, false, false);
    bkt_ops.step_tick(bkt, 0, now_ns, false, false);

    /* Run 2000 ticks of 1ms: nice +19 jumps > 68ms per 1ms (deep into overflow_tree!) */
    for (uint32_t t = 0; t < 2000; t++) {
        now_ns += 1000000ULL;
        rb_ops.step_tick(rb, 0, now_ns, true, false);
        bkt_ops.step_tick(bkt, 0, now_ns, true, false);
        assert_both_valid(rb, bkt);
    }

    uint64_t r0 = bkt_ops.ent_runtime(bkt, 0);
    uint64_t r1 = bkt_ops.ent_runtime(bkt, 1);
    assert(r0 > 0 && r1 > 0);
    printf("[PASS] test_overflow_extreme_weights: nice-20=%" PRIu64 "ms nice+19=%" PRIu64 "ms (no starvation)\n",
           (uint64_t)(r0 / 1000000ULL), (uint64_t)(r1 / 1000000ULL));

    rb_ops.destroy(rb);
    bkt_ops.destroy(bkt);

    /* Weighted share convergence: nice 0 (1024) vs nice 10 (110) on bucket */
    void *b2 = bkt_ops.create(2);
    bkt_ops.init_ent(b2, 0, 0, 0);
    bkt_ops.init_ent(b2, 1, 10, 0);
    bkt_ops.place_wake_enq(b2, 0, 0, false);
    bkt_ops.place_wake_enq(b2, 0, 1, false);
    now_ns = 1000000ULL;
    bkt_ops.step_tick(b2, 0, now_ns, false, false);
    for (uint32_t t = 0; t < 4000; t++) {
        now_ns += 1000000ULL;
        bkt_ops.step_tick(b2, 0, now_ns, true, false);
        assert(bkt_ops.validate(b2, 0));
    }
    uint64_t w0 = bkt_ops.ent_runtime(b2, 0);
    uint64_t w1 = bkt_ops.ent_runtime(b2, 1);
    double share0 = (double)w0 / (double)(w0 + w1);
    double ideal0 = 1024.0 / (1024.0 + 110.0);
    double rel_err = fabs(share0 - ideal0) / ideal0;
    assert(rel_err < 0.02);
    printf("[PASS] test_bucket_weighted_share: nice0=%.4f ideal=%.4f rel_err=%.4f\n",
           share0, ideal0, rel_err);
    bkt_ops.destroy(b2);
}

/* 3. Epoch rebase near UINT64_MAX across buckets + overflow_tree */
static void test_epoch_rebase_near_limit(void) {
    enum { N = 16 };
    void *rb = rb_ops.create(N);
    void *bkt = bkt_ops.create(N);

    for (uint32_t i = 0; i < N; i++) {
        rb_ops.init_ent(rb, i, 0, 0);
        bkt_ops.init_ent(bkt, i, 0, 0);
        rb_ops.place_wake_enq(rb, 0, i, false);
        bkt_ops.place_wake_enq(bkt, 0, i, false);
    }

    uint64_t now_ns = 1000000ULL;
    rb_ops.step_tick(rb, 0, now_ns, false, false);
    bkt_ops.step_tick(bkt, 0, now_ns, false, false);

    now_ns += 1000000ULL;
    rb_ops.force_rebase_test(rb, 0, now_ns);
    bkt_ops.force_rebase_test(bkt, 0, now_ns);
    assert_both_valid(rb, bkt);

    struct diff_rq_state sr, sb;
    rb_ops.inspect(rb, 0, &sr);
    bkt_ops.inspect(bkt, 0, &sb);
    assert(sr.rebase_count == 1 && sb.rebase_count == 1);
    assert(sr.floor == 0 && sb.floor == 0);

    printf("[PASS] test_epoch_rebase_near_limit: rebase_count=%" PRIu64 " floor=%" PRIu64 "\n",
           sb.rebase_count, sb.floor);
    rb_ops.destroy(rb);
    bkt_ops.destroy(bkt);
}

int main(void) {
    test_exact_set_differential();
    test_differential_randomized();
    test_overflow_extreme_weights_and_fairness();
    test_epoch_rebase_near_limit();
    printf("PULSE_DIFF_TEST: ALL PASS\n");
    return 0;
}
