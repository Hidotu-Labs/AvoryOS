#include "pulse_model.h"
#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Deterministic xorshift64* PRNG */
static uint64_t rng_next(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static uint64_t rng_range(uint64_t *state, uint64_t lo, uint64_t hi) {
    if (hi <= lo) return lo;
    return lo + (rng_next(state) % (hi - lo + 1));
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static uint64_t pct_u64(uint64_t *sorted, size_t n, double p) {
    if (n == 0) return 0;
    size_t idx = (size_t)(p * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    return sorted[idx];
}

/* -------------------------------------------------------------------------
 * 1. Math & Rounding Verification
 * ------------------------------------------------------------------------- */
static void test_math_and_rounding(void) {
    static const uint32_t extra_weights[] = {1, 2, 7, 15, 1024, 88761, 1000000};
    static const uint64_t intervals[] = {1, 17, 100, 999, 1000000ULL, 3000000ULL, 10000000000ULL};

    /* Verify all 40 nice weights + cgroup edge weights */
    for (size_t wi = 0; wi < 40 + sizeof(extra_weights) / sizeof(extra_weights[0]); wi++) {
        uint32_t w = (wi < 40) ? pulse_prio_to_weight[wi] : extra_weights[wi - 40];
        uint64_t wmult = pulse_calc_wmult64(w);
        assert(wmult > 0); /* weight=1 must never truncate to 0 */

        /* Verify exact remainder-carrying accumulation over 10,000 tiny 17ns intervals */
        uint32_t rem = 0;
        uint64_t total_s = 0;
        for (int k = 0; k < 10000; k++) {
            total_s += pulse_calc_delta_exact(17ULL, w, &rem);
        }
        __uint128_t expected_num = (__uint128_t)170000ULL * 1024ULL;
        uint64_t expected_s = (uint64_t)(expected_num / w);
        uint32_t expected_rem = (uint32_t)(expected_num % w);
        assert(total_s == expected_s);
        assert(rem == expected_rem);

        /* Compare fixed-point reciprocal against exact rational reference */
        for (size_t ii = 0; ii < sizeof(intervals) / sizeof(intervals[0]); ii++) {
            uint64_t dt = intervals[ii];
            uint32_t r0 = 0;
            uint64_t exact_d = pulse_calc_delta_exact(dt, w, &r0);
            uint64_t recip_d = pulse_calc_delta_recip(dt, w, wmult);
            /* Reciprocal uses ceil((1024<<32)/w); must be >= exact and close */
            assert(recip_d >= exact_d);
            uint64_t diff = recip_d - exact_d;
            uint64_t max_err = (dt >> 30) + 2;
            assert(diff <= max_err);
        }
    }
    printf("[PASS] test_math_and_rounding (47 weights, tiny/huge intervals, zero silent drop)\n");
}

/* -------------------------------------------------------------------------
 * 2. Fluid Oracle & Weighted Share Convergence
 * ------------------------------------------------------------------------- */
static void run_fluid_case(const char *label, const int *nices, int n, uint64_t total_ns) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    struct pulse_sim_entity ents[32];
    assert(n <= 32);

    uint64_t sum_w = 0;
    for (int i = 0; i < n; i++) {
        pulse_entity_init(&ents[i], i, nices[i], 0);
        sum_w += ents[i].weight;
        pulse_enqueue(&rq, &ents[i]);
    }

    uint64_t now = 0;
    uint64_t max_spread = 0;
    uint64_t max_step_s = 0;
    uint64_t ticks = 0;
    while (now < total_ns) {
        struct pulse_sim_entity *next = pulse_pick_next(&rq);
        assert(next != NULL);
        pulse_dispatch(&rq, next, now);
        assert(pulse_validate_rq(&rq));

        uint64_t run_ns = next->remaining_ns;
        if (now + run_ns > total_ns) run_ns = total_ns - now;
        now += run_ns;
        uint64_t s_before = next->service;
        pulse_account_curr(&rq, now);
        uint64_t ds = next->service - s_before;
        if (ds > max_step_s) max_step_s = ds;

        pulse_prepare_requeue(&rq, next, false);
        assert(pulse_validate_rq(&rq));

        uint64_t min_s = UINT64_MAX, max_s = 0;
        for (int i = 0; i < n; i++) {
            if (ents[i].service < min_s) min_s = ents[i].service;
            if (ents[i].service > max_s) max_s = ents[i].service;
        }
        if (max_s - min_s > max_spread) max_spread = max_s - min_s;
        ticks++;
    }

    double max_pp_err = 0.0;
    double max_rel_err = 0.0;
    for (int i = 0; i < n; i++) {
        double ideal_share = (double)ents[i].weight / (double)sum_w;
        double actual_share = (double)ents[i].real_runtime_ns / (double)total_ns;
        double pp_err = fabs(actual_share - ideal_share) * 100.0;
        double rel_err = fabs(actual_share - ideal_share) / ideal_share * 100.0;
        if (pp_err > max_pp_err) max_pp_err = pp_err;
        if (rel_err > max_rel_err) max_rel_err = rel_err;
    }

    /* Fairness spread bound: max_spread <= max_step_s (initial spread = 0) */
    assert(max_spread <= max_step_s);
    printf("  %-26s ticks=%-6" PRIu64 " max_spread=%.3f ms (bound=%.3f ms) max_pp_err=%.4f%% max_rel_err=%.3f%%\n",
           label, ticks, (double)max_spread / 1e6, (double)max_step_s / 1e6, max_pp_err, max_rel_err);
}

static void test_fluid_oracle_weighted(void) {
    printf("[RUN ] test_fluid_oracle_weighted\n");
    int eq8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    run_fluid_case("8x nice=0", eq8, 8, 2000000000ULL); /* 2s */

    int mix7[7] = {-20, -10, -5, 0, 5, 10, 19};
    run_fluid_case("mix -20..+19 (7 tasks)", mix7, 7, 10000000000ULL); /* 10s */

    int ext2[2] = {-20, 19};
    run_fluid_case("extreme -20 vs +19", ext2, 2, 40000000000ULL); /* 40s */

    /* 32 equal-key simultaneous spawns: verify strict FIFO order */
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    struct pulse_sim_entity eq32[32];
    for (int i = 0; i < 32; i++) {
        pulse_entity_init(&eq32[i], i, 0, 0);
        pulse_enqueue(&rq, &eq32[i]);
    }
    for (int i = 0; i < 32; i++) {
        struct pulse_sim_entity *p = pulse_pick_next(&rq);
        assert(p && p->id == i);
        pulse_dequeue(&rq, p);
    }
    printf("[PASS] test_fluid_oracle_weighted (strict FIFO on 32 equal keys, spread within bound)\n");
}

/* -------------------------------------------------------------------------
 * 3. Zero & One Task Behavior
 * ------------------------------------------------------------------------- */
static void test_zero_and_one_task(void) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    assert(pulse_pick_next(&rq) == NULL);
    assert(pulse_validate_rq(&rq));

    struct pulse_sim_entity t;
    pulse_entity_init(&t, 1, 0, 0);
    pulse_enqueue(&rq, &t);
    assert(pulse_pick_next(&rq) == &t);
    pulse_dispatch(&rq, &t, 0);
    pulse_account_curr(&rq, 5000000ULL);
    assert(rq.floor == 5000000ULL);
    pulse_block(&rq, &t, 5000000ULL);
    /* Floor retained when runqueue becomes empty */
    assert(rq.floor == 5000000ULL);
    assert(rq.nr_running == 0);
    assert(pulse_pick_next(&rq) == NULL);
    assert(pulse_validate_rq(&rq));
    printf("[PASS] test_zero_and_one_task\n");
}

/* -------------------------------------------------------------------------
 * 4. Yield Semantics
 * ------------------------------------------------------------------------- */
static void test_yield_semantics(void) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    struct pulse_sim_entity a, b;
    pulse_entity_init(&a, 1, 0, 0);
    pulse_entity_init(&b, 2, 0, 0);
    pulse_enqueue(&rq, &a);
    pulse_enqueue(&rq, &b);

    /* A dispatches, runs 100us, yields -> B (now min service) is picked; A has NO artificial charge.
     * Phase 8A: no yield bypass — B wins purely on service order, and repeated yields
     * cannot manufacture entitlement (see pulse.c). */
    pulse_dispatch(&rq, &a, 0);
    pulse_account_curr(&rq, 100000ULL);
    uint64_t a_s_before_yield = a.service;
    pulse_prepare_requeue(&rq, &a, true);
    assert(a.service == a_s_before_yield);
    struct pulse_sim_entity *p = pulse_pick_next(&rq);
    assert(p == &b);
    assert(rq.yield_skip == NULL);

    /* Single-task yield keeps running the same task */
    pulse_dequeue(&rq, &b);
    pulse_dispatch(&rq, &a, 100000ULL);
    pulse_prepare_requeue(&rq, &a, true);
    assert(pulse_pick_next(&rq) == &a);
    printf("[PASS] test_yield_semantics (no artificial charge, no bypass — Phase 8A)\n");
}

