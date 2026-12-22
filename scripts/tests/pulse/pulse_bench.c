#include <ascension/sched/pulse.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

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

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static uint64_t rng = 0x123456789abcdef0ULL;
static inline uint64_t next_u64(void) {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return rng;
}

static void bench_n(uint32_t n) {
    enum { ITERS = 2000 };
    uint64_t *enq_s = malloc(ITERS * sizeof(uint64_t));
    uint64_t *pick_s = malloc(ITERS * sizeof(uint64_t));
    uint64_t *deq_s = malloc(ITERS * sizeof(uint64_t));
    uint64_t *cyc_s = malloc(ITERS * sizeof(uint64_t));

    struct pulse_rq rq;
    pulse_rq_init(&rq);

    struct pulse_entity *ents = calloc(n, sizeof(struct pulse_entity));
    for (uint32_t i = 0; i < n; i++) {
        pulse_entity_init(&ents[i], 0, 0);
        pulse_place_new(&rq, &ents[i]);
        /* Spread across a realistic 8ms window (within 64-bucket range) */
        ents[i].service = (next_u64() % 8000000ULL);
        pulse_enqueue_entity(&rq, &ents[i]);
    }

    uint64_t now_ns = 100000000ULL;
    /* Warmup */
    for (uint32_t w = 0; w < 200; w++) {
        struct pulse_entity *p = pulse_pick_next_entity(&rq);
        pulse_set_next_entity(&rq, p, now_ns);
        now_ns += 250000ULL;
        pulse_update_curr(&rq, now_ns);
        pulse_put_prev_entity(&rq, p);
        pulse_prepare_requeue(&rq, p, false);
        pulse_enqueue_entity(&rq, p);
    }

    for (uint32_t it = 0; it < ITERS; it++) {
        uint64_t t0, t1, t2, t3, t4;
        t0 = rdtsc_begin();
        struct pulse_entity *p = pulse_pick_next_entity(&rq);
        t1 = rdtsc_end();

        t2 = rdtsc_begin();
        pulse_dequeue_entity(&rq, p);
        t3 = rdtsc_end();

        p->service += 250000ULL;
        t4 = rdtsc_begin();
        pulse_enqueue_entity(&rq, p);
        uint64_t t5 = rdtsc_end();

        pick_s[it] = (t1 > t0) ? (t1 - t0) : 0;
        deq_s[it] = (t3 > t2) ? (t3 - t2) : 0;
        enq_s[it] = (t5 > t4) ? (t5 - t4) : 0;

        /* Full dispatch+account+requeue cycle */
        uint64_t c0 = rdtsc_begin();
        struct pulse_entity *c = pulse_pick_next_entity(&rq);
        pulse_set_next_entity(&rq, c, now_ns);
        now_ns += 250000ULL;
        pulse_update_curr(&rq, now_ns);
        pulse_put_prev_entity(&rq, c);
        pulse_prepare_requeue(&rq, c, false);
        pulse_enqueue_entity(&rq, c);
        uint64_t c1 = rdtsc_end();
        cyc_s[it] = (c1 > c0) ? (c1 - c0) : 0;
    }

    qsort(enq_s, ITERS, sizeof(uint64_t), cmp_u64);
    qsort(pick_s, ITERS, sizeof(uint64_t), cmp_u64);
    qsort(deq_s, ITERS, sizeof(uint64_t), cmp_u64);
    qsort(cyc_s, ITERS, sizeof(uint64_t), cmp_u64);

    size_t p50 = ITERS / 2;
    size_t p99 = (ITERS * 99) / 100;
    printf("N=%-4u | enq %4" PRIu64 "/%4" PRIu64 " | deq %4" PRIu64 "/%4" PRIu64
           " | pick %4" PRIu64 "/%4" PRIu64 " | full %4" PRIu64 "/%4" PRIu64 "\n",
           n, enq_s[p50], enq_s[p99], deq_s[p50], deq_s[p99],
           pick_s[p50], pick_s[p99], cyc_s[p50], cyc_s[p99]);

    free(ents);
    free(enq_s);
    free(pick_s);
    free(deq_s);
    free(cyc_s);
}

int main(void) {
#ifdef PULSE_RQ_BACKEND_BUCKET
    const char *name = "bucket";
#elif defined(PULSE_RQ_BACKEND_VANE)
    const char *name = "vane";
#else
    const char *name = "rbtree";
#endif
    printf("=== PULSE RQ Microbench (%s) ===\n", name);
    printf("sizeof(pulse_entity)=%zu B (%zu cache lines), sizeof(pulse_rq)=%zu B (%zu cache lines)\n",
           sizeof(struct pulse_entity), (sizeof(struct pulse_entity) + 63) / 64,
           sizeof(struct pulse_rq), (sizeof(struct pulse_rq) + 63) / 64);
    printf("N    | enq p50/p99 | deq p50/p99 | pick p50/p99 | full p50/p99 (cycles)\n");

    const uint32_t ns[] = { 1, 2, 4, 8, 16, 64, 256, 1024 };
    for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]); i++)
        bench_n(ns[i]);
    return 0;
}
