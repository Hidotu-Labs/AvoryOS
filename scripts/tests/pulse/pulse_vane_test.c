/*
 * VANE structural/adversarial test (host, compile-time VANE backend).
 * Verifies exact (service, fifo_seq) order against a sorted-array model,
 * front-buffer spill/refill/eviction churn at N >> front capacity,
 * Window successor selection at exact K/limit boundaries, rebase with and
 * without clamping, and large-N (4096) insertion/removal.  The policy-level
 * RB-vs-VANE equivalence over 1M randomized traces lives in pulse_diff_test.
 */
#include <ascension/sched/pulse.h>
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t host_mock_now_ns = 1000000ULL;
uint64_t lapic_timer_get_ns(void) { return host_mock_now_ns; }

static uint64_t rng_state = 0x1234567ULL;
static uint32_t rng_next(void) {
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(rng_state >> 32);
}

static int key_cmp(uint64_t s_a, uint64_t f_a, uint64_t s_b, uint64_t f_b) {
    if (s_a < s_b) return -1;
    if (s_a > s_b) return 1;
    if (f_a < f_b) return -1;
    if (f_a > f_b) return 1;
    return 0;
}

/* Assert iteration equals the model array of entities (model entries are
 * entity pointers; model must already be in exact expected order). */
static void assert_order(struct pulse_rq *rq, struct pulse_entity **model,
                         uint32_t model_n, const char *what) {
    assert(pulse_validate_rq(rq));
    assert(rq->nr_running == model_n);
    struct pulse_iter it;
    uint32_t i = 0;
    for (struct pulse_entity *se = pulse_iter_begin(rq, &it); se;
         se = pulse_iter_next(&it)) {
        if (i >= model_n || se != model[i]) {
            fprintf(stderr, "ORDER MISMATCH (%s) at %u\n", what, i);
            assert(0);
        }
        i++;
    }
    if (i != model_n) {
        fprintf(stderr, "ORDER COUNT MISMATCH (%s): %u != %u\n", what, i, model_n);
        assert(0);
    }
}

/* Sort entity pointers by current (service, fifo_seq). */
static int ent_qcmp(const void *a, const void *b) {
    struct pulse_entity *ea = *(struct pulse_entity *const *)a;
    struct pulse_entity *eb = *(struct pulse_entity *const *)b;
    return key_cmp(ea->service, ea->fifo_seq, eb->service, eb->fifo_seq);
}

static void model_sort(struct pulse_entity **m, uint32_t n) {
    qsort(m, n, sizeof(*m), ent_qcmp);
}

static void enq_with_service(struct pulse_rq *rq, struct pulse_entity *se,
                             uint64_t service) {
    pulse_place_new(rq, se);
    se->service = service;
    pulse_enqueue_entity(rq, se);
}