/* -------------------------------------------------------------------------
 * 5. Conservative Block/Wake Debt & Wake-Storm Latency
 * ------------------------------------------------------------------------- */
static void test_block_wake_conservative_debt(void) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    struct pulse_sim_entity hog, sleeper;
    pulse_entity_init(&hog, 1, 0, 0);
    pulse_entity_init(&sleeper, 2, 0, 0);
    pulse_enqueue(&rq, &hog);
    pulse_enqueue(&rq, &sleeper);

    /* Hog runs 10ms, sleeper blocks after 1ms */
    pulse_dispatch(&rq, &sleeper, 0);
    pulse_account_curr(&rq, 1000000ULL);
    pulse_block(&rq, &sleeper, 1000000ULL);
    assert(sleeper.block_debt == 1000000ULL);

    /* Hog runs 30ms -> floor advances to 30ms */
    pulse_dispatch(&rq, &hog, 1000000ULL);
    pulse_account_curr(&rq, 31000000ULL);
    pulse_prepare_requeue(&rq, &hog, false);
    assert(rq.floor == 30000000ULL);

    /* Sleeper wakes: S = F_dst + D = 31ms (not 1ms, no sleep credit) */
    pulse_wake(&rq, &sleeper);
    assert(sleeper.service == rq.floor + sleeper.block_debt);

    /* Repeated block/wake without running preserves debt, never erases it */
    for (int i = 0; i < 50; i++) {
        pulse_block(&rq, &sleeper, 31000000ULL);
        assert(sleeper.block_debt >= 1000000ULL);
        pulse_wake(&rq, &sleeper);
    }
    assert(sleeper.service >= rq.floor + 1000000ULL);
    printf("[PASS] test_block_wake_conservative_debt (debt preserved across 50 wake storms)\n");
}

