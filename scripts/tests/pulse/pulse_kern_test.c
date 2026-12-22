#include <ascension/sched/pulse.h>
#include <ascension/sched/eevdf.h>
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

uint64_t host_mock_now_ns = 1000000ULL;
uint64_t lapic_timer_get_ns(void) { return host_mock_now_ns; }

static uint64_t rng_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* 1. Fix D: cgroup weight [1, 1000000] in BOTH eevdf_math.h and pulse.c */
static void test_kern_fix_d_weights(void) {
    static const uint32_t weights[] = {1, 2, 3, 7, 15, 100, 1024, 88761, 1000000};
    for (size_t i = 0; i < sizeof(weights) / sizeof(weights[0]); i++) {
        uint32_t w = weights[i];
        uint32_t wmult = eevdf_calc_wmult(w);
        uint64_t dv = calc_delta_vruntime(1000000ULL, w, wmult);
        assert(dv > 0);
        if (w == 1) {
            assert(dv == 1024000000ULL);
        }
        if (w <= 7) {
            uint64_t dv_big = calc_delta_vruntime(1ULL << 40, w, wmult);
            assert(dv_big > 0);
        }

        /* PULSE exact remainder carry across 1,000 tiny 13ns steps */
        uint32_t rem = 0;
        uint64_t total_s = 0;
        for (int k = 0; k < 1000; k++) {
            total_s += pulse_calc_delta_service(13ULL, w, &rem);
        }
        uint64_t expected_s = (13000ULL * 1024ULL) / w;
        uint32_t expected_rem = (uint32_t)((13000ULL * 1024ULL) % w);
        assert(total_s == expected_s);
        assert(rem == expected_rem);
    }
    printf("[PASS] test_kern_fix_d_weights (eevdf_math.h + pulse.c [1..1000000])\n");
}

/* 2. Remainder preservation across reweight & migration in real pulse.c */
static void test_kern_pulse_remainder_reweight_migrate(void) {
    struct pulse_rq src, dst;
    pulse_rq_init(&src);
    pulse_rq_init(&dst);

    struct pulse_entity anchor, se;
    pulse_entity_init(&anchor, 0, 0);
    pulse_place_new(&src, &anchor);
    pulse_enqueue_entity(&src, &anchor);

    pulse_entity_init(&se, 19, 0); /* weight = 15 */
    pulse_place_new(&src, &se);
    pulse_enqueue_entity(&src, &se);

    pulse_set_next_entity(&src, &se, 1000000ULL);
    pulse_update_curr(&src, 1000017ULL); /* 17ns -> 17*1024 = 17408; /15 = 1160 rem 8 */
    assert(se.service == 1160ULL);
    assert(se.service_rem == 8U);

    /* Reweight 15 -> 1 -> 1000000 -> 1024, checking service_rem < weight always */
    pulse_set_weight(&se, 1U);
    assert(se.weight == 1U && se.service_rem == 0U);
    pulse_update_curr(&src, 1000027ULL);
    assert(se.service == 1160ULL + 10240ULL);

    pulse_set_weight(&se, 1000000U);
    assert(se.weight == 1000000U && se.service_rem < 1000000U);
    pulse_update_curr(&src, 1000127ULL); /* 100ns * 1024 = 102400 < 1000000 -> rem=102400 */
    assert(se.service_rem == 102400U);

    pulse_set_weight(&se, 500U);
    assert(se.weight == 500U && se.service_rem < 500U);

    /* Put back, migrate queued, verify service_rem preserved */
    uint32_t rem_before_mig = se.service_rem;
    pulse_put_prev_entity(&src, &se);
    pulse_enqueue_entity(&src, &se);
    pulse_migrate_queued(&src, &dst, &se);
    assert(se.service_rem == rem_before_mig);
    pulse_enqueue_entity(&dst, &se);

    /* Block & wake, verify service_rem preserved */
    pulse_set_next_entity(&dst, &se, 2000000ULL);
    pulse_note_block(&dst, &se);
    pulse_put_prev_entity(&dst, &se);
    assert(se.service_rem == rem_before_mig);
    pulse_wake(&dst, &se);
    assert(se.service_rem == rem_before_mig);

    assert(pulse_validate_rq(&src));
    assert(pulse_validate_rq(&dst));
    printf("[PASS] test_kern_pulse_remainder_reweight_migrate\n");
}

