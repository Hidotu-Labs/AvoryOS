/*
 * Scattered-allocation / cold-cache PULSE runqueue microbenchmark.
 *
 * Complements pulse_rq_bench (contiguous heap entity array, warm) with:
 *   - scattered entities: each entity lives at a random slot in a large
 *     arena (contiguous mode uses the dense array) so front searches
 *     dereference entities that share no cache lines/pages with their
 *     neighbours, approximating kernel thread-object locality;
 *   - cold-cache mode: a 64 MiB buffer is touched between operations so
 *     rq metadata and entities are evicted from L1/L2 before timing.
 * Populate uses a floor-reset per enqueue so assigned services are
 * preserved exactly (no clamp-tie block), making min/mid ranks true.
 * Identical traces for every backend; output is JSONL like pulse_rq_bench.
 */
#include <ascension/sched/pulse.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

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

struct ctx {
    struct pulse_rq rq;
    struct pulse_entity **ents; /* per-index entity pointers (placement-dependent) */
    uint64_t now;
    uint64_t *svc;
    int scattered;
    int cold;
    unsigned char *flush_buf;
};

static void flush_caches(struct ctx *c) {
    if (!c->cold)
        return;
    /* Touch 64 MiB in 4 KiB strides: evicts L1/L2 (and much of L3). */
    for (size_t off = 0; off < 64u * 1024u * 1024u; off += 4096u)
        c->flush_buf[off] ^= (unsigned char)off;
}