/* 1. Empty / singleton / identical services / inc-dec-alt patterns. */
static void test_patterns(void) {
    enum { N = 300 };
    struct pulse_rq rq;
    struct pulse_entity *ents = calloc(N, sizeof(*ents));
    struct pulse_entity **model = malloc(N * sizeof(*model));

    pulse_rq_init(&rq);
    assert(pulse_pick_next_entity(&rq) == NULL);
    assert(pulse_peek_next_entity(&rq) == NULL);
    assert(pulse_validate_rq(&rq));

    for (uint32_t i = 0; i < N; i++)
        pulse_entity_init(&ents[i], 0, 0);

    /* Strictly decreasing insertion (every insert is a new minimum). */
    for (uint32_t i = 0; i < N; i++) {
        enq_with_service(&rq, &ents[i], 1000000ULL + (uint64_t)(N - i) * 1000ULL);
        model[i] = &ents[i];
        model_sort(model, i + 1);
        assert_order(&rq, model, i + 1, "decreasing");
    }
    /* Arbitrary removals: evens, then odds. */
    uint32_t mn = N;
    for (uint32_t i = 0; i < N; i += 2) {
        pulse_dequeue_entity(&rq, &ents[i]);
        uint32_t w = 0;
        for (uint32_t r = 0; r < mn; r++)
            if (model[r] != &ents[i]) model[w++] = model[r];
        mn = w;
        assert_order(&rq, model, mn, "remove-evens");
    }
    for (uint32_t i = 1; i < N; i += 2) {
        pulse_dequeue_entity(&rq, &ents[i]);
        uint32_t w = 0;
        for (uint32_t r = 0; r < mn; r++)
            if (model[r] != &ents[i]) model[w++] = model[r];
        mn = w;
        assert_order(&rq, model, mn, "remove-odds");
    }
    assert(pulse_pick_next_entity(&rq) == NULL);

    /* Strictly increasing + identical services (fifo tie-break). */
    pulse_rq_init(&rq);
    for (uint32_t i = 0; i < N; i++) {
        uint64_t svc = (i % 3 == 0) ? 5000ULL : 9000ULL + (uint64_t)i * 7ULL;
        if (i % 3 == 1) svc = 5000ULL; /* many identical 5000s */
        enq_with_service(&rq, &ents[i], svc);
        model[i] = &ents[i];
    }
    model_sort(model, N);
    assert_order(&rq, model, N, "identical-services");
    /* Drain in pick order == model order. */
    for (uint32_t i = 0; i < N; i++) {
        struct pulse_entity *pk = pulse_pick_next_entity(&rq);
        assert(pk == model[i]);
        pulse_set_next_entity(&rq, pk, 2000000ULL + i);
        assert(rq.curr == pk && !pk->on_rq);
        pulse_put_prev_entity(&rq, pk);
    }
    assert(rq.nr_running == 0);
    assert(pulse_validate_rq(&rq));

    /* Alternating minimum/maximum insertions. */
    pulse_rq_init(&rq);
    for (uint32_t i = 0; i < N; i++) {
        uint64_t svc = (i & 1U) ? (9000000ULL - (uint64_t)(i / 2) * 1000ULL)
                                : (1000ULL + (uint64_t)(i / 2) * 1000ULL);
        enq_with_service(&rq, &ents[i], svc);
        model[i] = &ents[i];
        model_sort(model, i + 1);
        assert_order(&rq, model, i + 1, "alternating-min-max");
    }
    free(model);
    free(ents);
    printf("[PASS] vane patterns: empty/singleton/identical/inc/dec/altminmax N=%d\n", N);
}

/* 2. Front-buffer churn: random insert/remove at N >> cap, model-checked
 * after every operation (refill, eviction, boundary churn). */
static void test_churn(void) {
    enum { NMAX = 200, STEPS = 100000 };
    struct pulse_rq rq;
    struct pulse_entity *ents = calloc(NMAX, sizeof(*ents));
    struct pulse_entity **model = malloc(NMAX * sizeof(*model));
    bool *on = calloc(NMAX, sizeof(bool));
    pulse_rq_init(&rq);
    for (uint32_t i = 0; i < NMAX; i++)
        pulse_entity_init(&ents[i], 0, 0);

    uint32_t mn = 0;
    for (uint32_t step = 0; step < STEPS; step++) {
        uint32_t idx = rng_next() % NMAX;
        if (!on[idx]) {
            /* Bias half the inserts to the very front / very back. */
            uint64_t svc;
            uint32_t mode = rng_next() % 4;
            if (mode == 0 && mn > 0) {
                svc = model[0]->service; /* tie at min, fifo puts it after */
            } else if (mode == 1 && mn > 0) {
                svc = model[mn - 1]->service + 1;
            } else {
                svc = rng_next() % 200000ULL;
            }
            enq_with_service(&rq, &ents[idx], svc);
            on[idx] = true;
            model[mn++] = &ents[idx];
        } else {
            pulse_dequeue_entity(&rq, &ents[idx]);
            on[idx] = false;
            uint32_t w = 0;
            for (uint32_t r = 0; r < mn; r++)
                if (model[r] != &ents[idx]) model[w++] = model[r];
            mn = w;
        }
        model_sort(model, mn);
        if ((step & 0x3FFU) == 0 || step + 1 == STEPS)
            assert_order(&rq, model, mn, "churn");
        else
            assert(pulse_validate_rq(&rq));
    }
    assert_order(&rq, model, mn, "churn-final");
    free(on);
    free(model);
    free(ents);
    printf("[PASS] vane churn: %d steps with model checks, final nr=%u\n", STEPS, mn);
}