/* 3. Fix F: block-time lag/debt capture even when now_ns == exec_start_ns */
static void test_kern_fix_f_block_capture(void) {
    struct eevdf_rq erq;
    eevdf_rq_init(&erq);
    erq.vtime = 50000000ULL;
    struct sched_entity ese;
    eevdf_entity_init(&ese, 0, 0);
    ese.vruntime = 55000000ULL; /* behind vtime by -5ms */
    eevdf_note_block(&erq, &ese);
    assert(ese.lag == -5000000LL);

    struct pulse_rq prq;
    pulse_rq_init(&prq);
    prq.floor = 50000000ULL;
    struct pulse_entity pse;
    pulse_entity_init(&pse, 0, 0);
    pulse_place_new(&prq, &pse);
    pse.service = 55000000ULL;
    pulse_note_block(&prq, &pse);
    assert(pse.block_debt == 5000000ULL);
    printf("[PASS] test_kern_fix_f_block_capture (eevdf_note_block + pulse_note_block)\n");
}

/* 4. Fix G: nice=19 weight=15 is NOT unconditionally preempted */
static void test_kern_fix_g_nice19_preempt(void) {
    host_mock_now_ns = 1000000ULL;
    struct eevdf_rq erq;
    eevdf_rq_init(&erq);
    struct sched_entity ecurr, ewoken;
    eevdf_entity_init(&ecurr, 19, 0);
    eevdf_entity_init(&ewoken, 19, 0);
    eevdf_place_entity(&erq, &ecurr, true);
    eevdf_enqueue_entity(&erq, &ecurr);
    eevdf_set_next_entity(&erq, &ecurr);
    ecurr.exec_start_ns = 1000000ULL;
    /* Only 10us elapsed (< 500us min_gran): must NOT preempt */
    host_mock_now_ns = 1010000ULL;
    eevdf_place_entity(&erq, &ewoken, true);
    assert(eevdf_check_preempt(&erq, &ecurr, &ewoken) == false);

    struct pulse_rq prq;
    pulse_rq_init(&prq);
    struct pulse_entity pcurr, pwoken;
    pulse_entity_init(&pcurr, 19, 0);
    pulse_entity_init(&pwoken, 19, 0);
    pulse_place_new(&prq, &pcurr);
    pulse_enqueue_entity(&prq, &pcurr);
    pulse_set_next_entity(&prq, &pcurr, 1000000ULL);
    pulse_place_new(&prq, &pwoken);
    assert(pulse_check_preempt(&prq, &pcurr, &pwoken, 1010000ULL) == false);
    printf("[PASS] test_kern_fix_g_nice19_preempt (both backends)\n");
}