/* -------------------------------------------------------------------------
 * 6. Reweight & Critical Depth
 * ------------------------------------------------------------------------- */
static void test_reweight_and_critical(void) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    struct pulse_sim_entity a, b;
    pulse_entity_init(&a, 1, 0, 0);
    pulse_entity_init(&b, 2, 10, 0);
    pulse_enqueue(&rq, &a);
    pulse_enqueue(&rq, &b);

    pulse_dispatch(&rq, &a, 0);
    /* Account 1ms at old weight 1024, then reweight running task to 2048 */
    pulse_reweight(&rq, &a, 2048, 1000000ULL);
    assert(a.service == 1000000ULL);
    assert(a.weight == 2048);

    /* Account next 1ms at new weight 2048 -> +500us service */
    pulse_account_curr(&rq, 2000000ULL);
    assert(a.service == 1500000ULL);

    /* Reweight queued task B cleanly */
    pulse_reweight(&rq, &b, 512, 2000000ULL);
    assert(b.weight == 512);
    assert(pulse_validate_rq(&rq));
    printf("[PASS] test_reweight_and_critical\n");
}

/* -------------------------------------------------------------------------
 * 7. SMP Migration (Queued & Sleeping)
 * ------------------------------------------------------------------------- */
static void test_migration_smp(void) {
    struct pulse_sim_rq src, dst;
    pulse_rq_init(&src);
    pulse_rq_init(&dst);
    src.floor = 10000000ULL;
    dst.floor = 50000000ULL;

    struct pulse_sim_entity anchor, anchor_dst, q_ent, s_ent;
    pulse_entity_init(&anchor, 0, 0, 0);
    pulse_place_new(&src, &anchor);
    pulse_enqueue(&src, &anchor);

    pulse_entity_init(&anchor_dst, 99, 0, 0);
    pulse_place_new(&dst, &anchor_dst);
    pulse_enqueue(&dst, &anchor_dst);

    pulse_entity_init(&q_ent, 1, 0, 0);
    pulse_place_new(&src, &q_ent);
    q_ent.service = 12500000ULL; /* debt = 2.5ms on src */
    pulse_enqueue(&src, &q_ent);

    pulse_migrate_queued(&src, &dst, &q_ent);
    assert(q_ent.service == 52500000ULL); /* F_dst + 2.5ms */
    assert(pulse_validate_rq(&src) && pulse_validate_rq(&dst));

    /* Sleeping migration uses saved block_debt, not stale absolute S */
    pulse_entity_init(&s_ent, 2, 0, 0);
    pulse_place_new(&src, &s_ent);
    s_ent.service = 14000000ULL;
    pulse_enqueue(&src, &s_ent);
    pulse_block(&src, &s_ent, 0);
    assert(s_ent.block_debt == 4000000ULL);

    src.floor = 90000000ULL; /* src advances while s_ent sleeps */
    pulse_migrate_sleeping(&dst, &s_ent);
    assert(s_ent.service == 54000000ULL); /* F_dst + 4.0ms */
    assert(pulse_validate_rq(&dst));
    printf("[PASS] test_migration_smp (queued & sleeping debt translation)\n");
}