static void populate(struct ctx *c, uint32_t n) {
    pulse_rq_init(&c->rq);
    for (uint32_t i = 0; i < n; i++) {
        struct pulse_entity *se = c->ents[i];
        pulse_entity_init(se, 0, 0);
        pulse_place_new(&c->rq, se);
        se->service = c->svc[i];
        c->rq.floor = 0; /* exact services: no clamp-tie block */
        pulse_enqueue_entity(&c->rq, se);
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
    struct pulse_iter it;
    uint32_t i = 0;
    for (struct pulse_entity *se = pulse_iter_begin(&c->rq, &it); se;
         se = pulse_iter_next(&it), i++)
        if (i == rank) return se;
    return NULL;
}

static void emit(struct ctx *c, const char *mode, uint32_t n, const char *op,
                 int trial, uint64_t cyc) {
    printf("{\"bench\":\"scat\",\"backend\":\"%s\",\"mode\":\"%s\",\"cache\":\"%s\","
           "\"n\":%u,\"op\":\"%s\",\"trial\":%d,\"cycles\":%" PRIu64 "}\n",
           backend_name(), mode, c->cold ? "cold" : "hot", n, op, trial, cyc);
    fflush(stdout);
}

static void bench_cell(struct ctx *c, uint32_t n, const char *mode) {
    /* Deterministic services (spread 8ms). */
    rng_state = 0x243f6a8885a308d3ULL ^ (uint64_t)n * 0x9e3779b97f4a7c15ULL;
    for (uint32_t i = 0; i < n; i++)
        c->svc[i] = 100000000ULL + (rng_next() % 8000000ULL);

    uint32_t batch = (n <= 64) ? 2000U : 500U;
    if (c->cold)
        batch = 200U;
    enum { TRIALS = 5 };
    for (int trial = 0; trial < TRIALS; trial++) {
        populate(c, n);
        if (!pulse_validate_rq(&c->rq)) {
            printf("{\"bench\":\"scat_validate\",\"backend\":\"%s\",\"n\":%u,\"valid\":0}\n",
                   backend_name(), n);
            fflush(stdout);
            return;
        }
        uint64_t t0, t1;
        if (c->cold) {
            /* Timed single cold full cycles. */
            uint64_t sum = 0;
            for (uint32_t i = 0; i < batch; i++) {
                flush_caches(c);
                uint64_t a = rdtsc_begin();
                full_cycle(c);
                uint64_t b = rdtsc_end();
                sum += (b - a);
            }
            emit(c, mode, n, "full_cycle_cold1op", trial, sum / batch);
        } else {
            t0 = rdtsc_begin();
            for (uint32_t i = 0; i < batch; i++) full_cycle(c);
            t1 = rdtsc_end();
            emit(c, mode, n, "full_cycle", trial, (t1 - t0) / batch);
        }

        if (n > 0) {
            struct pulse_entity *emin = ent_by_rank(c, 0);
            struct pulse_entity *emid = ent_by_rank(c, n / 2);
            if (c->cold) {
                uint64_t smin = 0, smid = 0;
                for (uint32_t i = 0; i < batch; i++) {
                    flush_caches(c);
                    uint64_t a = rdtsc_begin();
                    pulse_dequeue_entity(&c->rq, emin);
                    pulse_enqueue_entity(&c->rq, emin);
                    uint64_t b = rdtsc_end();
                    smin += (b - a);
                    flush_caches(c);
                    a = rdtsc_begin();
                    pulse_dequeue_entity(&c->rq, emid);
                    pulse_enqueue_entity(&c->rq, emid);
                    b = rdtsc_end();
                    smid += (b - a);
                }
                emit(c, mode, n, "enq_deq_min_cold1op", trial, smin / batch);
                emit(c, mode, n, "enq_deq_mid_cold1op", trial, smid / batch);
            } else {
                t0 = rdtsc_begin();
                for (uint32_t i = 0; i < batch; i++) {
                    pulse_dequeue_entity(&c->rq, emin);
                    pulse_enqueue_entity(&c->rq, emin);
                }
                t1 = rdtsc_end();
                emit(c, mode, n, "enq_deq_min", trial, (t1 - t0) / batch);
                t0 = rdtsc_begin();
                for (uint32_t i = 0; i < batch; i++) {
                    pulse_dequeue_entity(&c->rq, emid);
                    pulse_enqueue_entity(&c->rq, emid);
                }
                t1 = rdtsc_end();
                emit(c, mode, n, "enq_deq_mid", trial, (t1 - t0) / batch);
            }
            populate(c, n);
            t0 = rdtsc_begin();
            for (uint32_t i = 0; i < batch; i++) {
                struct pulse_entity *p = pulse_pick_next_entity(&c->rq);
                (void)p;
            }
            t1 = rdtsc_end();
            emit(c, mode, n, "pick", trial, (t1 - t0) / batch);
        }
        /* build, per enqueue */
        {
            uint32_t reps = (n <= 64) ? 50U : 5U;
            if (n == 0) reps = 1;
            uint64_t b0 = rdtsc_begin();
            for (uint32_t r = 0; r < reps; r++) populate(c, n);
            uint64_t b1 = rdtsc_end();
            if (n > 0)
                emit(c, mode, n, "build_per_enq", trial, (b1 - b0) / ((uint64_t)reps * n));
        }
    }
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "scattered"; /* scattered|contiguous */
    const char *cache = argc > 2 ? argv[2] : "hot";      /* hot|cold */
    enum { MAXN = 4096 };
    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.cold = strcmp(cache, "cold") == 0;
    c.scattered = strcmp(mode, "scattered") == 0;
    c.svc = calloc(MAXN, sizeof(uint64_t));
    c.ents = calloc(MAXN, sizeof(struct pulse_entity *));
    c.flush_buf = malloc(64u * 1024u * 1024u);
    if (!c.flush_buf) { fprintf(stderr, "flush alloc failed\n"); return 1; }

    if (c.scattered) {
        /* Random-slot placement in a 16x-N arena (dense index order is
         * shuffled, so neighbours in service order rarely share lines). */
        size_t arena_ents = (size_t)MAXN * 16u;
        char *arena = mmap(NULL, arena_ents * sizeof(struct pulse_entity),
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (arena == MAP_FAILED) { perror("mmap"); return 1; }
        rng_state = 0xabcdef1234567ULL;
        size_t used = 0;
        /* Fisher-Yates partial shuffle over slot ids is O(arena); use a
         * simple open-addressing random placement instead. */
        char *taken = calloc(arena_ents, 1);
        for (uint32_t i = 0; i < MAXN; i++) {
            size_t slot;
            do {
                slot = (size_t)(rng_next() % arena_ents);
            } while (taken[slot]);
            taken[slot] = 1;
            used++;
            c.ents[i] = (struct pulse_entity *)(arena + slot * sizeof(struct pulse_entity));
        }
        (void)used;
        free(taken);
    } else {
        struct pulse_entity *dense = calloc(MAXN, sizeof(struct pulse_entity));
        for (uint32_t i = 0; i < MAXN; i++)
            c.ents[i] = &dense[i];
    }

    printf("{\"bench\":\"scat_meta\",\"backend\":\"%s\",\"mode\":\"%s\",\"cache\":\"%s\","
           "\"sizeof_pulse_entity\":%zu,\"sizeof_pulse_rq\":%zu}\n",
           backend_name(), mode, cache,
           sizeof(struct pulse_entity), sizeof(struct pulse_rq));
    const uint32_t ns[] = {1, 2, 4, 8, 16, 17, 32, 64, 256, 1024};
    for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]); i++)
        bench_cell(&c, ns[i], mode);
    free(c.svc);
    free(c.ents);
    free(c.flush_buf);
    return 0;
}