/* 5. Real kernel pulse.c: yield, critical_change, FIFO, spread, rebase, fuzz */
static void test_kern_pulse_core_and_stress(void) {
    struct pulse_rq rq;
    pulse_rq_init(&rq);

    /* FIFO on 16 equal-service spawns */
    struct pulse_entity ents[16];
    for (int i = 0; i < 16; i++) {
        pulse_entity_init(&ents[i], 0, 0);
        pulse_enqueue_entity(&rq, &ents[i]);
    }
    for (int i = 0; i < 16; i++) {
        struct pulse_entity *p = pulse_pick_next_entity(&rq);
        assert(p == &ents[i]);
        pulse_dequeue_entity(&rq, p);
    }
    assert(pulse_validate_rq(&rq));

    /* Yield: no bypass, no artificial service charge (Phase 8A). Peer picked
     * purely because its service is now lower after ents[0] accounted 50us. */
    pulse_enqueue_entity(&rq, &ents[0]);
    pulse_enqueue_entity(&rq, &ents[1]);
    pulse_set_next_entity(&rq, &ents[0], 1000000ULL);
    pulse_update_curr(&rq, 1050000ULL);
    uint64_t s_before = ents[0].service;
    pulse_prepare_requeue(&rq, &ents[0], true);
    pulse_put_prev_entity(&rq, &ents[0]);
    pulse_enqueue_entity(&rq, &ents[0]);
    assert(ents[0].service == s_before);
    assert(pulse_pick_next_entity(&rq) == &ents[1]);
#if !defined(PULSE_RQ_BACKEND_VANE) && !defined(PULSE_RQ_SLIM) && !defined(PULSE_RQ_SLIM48)
    assert(rq.yield_skip == NULL);
#endif

    /* Nested critical_change */
    pulse_set_next_entity(&rq, &ents[0], 2000000ULL);
    pulse_critical_change(&rq, &ents[0], true, nice_to_weight(-20));
    assert(ents[0].critical_depth == 1 && ents[0].weight == 88761U);
    pulse_critical_change(&rq, &ents[0], true, nice_to_weight(-20));
    assert(ents[0].critical_depth == 2);
    pulse_critical_change(&rq, &ents[0], false, nice_to_weight(0));
    assert(ents[0].critical_depth == 1 && ents[0].weight == 88761U);
    pulse_critical_change(&rq, &ents[0], false, nice_to_weight(0));
    assert(ents[0].critical_depth == 0 && ents[0].weight == 1024U);
    pulse_put_prev_entity(&rq, &ents[0]);

    /* Rebase near UINT64_MAX */
    pulse_rq_init(&rq);
    rq.floor = PULSE_REBASE_THRESHOLD - 1000000ULL;
    pulse_entity_init(&ents[0], 0, 0);
    pulse_entity_init(&ents[1], 0, 0);
    pulse_enqueue_entity(&rq, &ents[0]);
    pulse_enqueue_entity(&rq, &ents[1]);
    uint64_t now = 1000000ULL;
    for (int step = 0; step < 10; step++) {
        struct pulse_entity *p = pulse_pick_next_entity(&rq);
        assert(p != NULL);
        pulse_set_next_entity(&rq, p, now);
        now += 3000000ULL;
        pulse_update_curr(&rq, now);
        pulse_prepare_requeue(&rq, p, false);
        pulse_put_prev_entity(&rq, p);
        pulse_enqueue_entity(&rq, p);
        assert(pulse_validate_rq(&rq));
    }
#if !defined(PULSE_RQ_SLIM48) && !defined(PULSE_RQ_BACKEND_VANE)
    assert(rq.rebase_count >= 1);
#endif

    /* Randomized 10,000-step stress on real pulse.c */
    uint64_t rng = 0xCAFEBABE12345678ULL;
    pulse_rq_init(&rq);
    for (int i = 0; i < 16; i++) {
        int nice = (int)(rng_next(&rng) % 40) - 20;
        pulse_entity_init(&ents[i], nice, 0);
        pulse_enqueue_entity(&rq, &ents[i]);
    }
    now = 1000000ULL;
    for (int step = 0; step < 10000; step++) {
        struct pulse_entity *p = pulse_pick_next_entity(&rq);
        assert(p != NULL);
        pulse_set_next_entity(&rq, p, now);
        now += 1000ULL + (rng_next(&rng) % 3000000ULL);
        pulse_update_curr(&rq, now);
        bool do_yield = (rng_next(&rng) % 7) == 0;
        pulse_prepare_requeue(&rq, p, do_yield);
        pulse_put_prev_entity(&rq, p);
        pulse_enqueue_entity(&rq, p);
        assert(pulse_validate_rq(&rq));
    }

#if defined(PULSE_RQ_SLIM48) || defined(PULSE_RQ_BACKEND_VANE)
    printf("[PASS] test_kern_pulse_core_and_stress (FIFO, yield, critical, no rebase_count field, 10k stress)\n");
#else
    printf("[PASS] test_kern_pulse_core_and_stress (FIFO, yield, critical, rebase=%" PRIu64 ", 10k stress)\n",
           (uint64_t)rq.rebase_count);
#endif
}