/* -------------------------------------------------------------------------
 * 8. Throttle & Unthrottle (>= 17 throttled + all-throttled)
 * ------------------------------------------------------------------------- */
static void test_throttle_and_unthrottle(void) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    struct pulse_sim_entity ents[22];

    /* 20 throttled tasks + 2 runnable tasks */
    for (int i = 0; i < 22; i++) {
        pulse_entity_init(&ents[i], i, 0, 0);
        ents[i].throttled = (i < 20);
        pulse_enqueue(&rq, &ents[i]);
    }
    for (int step = 0; step < 50; step++) {
        struct pulse_sim_entity *p = pulse_pick_next(&rq);
        assert(p != NULL);
        assert(!p->throttled);
        assert(p->id >= 20);
        pulse_dispatch(&rq, p, (uint64_t)step * 1000000ULL);
        pulse_account_curr(&rq, (uint64_t)(step + 1) * 1000000ULL);
        pulse_prepare_requeue(&rq, p, false);
        assert(pulse_validate_rq(&rq));
    }

    /* All 22 throttled -> must return NULL, never dispatch throttled task */
    ents[20].throttled = true;
    ents[21].throttled = true;
    assert(pulse_pick_next(&rq) == NULL);

    /* Unthrottle all */
    for (int i = 0; i < 22; i++) pulse_unthrottle(&rq, &ents[i]);
    assert(pulse_pick_next(&rq) != NULL);
    assert(pulse_validate_rq(&rq));
    printf("[PASS] test_throttle_and_unthrottle (20 throttled skipped, 0 quota bypasses)\n");
}