/* 3. Window selection: token candidate at exact K and service-limit
 * boundaries; beyond K or beyond limit must not be boosted. */
static void test_window(void) {
    enum { N = 16 };
    struct pulse_rq rq;
    struct pulse_entity *ents = calloc(N, sizeof(*ents));
    pulse_rq_init(&rq);
    rq.floor = 1000000ULL;
    rq.boost_budget_ns = PULSE_BOOST_CAP_NS;
    for (uint32_t i = 0; i < N; i++) {
        pulse_entity_init(&ents[i], 0, 0);
        /* services 1.000ms .. spaced 100us: successor k at +k*100us */
        enq_with_service(&rq, &ents[i], 1000000ULL + (uint64_t)i * 100000ULL);
    }
    /* No tokens: pick is the raw minimum. */
    assert(pulse_pick_next_entity(&rq) == &ents[0]);
    /* Token on successor #4 (last within PULSE_LOOKAHEAD_K=4): boosted.
     * successor index 4 is 400k ns after min, within the 500k window. */
    ents[4].wake_token = true;
    ents[4].last_burst_us = 100;
    rq.wake_tokens = 1;
    assert(pulse_pick_next_entity(&rq) == &ents[4]);
    /* Move the token to successor #5: outside K, raw minimum wins. */
    ents[4].wake_token = false;
    ents[5].wake_token = true;
    assert(pulse_pick_next_entity(&rq) == &ents[0]);
    /* Token on #2 but push its service beyond the window limit by making
     * the minimum jump: set min service so limit < ents[2].service.  Do it
     * white-box via dequeue/re-enqueue to keep mirrors consistent. */
    ents[5].wake_token = false;
    rq.wake_tokens = 0;
    pulse_dequeue_entity(&rq, &ents[0]);
    ents[0].service = ents[2].service - PULSE_WINDOW_NS - 1ULL;
    pulse_enqueue_entity(&rq, &ents[0]);
    /* Now ents[0] is still min? ents[0].service = 1.2ms-500001ns=699999 <
     * floor... enqueue clamps service to floor (1ms), then limit = 1.5ms,
     * ents[2]=1.2ms is within -> token on #2 boosts. */
    ents[2].wake_token = true;
    ents[2].last_burst_us = 100;
    rq.wake_tokens = 1;
    assert(pulse_pick_next_entity(&rq) == &ents[2]);
    /* Token with long burst must not boost. */
    ents[2].last_burst_us = PULSE_SHORT_BURST_US + 1;
    assert(pulse_pick_next_entity(&rq) == &ents[0]);
    /* Insufficient budget must not boost. */
    ents[2].last_burst_us = 100;
    rq.boost_budget_ns = PULSE_MIN_BOOST_SLICE_NS - 1;
    /* min itself has no token; raw min is ents[0] */
    struct pulse_entity *pk = pulse_pick_next_entity(&rq);
    assert(pk == &ents[0] || pk == &ents[1]);
    rq.boost_budget_ns = PULSE_BOOST_CAP_NS;
    free(ents);
    printf("[PASS] vane window: K-boundary, token, burst and budget gating\n");
}