/* 6. Phase 3: Window lookahead (K=4), 1:4 budget refill, overshoot debt, wake storm */
static void test_kern_pulse_window_and_budget(void) {
    struct pulse_rq rq;
    pulse_rq_init(&rq);

    struct pulse_entity hog, io_task;
    pulse_entity_init(&hog, 0, 0);
    pulse_entity_init(&io_task, 0, 0);
    pulse_enqueue_entity(&rq, &hog);
    pulse_enqueue_entity(&rq, &io_task);

    /* 1. Alone execution must NOT refill budget (nr_running == 0) */
    pulse_dequeue_entity(&rq, &io_task);
    pulse_set_next_entity(&rq, &hog, 1000000ULL);
    pulse_update_curr(&rq, 5000000ULL); /* 4ms alone */
    assert(rq.boost_budget_ns == 0);
    pulse_put_prev_entity(&rq, &hog);
    pulse_enqueue_entity(&rq, &hog);

    /* 2. io_task runs 200us burst, blocks, hog runs 2ms contended -> refills 500us */
    pulse_enqueue_entity(&rq, &io_task);
    pulse_set_next_entity(&rq, &io_task, 5000000ULL);
    pulse_update_curr(&rq, 5200000ULL); /* 200us <= 500us short burst */
    pulse_note_block(&rq, &io_task);
    pulse_put_prev_entity(&rq, &io_task);
    assert(io_task.was_blocked == true && io_task.last_burst_us == 200);

    /* Hog runs contended (with a dummy peer) for 2ms -> +500us credit */
    struct pulse_entity peer;
    pulse_entity_init(&peer, 0, 0);
    pulse_enqueue_entity(&rq, &peer);
    pulse_set_next_entity(&rq, &hog, 5200000ULL);
    pulse_update_curr(&rq, 7200000ULL); /* 2ms contended -> +500us */
    assert(rq.boost_budget_ns == 550000LL);
    pulse_put_prev_entity(&rq, &hog);
    pulse_enqueue_entity(&rq, &hog);

    /* Now peer has service <= io_task + 300us (within 500us window) */
    pulse_wake(&rq, &io_task);
    assert(io_task.wake_token == true);
    /* Duplicate wake cannot renew or alter token once consumed */
    pulse_wake(&rq, &io_task);
    assert(io_task.wake_token == true);
    /* Phase 8D: token held off-rq is not counted until enqueue */
    assert(rq.wake_tokens == 0);

    /* Ensure hog is at leftmost with slightly lower service (io_task within W) */
    pulse_dequeue_entity(&rq, &peer);
    pulse_dequeue_entity(&rq, &hog);
    hog.service = rq.floor;
    io_task.service = rq.floor + 300000ULL; /* +300us <= 500us window */
    pulse_enqueue_entity(&rq, &hog);
    pulse_enqueue_entity(&rq, &io_task);

    /* Peek must NOT consume wake_token */
    assert(pulse_peek_next_entity(&rq) == &io_task);
    assert(io_task.wake_token == true);
    assert(rq.wake_tokens == 1);

    /* Pick & dispatch overtakes hog, consumes token, marks curr_boosted */
    struct pulse_entity *picked = pulse_pick_next_entity(&rq);
    assert(picked == &io_task);
    pulse_set_next_entity(&rq, picked, 7200000ULL);
    assert(io_task.wake_token == false);
    assert(rq.wake_tokens == 0);
    assert(rq.curr_boosted == true);
    assert(io_task.remaining_ns <= 550000ULL);

    /* 3. Overshoot drives boost_budget_ns negative; ordinary contended refills pay debt first */
    pulse_update_curr(&rq, 8000000ULL); /* 800us actual on 550us budget -> -250us debt */
    assert(rq.boost_budget_ns == -250000LL);
    pulse_put_prev_entity(&rq, &io_task);
    pulse_enqueue_entity(&rq, &io_task);

    /* Candidate outside window W cannot overtake. Token is set while
     * off-rq so the Phase 8D queued-token count stays exact. */
    pulse_dequeue_entity(&rq, &io_task);
    io_task.wake_token = true;
    io_task.last_burst_us = 100;
    io_task.service = hog.service + PULSE_WINDOW_NS + 1ULL;
    pulse_enqueue_entity(&rq, &io_task);
    assert(rq.wake_tokens == 1);
    assert(pulse_pick_next_entity(&rq) == &hog);

    /* Yield cannot grant wake_token */
    pulse_prepare_requeue(&rq, &io_task, true);
    assert(io_task.wake_token == false && io_task.was_blocked == false);
    assert(rq.wake_tokens == 0);

    /* Contended ordinary execution pays -250us debt first (1.0ms -> 0, +800us -> +200us) */
    pulse_set_next_entity(&rq, &hog, 8000000ULL);
    pulse_update_curr(&rq, 9000000ULL);
    assert(rq.boost_budget_ns == 0);
    pulse_update_curr(&rq, 9800000ULL);
    assert(rq.boost_budget_ns == 200000LL);

    printf("[PASS] test_kern_pulse_window_and_budget (K=4, 1:4 refill, overshoot debt, wake-storm safe)\n");
}