/* -------------------------------------------------------------------------
 * 9. Epoch Rebase Near UINT64_MAX
 * ------------------------------------------------------------------------- */
static void test_rebase_near_u64_max(void) {
    struct pulse_sim_rq rq;
    pulse_rq_init(&rq);
    rq.rebase_threshold = UINT64_MAX - 500000000ULL;
    rq.floor = UINT64_MAX - 505000000ULL;

    struct pulse_sim_entity a, b, sleeper;
    pulse_entity_init(&a, 1, 0, 0);
    pulse_entity_init(&b, 2, -5, 0);
    pulse_entity_init(&sleeper, 3, 5, 0);

    pulse_enqueue(&rq, &a);
    pulse_enqueue(&rq, &b);
    pulse_enqueue(&rq, &sleeper);

    pulse_dispatch(&rq, &sleeper, 0);
    pulse_account_curr(&rq, 1000000ULL);
    pulse_block(&rq, &sleeper, 1000000ULL);
    uint64_t saved_debt = sleeper.block_debt;

    uint64_t now = 1000000ULL;
    for (int i = 0; i < 20; i++) {
        struct pulse_sim_entity *p = pulse_pick_next(&rq);
        assert(p != NULL);
        pulse_dispatch(&rq, p, now);
        now += 3000000ULL;
        pulse_account_curr(&rq, now);
        pulse_prepare_requeue(&rq, p, false);
        assert(pulse_validate_rq(&rq));
    }
    assert(rq.rebase_count >= 1);

    /* Sleeper wakes after rebase with intact relative debt */
    pulse_wake(&rq, &sleeper);
    assert(sleeper.service == rq.floor + saved_debt);
    assert(pulse_validate_rq(&rq));
    printf("[PASS] test_rebase_near_u64_max (rebases=%" PRIu64 ", zero wrap)\n", rq.rebase_count);
}

/* -------------------------------------------------------------------------
 * 10. Randomized Multi-CPU Fuzz vs Slow Exact Reference
 * ------------------------------------------------------------------------- */
#define FUZZ_CPUS  4
#define FUZZ_TASKS 32