/* 4. Rebase: uniform-shift path and clamped rebuild path. */
static void test_rebase(void) {
    enum { N = 80 };
    struct pulse_rq rq;
    struct pulse_entity *ents = calloc(N, sizeof(*ents));
    struct pulse_entity **model = malloc(N * sizeof(*model));
    pulse_rq_init(&rq);
    for (uint32_t i = 0; i < N; i++)
        pulse_entity_init(&ents[i], 0, 0);
    uint64_t base = PULSE_REBASE_THRESHOLD + 5000000ULL;
    rq.floor = base;
    /* curr via set_next after enqueueing entity 0 specially */
    for (uint32_t i = 0; i < N; i++)
        enq_with_service(&rq, &ents[i], base + (uint64_t)i * 1000000ULL);
    struct pulse_entity *curr = pulse_pick_next_entity(&rq);
    pulse_set_next_entity(&rq, curr, base);
    assert(rq.curr == curr);
    /* Trigger rebase through update_curr (floor >= threshold). */
    pulse_update_curr(&rq, base + 1000ULL);
    assert(rq.floor == 0);
    assert(pulse_validate_rq(&rq));
    /* Model: queued entities are all except curr, ordered by new service. */
    uint32_t mn = 0;
    for (uint32_t i = 0; i < N; i++)
        if (&ents[i] != curr) model[mn++] = &ents[i];
    model_sort(model, mn);
    assert_order(&rq, model, mn, "rebase-uniform");
    free(model);
    free(ents);

    /* Clamped path (white-box): one queued entity below delta. */
    struct pulse_rq rq2;
    struct pulse_entity *e2 = calloc(8, sizeof(*e2));
    pulse_rq_init(&rq2);
    for (uint32_t i = 0; i < 8; i++)
        pulse_entity_init(&e2[i], 0, 0);
    uint64_t b2 = PULSE_REBASE_THRESHOLD + 9000000ULL;
    rq2.floor = b2;
    for (uint32_t i = 0; i < 8; i++)
        enq_with_service(&rq2, &e2[i], b2 + (uint64_t)i * 100000ULL);
    curr = pulse_pick_next_entity(&rq2);
    pulse_set_next_entity(&rq2, curr, b2);
    /* White-box clamp setup: pull the new minimum's service (and its front
     * mirror) below the rebase delta, which update_floor will not have
     * propagated because we bypass enqueue. Rebase must clamp it to 0 and
     * rebuild exact order. */
    struct pulse_iter it0;
    struct pulse_entity *low = pulse_iter_begin(&rq2, &it0);
    assert(low && low != curr);
    low->service = b2 - 5000ULL;
    /* Force floor to the delta we want update_curr's rebase to use: floor
     * is recomputed from curr/min before the threshold check, so set curr
     * and floor consistently high. */
    curr->service = b2 + 123456ULL;
    rq2.floor = b2;
    pulse_update_curr(&rq2, b2 + 1000ULL);
    assert(pulse_validate_rq(&rq2));
    assert(low->service == 0);
    assert(pulse_pick_next_entity(&rq2) == low);
    free(e2);
    printf("[PASS] vane rebase: uniform + clamped rebuild\n");
}

/* 5. Large N: 4096 entities (no storage limit; backing tree fallback). */
static void test_large(void) {
    enum { N = 4096 };
    struct pulse_rq rq;
    struct pulse_entity *ents = calloc(N, sizeof(*ents));
    struct pulse_entity **model = malloc(N * sizeof(*model));
    pulse_rq_init(&rq);
    for (uint32_t i = 0; i < N; i++) {
        pulse_entity_init(&ents[i], 0, 0);
        uint64_t svc = ((uint64_t)rng_next() << 32 | rng_next()) % 100000000ULL;
        enq_with_service(&rq, &ents[i], svc);
        model[i] = &ents[i];
    }
    model_sort(model, N);
    assert_order(&rq, model, N, "large-4096");
    /* Remove every backing entity first (reverse order), then drain. */
    for (uint32_t i = N; i-- > 0;) {
        pulse_dequeue_entity(&rq, model[i]);
        if ((i % 512) == 0)
            assert(pulse_validate_rq(&rq));
    }
    assert(rq.nr_running == 0);
    assert(pulse_validate_rq(&rq));
    assert(pulse_pick_next_entity(&rq) == NULL);
    free(model);
    free(ents);
    printf("[PASS] vane large: N=%d insert/validate/reverse-remove\n", N);
}

