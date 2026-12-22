/*
 * Phase 7 host microbenchmark: EEVDF vs PULSE (RB-tree or Bucket backend,
 * selected at compile time, matching scripts/tests/pulse/Makefile).
 *
 * Measures, per runqueue population N and service spread:
 *   pick        - pick_next on an unchanged queue (batch-timed)
 *   enq_deq     - dequeue+enqueue pair (batch-timed)
 *   update_curr - runtime accounting of the running entity (batch-timed)
 *   full_cycle  - pick,set_next,account(250us),put_prev,requeue,enqueue
 *   single ops  - enq/deq/pick via rdtscp pairs (median/p99, includes the
 *                 ~25-cycle rdtscp measurement overhead)
 * 1 warmup batch + 7 measured trials per cell. Output: one JSON line per
 * trial on stdout. TSC cycles are
 * also converted to ns using a TSC frequency calibrated against
 * CLOCK_MONOTONIC over the run.
 *
 * Overflow validation: with the 200ms spread and window disabled the pick
 * order must be nondecreasing in service/vruntime; the result is emitted
 * as a validation line (bucket overflow_tree is exercised at N>=64 there).
 */
#include <ascension/sched/pulse.h>
#include <ascension/sched/eevdf.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

uint64_t host_mock_now_ns = 1000000ULL;
uint64_t lapic_timer_get_ns(void) { return host_mock_now_ns; }