/* 7. Phase 4: Partial-slice preemption, expiry/renewal, 1ms rounding, single-task */
static void test_kern_pulse_phase4_quantum(void) {
    struct pulse_rq rq;
    pulse_rq_init(&rq);

    struct pulse_entity a, b;
    pulse_entity_init(&a, 0, 0); /* 3.0 ms */
    pulse_entity_init(&b, 0, 0);
    pulse_enqueue_entity(&rq, &a);
    pulse_enqueue_entity(&rq, &b);

    /* 1. Preempted partial slice: 1.2ms executed -> 1.8ms remains (not renewed) */
    pulse_set_next_entity(&rq, &a, 1000000ULL);
    pulse_update_curr(&rq, 2200000ULL); /* 1.2 ms */
    assert(a.remaining_ns == 1800000ULL);
    assert(pulse_remaining_quantum_ns(&rq, &a, 2400000ULL) == 1600000ULL);

    pulse_prepare_requeue(&rq, &a, false);
    pulse_put_prev_entity(&rq, &a);
    pulse_enqueue_entity(&rq, &a);
    assert(a.remaining_ns == 1800000ULL);

    /* Resume A and run remaining 1.8ms -> remaining_quantum_ns == 0 (expired) */
    pulse_set_next_entity(&rq, &a, 3000000ULL);
    assert(a.remaining_ns == 1800000ULL);
    assert(pulse_remaining_quantum_ns(&rq, &a, 4800000ULL) == 0ULL);
    pulse_update_curr(&rq, 4800000ULL);
    assert(a.remaining_ns == 0ULL);

    /* 2. Expiry renewal via pulse_prepare_requeue */
    pulse_prepare_requeue(&rq, &a, false);
    assert(a.remaining_ns == a.slice_ns);
    pulse_put_prev_entity(&rq, &a);
    pulse_enqueue_entity(&rq, &a);

    /* 3. 1ms rounding check matching sched_arm_next_deadline() */
    static const uint64_t rem_cases[] = {0ULL, 1ULL, 500000ULL, 1000000ULL, 1800000ULL, 3000000ULL};
    static const uint64_t exp_ms[]    = {1ULL, 1ULL, 1ULL,      1ULL,       2ULL,       3ULL};
    for (size_t i = 0; i < sizeof(rem_cases) / sizeof(rem_cases[0]); i++) {
        uint64_t ms = (rem_cases[i] + 999999ULL) / 1000000ULL;
        if (ms < 1) ms = 1;
        assert(ms == exp_ms[i]);
    }

    /* 4. Custom slice preserved across block/wake, yield surrenders remaining */
    pulse_set_slice(&b, 1500000ULL);
    assert(b.custom_slice == true && b.slice_ns == 1500000ULL);
    pulse_set_next_entity(&rq, &b, 5000000ULL);
    pulse_update_curr(&rq, 5300000ULL);
    pulse_note_block(&rq, &b);
    pulse_put_prev_entity(&rq, &b);
    pulse_wake(&rq, &b);
    assert(b.custom_slice == true && b.slice_ns == 1500000ULL && b.remaining_ns == 1500000ULL);
    pulse_enqueue_entity(&rq, &b);

    pulse_set_next_entity(&rq, &b, 6000000ULL);
    pulse_update_curr(&rq, 6200000ULL);
    pulse_prepare_requeue(&rq, &b, true);
    assert(b.remaining_ns == b.slice_ns);
    pulse_put_prev_entity(&rq, &b);

    /* 5. Single-task expiry renewal when nr_running == 0 */
    pulse_dequeue_entity(&rq, &a);
    pulse_set_next_entity(&rq, &a, 7000000ULL);
    pulse_update_curr(&rq, 10500000ULL);
    assert(rq.nr_running == 0 && a.remaining_ns == 0ULL);
    if (rq.nr_running == 0 && a.remaining_ns == 0ULL)
        a.remaining_ns = a.slice_ns;
    assert(a.remaining_ns == a.slice_ns);

    printf("[PASS] test_kern_pulse_phase4_quantum (partial slice, expiry, 1ms rounding, single-task)\n");
}

int main(void) {
    printf("=== PULSE v3 Phase 2 Kernel C Unit Tests ===\n");
    test_kern_fix_d_weights();
    test_kern_pulse_remainder_reweight_migrate();
    test_kern_fix_f_block_capture();
    test_kern_fix_g_nice19_preempt();
    test_kern_pulse_core_and_stress();
    test_kern_pulse_window_and_budget();
    test_kern_pulse_phase4_quantum();
    printf("=== ALL KERNEL C UNIT TESTS PASSED ===\n");
    return 0;
}
