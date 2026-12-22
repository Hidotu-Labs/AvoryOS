/*
 * Extended PULSE runqueue microbenchmark (compile-time backend:
 * rbtree | bucket | vane).  Complements pulse7_host_bench.c (which covers
 * pick/enq_deq/update_curr/full_cycle at N<=1024 in two scenarios) with:
 * build (per-enqueue), drain (per-dequeue), peek, arbitrary (median
 * entity) enq/deq, ordered iteration, cross-rq migration pair, Window-on
 * pick with a wake token on successsor #2, N=0..4096 coverage, single-op
 * rdtscp percentiles (p50/p95/p99/p99.9, includes measurement overhead),
 * and an untimed insertion-position distribution pass.
 *
 * Trace generation uses a per-(N,scenario) fixed seed: every backend sees
 * identical service assignments and insertion orders.
 */
#include <ascension/sched/pulse.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static uint64_t rng_state;
static inline uint64_t rng_next(void) {
    rng_state ^= rng_state >> 12; rng_state ^= rng_state << 25; rng_state ^= rng_state >> 27;
    return rng_state * 0x2545F4914F6CDD1DULL;
}

static const char *backend_name(void) {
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

static void emit(const char *scenario, uint32_t n, const char *op, int trial, uint64_t cyc) {
    printf("{\"bench\":\"rqx\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,"
           "\"op\":\"%s\",\"trial\":%d,\"cycles\":%" PRIu64 "}\n",
           backend_name(), scenario, n, op, trial, cyc);
    fflush(stdout);
}

struct ctx {
    struct pulse_rq rq;
    struct pulse_rq rq2;
    struct pulse_entity *ents;
    uint64_t now;
    uint64_t *svc; /* assigned services, for deterministic rebuilds */
};

static void seed_rng(uint32_t n, const char *scenario) {
    uint64_t h = 0x243f6a8885a308d3ULL ^ (uint64_t)n * 0x9e3779b97f4a7c15ULL;
    for (const char *p = scenario; *p; p++)
        h = (h ^ (uint64_t)*p) * 1099511628211ULL;
    rng_state = h ? h : 1;
}

/* Compute the deterministic service assignment for (n,scenario). */
static void assign_services(struct ctx *c, uint32_t n, const char *scenario) {
    seed_rng(n, scenario);
    uint64_t base = 100000000ULL;
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(scenario, "inc") == 0)
            c->svc[i] = base + (uint64_t)i * 100000ULL;
        else if (strcmp(scenario, "dec") == 0)
            c->svc[i] = base + (uint64_t)(n - i) * 100000ULL;
        else if (strcmp(scenario, "spread200ms") == 0)
            c->svc[i] = base + (rng_next() % 200000000ULL);
        else if (strcmp(scenario, "identical") == 0)
            c->svc[i] = base; /* fifo_seq decides every tie */
        else /* spread8ms */
            c->svc[i] = base + (rng_next() % 8000000ULL);
    }
}

static void populate(struct ctx *c, uint32_t n) {
    pulse_rq_init(&c->rq);
    pulse_rq_init(&c->rq2);
    c->rq.floor = 100000000ULL;
    c->rq2.floor = 100000000ULL;
    for (uint32_t i = 0; i < n; i++) {
        pulse_entity_init(&c->ents[i], 0, 0);
        pulse_place_new(&c->rq, &c->ents[i]);
        c->ents[i].service = c->svc[i];
        pulse_enqueue_entity(&c->rq, &c->ents[i]);
    }
    c->now = 200000000ULL;
}

static void full_cycle(struct ctx *c) {
    struct pulse_entity *p = pulse_pick_next_entity(&c->rq);
    if (!p) return;
    pulse_set_next_entity(&c->rq, p, c->now);
    c->now += 250000ULL;
    pulse_update_curr(&c->rq, c->now);
    pulse_put_prev_entity(&c->rq, p);
    pulse_prepare_requeue(&c->rq, p, false);
    pulse_enqueue_entity(&c->rq, p);
}