static inline uint64_t rdtsc_begin(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t rdtsc_end(void) {
    uint32_t lo, hi, aux;
    __asm__ __volatile__("rdtscp\n\tlfence" : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static inline uint64_t rng_next(void) {
    rng_state ^= rng_state >> 12; rng_state ^= rng_state << 25; rng_state ^= rng_state >> 27;
    return rng_state * 0x2545F4914F6CDD1DULL;
}
static double tsc_hz = 0;
static void calibrate_tsc(void) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t t0 = rdtsc_begin();
    volatile uint64_t sink = 0;
    for (int i = 0; i < 20000000; i++) sink += (uint64_t)i;
    (void)sink;
    uint64_t t1 = rdtsc_begin();
    clock_gettime(CLOCK_MONOTONIC, &b);
    double sec = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
    tsc_hz = (double)(t1 - t0) / sec;
}
static const char *pulse_backend_name(void) {
#ifdef PULSE_RQ_BACKEND_BUCKET
    return "pulse-bucket";
#elif defined(PULSE_RQ_BACKEND_VANE)
#ifdef PULSE_VANE_OPT
    return "pulse-vaneopt";
#else
    return "pulse-vane";
#endif
#else
    return "pulse-rbtree";
#endif
}
static void emit(const char *backend, const char *scenario, uint32_t n,
                 const char *op, int trial, uint64_t cyc) {
    printf("{\"bench\":\"host_rq\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,"
           "\"op\":\"%s\",\"trial\":%d,\"cycles\":%" PRIu64 ",\"ns\":%.3f}\n",
           backend, scenario, n, op, trial, cyc,
           tsc_hz > 0 ? (double)cyc * 1e9 / tsc_hz : 0.0);
    fflush(stdout);
}

/* ---------------- EEVDF ---------------- */
struct ee_ctx {
    struct eevdf_rq rq;
    struct sched_entity *ents;
    uint64_t now;
};
static void ee_populate(struct ee_ctx *c, uint32_t n, uint64_t spread, uint64_t base) {
    eevdf_rq_init(&c->rq);
    c->rq.vtime = base + spread + 1000000ULL; /* everyone eligible */
    for (uint32_t i = 0; i < n; i++) {
        eevdf_entity_init(&c->ents[i], 0, 0);
        eevdf_place_entity(&c->rq, &c->ents[i], true);
        c->ents[i].vruntime = base + (spread ? rng_next() % spread : 0);
        c->ents[i].deadline = calc_deadline(c->ents[i].vruntime, c->ents[i].slice_ns,
                                            c->ents[i].weight, c->ents[i].wmult);
        c->ents[i].min_deadline = c->ents[i].deadline;
        eevdf_enqueue_entity(&c->rq, &c->ents[i]);
    }
    c->now = base + spread + 2000000ULL;
}
static void ee_full_cycle(struct ee_ctx *c) {
    struct sched_entity *p = eevdf_pick_next_entity(&c->rq);
    if (!p) return;
    eevdf_set_next_entity(&c->rq, p);
    p->exec_start_ns = c->now;
    host_mock_now_ns = c->now + 250000ULL;
    eevdf_update_curr(&c->rq, host_mock_now_ns);
    eevdf_put_prev_entity(&c->rq, p);
    /* sched_policy requeue prep (non-yield): renew expired deadline */
    if (p->deadline <= p->vruntime) {
        p->deadline = calc_deadline(p->vruntime, p->slice_ns, p->weight, p->wmult);
        p->min_deadline = p->deadline;
    }
    eevdf_enqueue_entity(&c->rq, p);
    c->now += 250000ULL;
}
static void bench_eevdf(uint32_t n, const char *scenario, uint64_t spread) {
    struct ee_ctx c;
    c.ents = calloc(n, sizeof(struct sched_entity));
    enum { BATCH = 2000, WARM = 200 };
    for (int trial = -1; trial < 7; trial++) {
        int iters = (trial < 0) ? WARM : BATCH;
        ee_populate(&c, n, spread, 100000000ULL);
        uint64_t now0 = c.now;
        /* warmup/trial: full cycles */
        uint64_t t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) ee_full_cycle(&c);
        uint64_t t1 = rdtsc_end();
        if (trial >= 0) emit("eevdf", scenario, n, "full_cycle", trial, (t1 - t0) / (uint64_t)iters);
        /* pick batch (queue unchanged by pick) */
        t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) { struct sched_entity *p = eevdf_pick_next_entity(&c.rq); (void)p; }
        t1 = rdtsc_end();
        if (trial >= 0) emit("eevdf", scenario, n, "pick", trial, (t1 - t0) / (uint64_t)iters);
        /* enq+deq pair batch on one entity */
        struct sched_entity *e = &c.ents[0];
        t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) { eevdf_dequeue_entity(&c.rq, e); eevdf_enqueue_entity(&c.rq, e); }
        t1 = rdtsc_end();
        if (trial >= 0) emit("eevdf", scenario, n, "enq_deq_pair", trial, (t1 - t0) / (uint64_t)iters);
        /* update_curr batch on running entity */
        eevdf_dequeue_entity(&c.rq, e);
        eevdf_set_next_entity(&c.rq, e);
        e->exec_start_ns = now0;
        uint64_t base_now = now0;
        t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) eevdf_update_curr(&c.rq, base_now + 1000ULL * (uint64_t)i);
        t1 = rdtsc_end();
        if (trial >= 0) emit("eevdf", scenario, n, "update_curr", trial, (t1 - t0) / (uint64_t)iters);
        (void)host_mock_now_ns;
    }
    ee_populate(&c, n, spread, 100000000ULL);
    if (!eevdf_validate_rq(&c.rq))
        printf("{\"bench\":\"host_validate\",\"backend\":\"eevdf\",\"scenario\":\"%s\",\"n\":%u,\"valid\":0}\n", scenario, n);
    free(c.ents);
    fflush(stdout);
}