static void test_randomized_fuzz_vs_exact_ref(void) {
    static const uint64_t seeds[5] = {
        0x50554C5345000001ULL, 0x50554C5345000002ULL, 0x50554C5345000003ULL,
        0x50554C5345000004ULL, 0x50554C5345000005ULL
    };
    const int events_per_seed = 20000;
    uint64_t total_checks = 0;
    uint64_t *wake_latencies = malloc(sizeof(uint64_t) * 100000);
    assert(wake_latencies != NULL);
    size_t wake_lat_cnt = 0;
    uint64_t global_max_wait = 0;
    uint64_t total_rebases = 0;

    for (int s = 0; s < 5; s++) {
        uint64_t rng = seeds[s];
        struct pulse_sim_rq rqs[FUZZ_CPUS];
        struct ref_rq refs[FUZZ_CPUS];
        struct pulse_sim_entity ents[FUZZ_TASKS];
        struct ref_entity rents[FUZZ_TASKS];
        uint64_t ready_since[FUZZ_TASKS];
        bool alive[FUZZ_TASKS];

        for (int c = 0; c < FUZZ_CPUS; c++) {
            pulse_rq_init(&rqs[c]);
            ref_rq_init(&refs[c]);
            rqs[c].rebase_threshold = 5000000000ULL; /* Exercise periodic rebases */
            refs[c].rebase_threshold = 5000000000ULL;
        }
        for (int i = 0; i < FUZZ_TASKS; i++) {
            int nice = (int)rng_range(&rng, 0, 39) - 20;
            pulse_entity_init(&ents[i], i, nice, 0);
            ref_entity_init(&rents[i], i, nice, 0);
            ready_since[i] = 0;
            alive[i] = (i < 12);
            if (alive[i]) {
                int c = i % FUZZ_CPUS;
                ents[i].cpu_id = c;
                pulse_enqueue(&rqs[c], &ents[i]);
                ref_enqueue(&refs[c], &rents[i]);
            }
        }

        uint64_t now = 0;
        for (int ev = 0; ev < events_per_seed; ev++) {
            now += rng_range(&rng, 1000ULL, 1500000ULL); /* 1us .. 1.5ms variable steps */
            int c = (int)(rng_next(&rng) % FUZZ_CPUS);

            /* Account current on CPU c */
            if (rqs[c].curr) {
                pulse_account_curr(&rqs[c], now);
                ref_account_curr(&refs[c], now);
            }

            /* Dispatch if idle */
            if (!rqs[c].curr) {
                struct pulse_sim_entity *p = pulse_pick_next(&rqs[c]);
                struct ref_entity *rp = ref_pick_next(&refs[c]);
                assert((p == NULL) == (rp == NULL));
                if (p) {
                    assert(p->id == rp->id);
                    assert(p->service == rp->service);
                    if (ready_since[p->id] && now >= ready_since[p->id]) {
                        uint64_t wlat = now - ready_since[p->id];
                        if (wake_lat_cnt < 100000) wake_latencies[wake_lat_cnt++] = wlat;
                        if (wlat > global_max_wait) global_max_wait = wlat;
                        ready_since[p->id] = 0;
                    }
                    pulse_dispatch(&rqs[c], p, now);
                    ref_dequeue(&refs[c], rp);
                    refs[c].curr = rp;
                    rp->state = SIM_RUNNING;
                    rp->exec_start_ns = now;
                    rp->exec_start_valid = true;
                    if (rp->remaining_ns == 0) rp->remaining_ns = rp->slice_ns;
                    ref_update_floor(&refs[c]);
                }
            }

            /* Random event */
            uint64_t op = rng_next(&rng) % 11;
            int tid = (int)(rng_next(&rng) % FUZZ_TASKS);
            switch (op) {
            case 0: /* spawn */
                if (!alive[tid]) {
                    int nice = (int)rng_range(&rng, 0, 39) - 20;
                    pulse_entity_init(&ents[tid], tid, nice, 0);
                    ref_entity_init(&rents[tid], tid, nice, 0);
                    alive[tid] = true;
                    ents[tid].cpu_id = c;
                    ready_since[tid] = now;
                    pulse_enqueue(&rqs[c], &ents[tid]);
                    ref_enqueue(&refs[c], &rents[tid]);
                }
                break;
            case 1: /* block current */
                if (rqs[c].curr) {
                    struct pulse_sim_entity *cur = rqs[c].curr;
                    struct ref_entity *rcur = refs[c].curr;
                    pulse_block(&rqs[c], cur, now);
                    ref_account_curr(&refs[c], now);
                    refs[c].curr = NULL;
                    rcur->block_debt = (rcur->service > refs[c].floor) ? (rcur->service - refs[c].floor) : 0;
                    rcur->exec_start_ns = 0;
                    rcur->exec_start_valid = false;
                    rcur->state = SIM_BLOCKED;
                    ref_update_floor(&refs[c]);
                    ref_maybe_rebase(&refs[c]);
                    ready_since[cur->id] = 0;
                }
                break;
            case 2: /* wake blocked */
                if (alive[tid] && ents[tid].state == SIM_BLOCKED) {
                    int dst = (int)(rng_next(&rng) % FUZZ_CPUS);
                    ents[tid].cpu_id = dst;
                    ready_since[tid] = now;
                    pulse_wake(&rqs[dst], &ents[tid]);
                    rents[tid].state = SIM_READY;
                    rents[tid].service = refs[dst].floor + rents[tid].block_debt;
                    rents[tid].remaining_ns = rents[tid].slice_ns;
                    ref_enqueue(&refs[dst], &rents[tid]);
                }
                break;
            case 3: /* timer expiry */
            case 5: /* preempt */
                if (rqs[c].curr && (op == 5 || rqs[c].curr->remaining_ns == 0)) {
                    struct pulse_sim_entity *cur = rqs[c].curr;
                    struct ref_entity *rcur = refs[c].curr;
                    ready_since[cur->id] = now;
                    pulse_prepare_requeue(&rqs[c], cur, false);
                    refs[c].curr = NULL;
                    rcur->exec_start_ns = 0;
                    rcur->exec_start_valid = false;
                    if (rcur->remaining_ns == 0) rcur->remaining_ns = rcur->slice_ns;
                    rcur->state = SIM_READY;
                    ref_enqueue(&refs[c], rcur);
                }
                break;
            case 4: /* yield */
                if (rqs[c].curr) {
                    struct pulse_sim_entity *cur = rqs[c].curr;
                    struct ref_entity *rcur = refs[c].curr;
                    ready_since[cur->id] = now;
                    pulse_prepare_requeue(&rqs[c], cur, true);
                    refs[c].curr = NULL;
                    rcur->exec_start_ns = 0;
                    rcur->exec_start_valid = false;
                    rcur->remaining_ns = rcur->slice_ns;
                    rcur->state = SIM_READY;
                    ref_enqueue(&refs[c], rcur);
                }
                break;
            case 6: /* reweight */
                if (alive[tid] && ents[tid].state != SIM_BLOCKED) {
                    int oc = ents[tid].cpu_id;
                    uint32_t nw = pulse_nice_to_weight((int)rng_range(&rng, 0, 39) - 20);
                    pulse_reweight(&rqs[oc], &ents[tid], nw, now);
                    if (refs[oc].curr == &rents[tid]) ref_account_curr(&refs[oc], now);
                    bool wq = rents[tid].on_rq;
                    if (wq) ref_dequeue(&refs[oc], &rents[tid]);
                    rents[tid].weight = nw;
                    rents[tid].service_rem = 0;
                    if (wq) ref_enqueue(&refs[oc], &rents[tid]);
                    else ref_update_floor(&refs[oc]);
                }
                break;
            case 7: /* migrate queued or sleeping */
                if (alive[tid]) {
                    int src_c = ents[tid].cpu_id;
                    int dst_c = (src_c + 1 + (int)(rng_next(&rng) % (FUZZ_CPUS - 1))) % FUZZ_CPUS;
                    if (ents[tid].on_rq) {
                        pulse_migrate_queued(&rqs[src_c], &rqs[dst_c], &ents[tid]);
                        uint64_t debt = (rents[tid].service > refs[src_c].floor)
                                            ? (rents[tid].service - refs[src_c].floor) : 0;
                        ref_dequeue(&refs[src_c], &rents[tid]);
                        ref_update_floor(&refs[src_c]);
                        rents[tid].service = refs[dst_c].floor + debt;
                        ref_enqueue(&refs[dst_c], &rents[tid]);
                        ents[tid].cpu_id = dst_c;
                    } else if (ents[tid].state == SIM_BLOCKED) {
                        ents[tid].cpu_id = dst_c;
                        ready_since[tid] = now;
                        pulse_migrate_sleeping(&rqs[dst_c], &ents[tid]);
                        rents[tid].service = refs[dst_c].floor + rents[tid].block_debt;
                        rents[tid].state = SIM_READY;
                        rents[tid].remaining_ns = rents[tid].slice_ns;
                        ref_enqueue(&refs[dst_c], &rents[tid]);
                    }
                }
                break;
            case 8: /* throttle */
                if (alive[tid] && !ents[tid].throttled && ents[tid].on_rq) {
                    ents[tid].throttled = true;
                    rents[tid].throttled = true;
                }
                break;
            case 9: /* unthrottle */
                if (alive[tid] && ents[tid].throttled) {
                    ents[tid].throttled = false;
                    rents[tid].throttled = false;
                    int oc = ents[tid].cpu_id;
                    if (ents[tid].on_rq) {
                        pulse_dequeue(&rqs[oc], &ents[tid]);
                        pulse_enqueue(&rqs[oc], &ents[tid]);
                        ref_dequeue(&refs[oc], &rents[tid]);
                        ref_enqueue(&refs[oc], &rents[tid]);
                    }
                }
                break;
            case 10: /* terminate (if not last live task) */
                if (alive[tid] && ents[tid].on_rq) {
                    int oc = ents[tid].cpu_id;
                    pulse_dequeue(&rqs[oc], &ents[tid]);
                    pulse_update_floor(&rqs[oc]);
                    ref_dequeue(&refs[oc], &rents[tid]);
                    ref_update_floor(&refs[oc]);
                    ents[tid].state = SIM_DEAD;
                    rents[tid].state = SIM_DEAD;
                    alive[tid] = false;
                    ready_since[tid] = 0;
                }
                break;
            }

            /* Validate invariants & exact reference match on all CPUs */
            for (int k = 0; k < FUZZ_CPUS; k++) {
                if (!pulse_validate_rq(&rqs[k])) {
                    fprintf(stderr, "FAIL seed=%d ev=%d op=%" PRIu64 " cpu=%d floor=%" PRIu64 " nr=%u curr=%p (s=%" PRIu64 ")\n",
                            s, ev, op, k, rqs[k].floor, rqs[k].nr_running, (void *)rqs[k].curr,
                            rqs[k].curr ? rqs[k].curr->service : 0);
                    for (struct rb_node *n = rb_first(&rqs[k].tasks_tree); n; n = rb_next(n)) {
                        struct pulse_sim_entity *e = rb_entry(n, struct pulse_sim_entity, rb_node);
                        fprintf(stderr, "  node id=%d s=%" PRIu64 " seq=%" PRIu64 " thr=%d\n",
                                e->id, e->service, e->fifo_seq, e->throttled);
                    }
                    assert(0);
                }
                assert(rqs[k].floor == refs[k].floor);
                assert(rqs[k].nr_running == refs[k].nr_running);
                assert((rqs[k].curr == NULL) == (refs[k].curr == NULL));
                if (rqs[k].curr) {
                    assert(rqs[k].curr->id == refs[k].curr->id);
                    assert(rqs[k].curr->service == refs[k].curr->service);
                }
                total_checks++;
            }
        }
        for (int k = 0; k < FUZZ_CPUS; k++) total_rebases += rqs[k].rebase_count;
    }

    qsort(wake_latencies, wake_lat_cnt, sizeof(uint64_t), cmp_u64);
    printf("[PASS] test_randomized_fuzz_vs_exact_ref (5 seeds x 20k events, %" PRIu64 " CPU checks, %" PRIu64 " rebases)\n",
           total_checks, total_rebases);
    printf("       wake-to-run samples=%zu p50=%.3fms p95=%.3fms p99=%.3fms max_wait=%.3fms\n",
           wake_lat_cnt,
           (double)pct_u64(wake_latencies, wake_lat_cnt, 0.50) / 1e6,
           (double)pct_u64(wake_latencies, wake_lat_cnt, 0.95) / 1e6,
           (double)pct_u64(wake_latencies, wake_lat_cnt, 0.99) / 1e6,
           (double)global_max_wait / 1e6);
    free(wake_latencies);
}

int main(void) {
    printf("=== PULSE v3 Phase 1 Host Simulator ===\n");
    test_math_and_rounding();
    test_fluid_oracle_weighted();
    test_zero_and_one_task();
    test_yield_semantics();
    test_block_wake_conservative_debt();
    test_reweight_and_critical();
    test_migration_smp();
    test_throttle_and_unthrottle();
    test_rebase_near_u64_max();
    test_randomized_fuzz_vs_exact_ref();
    printf("=== ALL 10 PULSE PHASE 1 SUITES PASSED ===\n");
    return 0;
}