static struct pulse_entity *ent_by_rank(struct ctx *c, uint32_t rank) {
    /* rank-th entity in current rq order (assumes rq only, small scan) */
    struct pulse_iter it;
    uint32_t i = 0;
    for (struct pulse_entity *se = pulse_iter_begin(&c->rq, &it); se;
         se = pulse_iter_next(&it), i++)
        if (i == rank) return se;
    return NULL;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a, vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static void bench_cell(struct ctx *c, uint32_t n, const char *scenario) {
    assign_services(c, n, scenario);
    uint32_t batch = (n <= 64) ? 20000U : (n <= 256) ? 5000U : (n <= 1024) ? 2000U : 500U;
    if (n == 0) batch = 20000U;
    enum { TRIALS = 5 };

    /* Insertion-position distribution (untimed): rank of each insert
     * among currently queued entities, recorded before enqueue. */
    {
        populate(c, 0);
        struct pulse_rq rq;
        pulse_rq_init(&rq);
        rq.floor = 100000000ULL;
        uint32_t at_min = 0, at_max = 0, mid = 0;
        for (uint32_t i = 0; i < n; i++) {
            struct pulse_entity *se = &c->ents[i];
            pulse_entity_init(se, 0, 0);
            pulse_place_new(&rq, se);
            se->service = c->svc[i];
            /* Rank by intended service (c->svc): entity->service may have
             * been clamped to the running floor during earlier enqueues in
             * this populate pass, which would corrupt the distribution. */
            uint32_t rank = 0;
            for (uint32_t j = 0; j < i; j++) {
                if (c->svc[j] < c->svc[i] ||
                    (c->svc[j] == c->svc[i] && j < i))
                    rank++;
            }
            if (i == 0 || rank == 0) at_min++;
            else if (rank == i) at_max++;
            else mid++;
            pulse_enqueue_entity(&rq, se);
        }
        printf("{\"bench\":\"rqdist\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,"
               "\"at_min\":%u,\"at_max\":%u,\"mid\":%u}\n",
               backend_name(), scenario, n, at_min, at_max, mid);
        fflush(stdout);
    }

    for (int trial = 0; trial < TRIALS; trial++) {
        /* build: per-enqueue cost of populating from empty */
        {
            uint32_t reps = (n <= 64) ? 100U : (n <= 256) ? 20U : (n <= 1024) ? 5U : 2U;
            if (n == 0) reps = 1;
            uint64_t t0 = rdtsc_begin();
            for (uint32_t r = 0; r < reps; r++) populate(c, n);
            uint64_t t1 = rdtsc_end();
            if (n > 0) emit(scenario, n, "build_per_enq", trial, (t1 - t0) / ((uint64_t)reps * n));
        }
        populate(c, n);
        uint64_t t0, t1;

        t0 = rdtsc_begin();
        for (uint32_t i = 0; i < batch; i++) { struct pulse_entity *p = pulse_pick_next_entity(&c->rq); (void)p; }
        t1 = rdtsc_end();
        emit(scenario, n, "pick", trial, (t1 - t0) / batch);

        t0 = rdtsc_begin();
        for (uint32_t i = 0; i < batch; i++) { struct pulse_entity *p = pulse_peek_next_entity(&c->rq); (void)p; }
        t1 = rdtsc_end();
        emit(scenario, n, "peek", trial, (t1 - t0) / batch);

        /* Window pick: token on successor #2, budget full (Window on only;
         * with Window off this degenerates to the raw-min pick). */
        if (n >= 3) {
            struct pulse_entity *s2 = ent_by_rank(c, 2);
            if (s2) {
                s2->wake_token = true;
                s2->last_burst_us = 100;
                c->rq.wake_tokens = 1;
                c->rq.boost_budget_ns = PULSE_BOOST_CAP_NS;
            }
        }
        t0 = rdtsc_begin();
        for (uint32_t i = 0; i < batch; i++) { struct pulse_entity *p = pulse_pick_next_entity(&c->rq); (void)p; }
        t1 = rdtsc_end();
        emit(scenario, n, "pick_window", trial, (t1 - t0) / batch);
        /* (token state left set; subsequent ops are token-insensitive
         * except full_cycle's set_next boost accounting, identical for
         * every backend given the same trace.) */

        /* full dispatch cycle */
        t0 = rdtsc_begin();
        for (uint32_t i = 0; i < batch; i++) full_cycle(c);
        t1 = rdtsc_end();
        emit(scenario, n, "full_cycle", trial, (t1 - t0) / batch);

        if (n > 0) {
            struct pulse_entity *emin = ent_by_rank(c, 0);
            t0 = rdtsc_begin();
            for (uint32_t i = 0; i < batch; i++) {
                pulse_dequeue_entity(&c->rq, emin);
                pulse_enqueue_entity(&c->rq, emin);
            }
            t1 = rdtsc_end();
            emit(scenario, n, "enq_deq_min", trial, (t1 - t0) / batch);

            struct pulse_entity *emid = ent_by_rank(c, n / 2);
            t0 = rdtsc_begin();
            for (uint32_t i = 0; i < batch; i++) {
                pulse_dequeue_entity(&c->rq, emid);
                pulse_enqueue_entity(&c->rq, emid);
            }
            t1 = rdtsc_end();
            emit(scenario, n, "enq_deq_mid", trial, (t1 - t0) / batch);

            /* migration pair: rq -> rq2 -> rq on the median entity */
            pulse_dequeue_entity(&c->rq, emid);
            pulse_enqueue_entity(&c->rq, emid); /* normalize same-rq state */
            struct pulse_entity *mig = emid;
            t0 = rdtsc_begin();
            for (uint32_t i = 0; i < batch; i++) {
                pulse_migrate_queued(&c->rq, &c->rq2, mig);
                pulse_enqueue_entity(&c->rq2, mig);
                pulse_migrate_queued(&c->rq2, &c->rq, mig);
                pulse_enqueue_entity(&c->rq, mig);
            }
            t1 = rdtsc_end();
            emit(scenario, n, "migrate_pair", trial, (t1 - t0) / batch);

            /* ordered iteration, per entity */
            uint64_t sink = 0;
            t0 = rdtsc_begin();
            for (uint32_t i = 0; i < batch; i++) {
                struct pulse_iter it;
                for (struct pulse_entity *se = pulse_iter_begin(&c->rq, &it); se;
                     se = pulse_iter_next(&it))
                    sink += se->service;
            }
            t1 = rdtsc_end();
            emit(scenario, n, "iterate_per_ent", trial, (t1 - t0) / ((uint64_t)batch * n));
            (void)sink;

            /* drain: dequeue-all in pick order, per dequeue */
            uint32_t reps = (n <= 64) ? 200U : (n <= 256) ? 40U : (n <= 1024) ? 10U : 3U;
            uint64_t drain_cycles = 0;
            for (uint32_t r = 0; r < reps; r++) {
                populate(c, n); /* untimed rebuild */
                uint64_t d0 = rdtsc_begin();
                while (pulse_pick_next_entity(&c->rq)) {
                    struct pulse_entity *p = pulse_pick_next_entity(&c->rq);
                    pulse_dequeue_entity(&c->rq, p);
                }
                drain_cycles += rdtsc_end() - d0;
            }
            emit(scenario, n, "drain_per_deq", trial, drain_cycles / ((uint64_t)reps * n));

            if (!pulse_validate_rq(&c->rq) && n > 0) {
                /* rq was drained above; repopulate for the check line */
                populate(c, n);
                printf("{\"bench\":\"rqx_validate\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,\"valid\":%d}\n",
                       backend_name(), scenario, n, pulse_validate_rq(&c->rq) ? 1 : 0);
                fflush(stdout);
            }
        }
        populate(c, n);

        /* single-op full_cycle distribution (rdtscp included) */
        if (trial == 0 && n > 0) {
            enum { SAMPLES = 5000 };
            uint64_t *samples = malloc(SAMPLES * sizeof(uint64_t));
            for (int i = 0; i < SAMPLES; i++) {
                uint64_t a = rdtsc_begin();
                full_cycle(c);
                uint64_t b = rdtsc_end();
                samples[i] = b - a;
            }
            qsort(samples, SAMPLES, sizeof(uint64_t), cmp_u64);
            printf("{\"bench\":\"rqdist1\",\"backend\":\"%s\",\"scenario\":\"%s\",\"n\":%u,"
                   "\"op\":\"full_cycle_1op\",\"p50\":%" PRIu64 ",\"p95\":%" PRIu64
                   ",\"p99\":%" PRIu64 ",\"p999\":%" PRIu64 ",\"max\":%" PRIu64 "}\n",
                   backend_name(), scenario, n,
                   samples[SAMPLES / 2], samples[SAMPLES * 95 / 100],
                   samples[SAMPLES * 99 / 100], samples[SAMPLES * 999 / 1000],
                   samples[SAMPLES - 1]);
            fflush(stdout);
            free(samples);
            populate(c, n);
        }
    }
}

int main(void) {
    printf("{\"bench\":\"rqx_meta\",\"backend\":\"%s\",\"sizeof_pulse_entity\":%zu,"
           "\"sizeof_pulse_rq\":%zu,\"pulse_window\":%d,\"vane_front_cap\":%d}\n",
           backend_name(), sizeof(struct pulse_entity), sizeof(struct pulse_rq),
           PULSE_WINDOW_ENABLED,
#ifdef PULSE_RQ_BACKEND_VANE
           (int)PULSE_VANE_FRONT_CAP
#else
           -1
#endif
           );
    const uint32_t ns[] = {0, 1, 2, 4, 8, 12, 15, 16, 17, 24, 32, 48, 64,
                           128, 256, 512, 1024, 4096};
    const char *scenarios[] = {"spread8ms", "spread200ms", "inc", "dec",
                               "identical"};
    struct ctx c;
    c.ents = calloc(4096, sizeof(struct pulse_entity));
    c.svc = calloc(4096, sizeof(uint64_t));
    for (size_t s = 0; s < sizeof(scenarios) / sizeof(scenarios[0]); s++)
        for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]); i++)
            bench_cell(&c, ns[i], scenarios[s]);
    free(c.svc);
    free(c.ents);
    return 0;
}