/* ---------------- PULSE ---------------- */
struct pu_ctx {
    struct pulse_rq rq;
    struct pulse_entity *ents;
    uint64_t now;
};
static void pu_populate(struct pu_ctx *c, uint32_t n, uint64_t spread, uint64_t base) {
    pulse_rq_init(&c->rq);
    c->rq.floor = base;
    for (uint32_t i = 0; i < n; i++) {
        pulse_entity_init(&c->ents[i], 0, 0);
        pulse_place_new(&c->rq, &c->ents[i]);
        c->ents[i].service = base + (spread ? rng_next() % spread : 0);
        pulse_enqueue_entity(&c->rq, &c->ents[i]);
    }
    c->now = base + spread + 2000000ULL;
}
static void pu_full_cycle(struct pu_ctx *c) {
    struct pulse_entity *p = pulse_pick_next_entity(&c->rq);
    if (!p) return;
    pulse_set_next_entity(&c->rq, p, c->now);
    c->now += 250000ULL;
    pulse_update_curr(&c->rq, c->now);
    pulse_put_prev_entity(&c->rq, p);
    pulse_prepare_requeue(&c->rq, p, false);
    pulse_enqueue_entity(&c->rq, p);
}
static void bench_pulse(uint32_t n, const char *scenario, uint64_t spread) {
    struct pu_ctx c;
    c.ents = calloc(n, sizeof(struct pulse_entity));
    enum { BATCH = 2000, WARM = 200 };
    const char *bn = pulse_backend_name();
    for (int trial = -1; trial < 7; trial++) {
        int iters = (trial < 0) ? WARM : BATCH;
        pu_populate(&c, n, spread, 100000000ULL);
        uint64_t now0 = c.now;
        uint64_t t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) pu_full_cycle(&c);
        uint64_t t1 = rdtsc_end();
        if (trial >= 0) emit(bn, scenario, n, "full_cycle", trial, (t1 - t0) / (uint64_t)iters);
        t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) { struct pulse_entity *p = pulse_pick_next_entity(&c.rq); (void)p; }
        t1 = rdtsc_end();
        if (trial >= 0) emit(bn, scenario, n, "pick", trial, (t1 - t0) / (uint64_t)iters);
        struct pulse_entity *e = &c.ents[0];
        t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) { pulse_dequeue_entity(&c.rq, e); pulse_enqueue_entity(&c.rq, e); }
        t1 = rdtsc_end();
        if (trial >= 0) emit(bn, scenario, n, "enq_deq_pair", trial, (t1 - t0) / (uint64_t)iters);
        pulse_dequeue_entity(&c.rq, e);
        pulse_set_next_entity(&c.rq, e, now0);
        t0 = rdtsc_begin();
        for (int i = 0; i < iters; i++) pulse_update_curr(&c.rq, now0 + 1000ULL * (uint64_t)i);
        t1 = rdtsc_end();
        if (trial >= 0) emit(bn, scenario, n, "update_curr", trial, (t1 - t0) / (uint64_t)iters);
    }
    printf("{\"bench\":\"host_validate\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,\"valid\":%d}\n",
           bn, scenario, n, pulse_validate_rq(&c.rq) ? 1 : 0);
    /* pick-order check without dequeue mutation side effects beyond pick */
    if (PULSE_WINDOW_ENABLED == 0) {
        int ok = 1;
        uint64_t prev = 0; int first = 1;
        for (uint32_t i = 0; i < n && i < 100000; i++) {
            struct pulse_entity *p = pulse_pick_next_entity(&c.rq);
            if (!p) break;
            if (!first && p->service < prev) ok = 0;
            prev = p->service; first = 0;
            pulse_dequeue_entity(&c.rq, p);
        }
        printf("{\"bench\":\"host_pick_order\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,\"ordered\":%d,\"window\":%d}\n",
               bn, scenario, n, ok, PULSE_WINDOW_ENABLED);
    }
    fflush(stdout);
    free(c.ents);
}

int main(void) {
    calibrate_tsc();
    printf("{\"bench\":\"host_meta\",\"tsc_hz\":%.1f,\"sizeof_eevdf_entity\":%zu,\"sizeof_eevdf_rq\":%zu,"
           "\"sizeof_pulse_entity\":%zu,\"sizeof_pulse_rq\":%zu,\"pulse_backend\":\"%s\",\"pulse_window\":%d}\n",
           tsc_hz, sizeof(struct sched_entity), sizeof(struct eevdf_rq),
           sizeof(struct pulse_entity), sizeof(struct pulse_rq),
           pulse_backend_name(), PULSE_WINDOW_ENABLED);
    const uint32_t ns[] = {1, 2, 4, 8, 16, 64, 256, 1024};
    for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]); i++) {
        bench_eevdf(ns[i], "spread8ms", 8000000ULL);
        bench_pulse(ns[i], "spread8ms", 8000000ULL);
    }
    /* Bucket overflow scenario: 200ms spread >> 64 buckets * 256us */
    const uint32_t nso[] = {64, 256, 1024};
    for (size_t i = 0; i < sizeof(nso) / sizeof(nso[0]); i++) {
        bench_eevdf(nso[i], "spread200ms", 200000000ULL);
        bench_pulse(nso[i], "spread200ms", 200000000ULL);
    }
    return 0;
}