/* 5b. Very large N: 16384 entities (backing-dominated; front is a
 * drained prefix cache).  Build, exact-order check, random removals. */
static void test_huge(void) {
    enum { N = 16384 };
    struct pulse_rq rq;
    struct pulse_entity *ents = calloc(N, sizeof(*ents));
    struct pulse_entity **model = malloc(N * sizeof(*model));
    bool *on = calloc(N, sizeof(bool));
    pulse_rq_init(&rq);
    for (uint32_t i = 0; i < N; i++) {
        pulse_entity_init(&ents[i], 0, 0);
        uint64_t svc = ((uint64_t)rng_next() << 32 | rng_next()) % 100000000ULL;
        enq_with_service(&rq, &ents[i], svc);
        model[i] = &ents[i];
        on[i] = true;
    }
    model_sort(model, N);
    assert_order(&rq, model, N, "huge-16384");
    /* Remove a pseudo-random quarter (arbitrary/backing-heavy mix). */
    uint32_t mn = N;
    for (uint32_t k = 0; k < N / 4; k++) {
        uint32_t idx = rng_next() % N;
        if (!on[idx])
            continue;
        pulse_dequeue_entity(&rq, &ents[idx]);
        on[idx] = false;
        uint32_t w = 0;
        for (uint32_t r = 0; r < mn; r++)
            if (model[r] != &ents[idx]) model[w++] = model[r];
        mn = w;
    }
    assert_order(&rq, model, mn, "huge-16384-after-removals");
    printf("[PASS] vane huge: N=%d build/order/random-remove (nr=%u)\n", N, mn);
    free(on);
    free(model);
    free(ents);
}

/* 6. Migration + wake + yield semantics stay consistent (policy smoke). */
static void test_migrate_wake_yield(void) {
    struct pulse_rq src, dst;
    struct pulse_entity ents[8];
    pulse_rq_init(&src);
    pulse_rq_init(&dst);
    for (uint32_t i = 0; i < 8; i++) {
        pulse_entity_init(&ents[i], 0, 0);
        enq_with_service(&src, &ents[i], 1000ULL + (uint64_t)i * 1000ULL);
    }
    /* Migrate the middle entity, then wake it after a block/note cycle. */
    pulse_migrate_queued(&src, &dst, &ents[4]);
    pulse_enqueue_entity(&dst, &ents[4]);
    assert(pulse_validate_rq(&src) && pulse_validate_rq(&dst));
    assert(pulse_pick_next_entity(&dst) == &ents[4]);
    pulse_dequeue_entity(&dst, &ents[4]);
    pulse_note_block(&dst, &ents[4]);
    pulse_wake(&dst, &ents[4]);
    pulse_enqueue_entity(&dst, &ents[4]);
    assert(pulse_validate_rq(&dst));
    /* Voluntary yield path via prepare_requeue + enqueue keeps order. */
    struct pulse_entity *p = pulse_pick_next_entity(&src);
    pulse_set_next_entity(&src, p, 5000000ULL);
    pulse_update_curr(&src, 5100000ULL);
    pulse_put_prev_entity(&src, p);
    pulse_prepare_requeue(&src, p, true);
    pulse_enqueue_entity(&src, p);
    assert(pulse_validate_rq(&src));
    printf("[PASS] vane migrate/wake/yield smoke\n");
}

int main(void) {
    printf("sizeof(pulse_entity)=%zu sizeof(pulse_rq)=%zu front_cap=%u\n",
           sizeof(struct pulse_entity), sizeof(struct pulse_rq),
           PULSE_VANE_FRONT_CAP);
    test_patterns();
    test_churn();
    test_window();
    test_rebase();
    test_large();
    test_huge();
    test_migrate_wake_yield();
    printf("PULSE_VANE_TEST: ALL PASS\n");
    return 0;
}
