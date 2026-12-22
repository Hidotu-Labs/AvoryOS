/*
 * SMP contention bench for PULSE runqueues (host harness).
 *
 * All threads dispatch full cycles on ONE shared rq under a spinlock
 * (the kernel's per-rq lock model): each locked section is
 * pick -> set_next -> update_curr -> put_prev -> prepare -> enqueue,
 * so throughput measures lock-hold time under contention plus
 * cache-line bouncing on the rq.  Reports aggregate cycles/op at
 * 1..16 threads against a fixed wall-clock budget per config.
 * (Curr is shared across threads here by construction; the lock
 * makes every cycle atomic, so rq invariants hold -- validated at
 * the end of each config.)
 */
#define _GNU_SOURCE 1
#include <ascension/sched/pulse.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

uint64_t host_mock_now_ns = 1000000ULL;
uint64_t lapic_timer_get_ns(void) { return host_mock_now_ns; }

static struct pulse_rq rq;
static struct pulse_entity *ents;
static atomic_flag lock = ATOMIC_FLAG_INIT;
static atomic_ullong total_ops;
static atomic_int stop_flag;
static uint64_t tsc_hz;

static inline uint64_t rdtsc_now(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtscp" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static void spin_lock(void) {
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {
        __builtin_ia32_pause();
    }
}
static void spin_unlock(void) {
    atomic_flag_clear_explicit(&lock, memory_order_release);
}

static uint64_t rng_state = 0x243f6a8885a308d3ULL;
static uint64_t rng_next(void) {
    rng_state ^= rng_state >> 12; rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 0x2545F4914F6CDD1DULL;
}

static void *worker(void *arg) {
    (void)arg;
    uint64_t my_ops = 0;
    uint64_t now = 200000000ULL;
    while (!atomic_load_explicit(&stop_flag, memory_order_relaxed)) {
        spin_lock();
        struct pulse_entity *p = pulse_pick_next_entity(&rq);
        if (p) {
            pulse_set_next_entity(&rq, p, now);
            now += 250000ULL;
            host_mock_now_ns = now;
            pulse_update_curr(&rq, now);
            pulse_put_prev_entity(&rq, p);
            pulse_prepare_requeue(&rq, p, false);
            pulse_enqueue_entity(&rq, p);
            my_ops++;
        }
        spin_unlock();
    }
    atomic_fetch_add_explicit(&total_ops, my_ops, memory_order_relaxed);
    return NULL;
}

static double calibrate_tsc(void) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t t0 = rdtsc_now();
    volatile uint64_t sink = 0;
    for (int i = 0; i < 20000000; i++) sink += (uint64_t)i;
    (void)sink;
    uint64_t t1 = rdtsc_now();
    clock_gettime(CLOCK_MONOTONIC, &b);
    double sec = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
    return (double)(t1 - t0) / sec;
}

int main(int argc, char **argv) {
    uint32_t n = argc > 1 ? (uint32_t)atoi(argv[1]) : 64U;
    double secs = argc > 2 ? atof(argv[2]) : 2.0;
    tsc_hz = calibrate_tsc();
    ents = calloc(n, sizeof(*ents));
    uint64_t *svc = calloc(n, sizeof(uint64_t));
    for (uint32_t i = 0; i < n; i++) svc[i] = 100000000ULL + (rng_next() % 8000000ULL);

    const char *backend =
#ifdef PULSE_RQ_BACKEND_BUCKET
        "bucket"
#elif defined(PULSE_RQ_BACKEND_VANE)
        "vane"
#else
        "rbtree"
#endif
        ;
    printf("{\"bench\":\"smp_meta\",\"backend\":\"%s\",\"sizeof_pulse_rq\":%zu,"
           "\"sizeof_pulse_entity\":%zu,\"n\":%u}\n",
           backend, sizeof(struct pulse_rq), sizeof(struct pulse_entity), n);
    for (int threads = 1; threads <= 16; threads = threads == 1 ? 2 : threads * 2) {
        pulse_rq_init(&rq);
        rq.floor = 100000000ULL;
        for (uint32_t i = 0; i < n; i++) {
            pulse_entity_init(&ents[i], 0, 0);
            pulse_place_new(&rq, &ents[i]);
            ents[i].service = svc[i];
            pulse_enqueue_entity(&rq, &ents[i]);
        }
        atomic_store(&total_ops, 0);
        atomic_store(&stop_flag, 0);
        atomic_flag_clear(&lock);
        pthread_t *th = calloc(threads, sizeof(pthread_t));
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        uint64_t c0 = rdtsc_now();
        /* pin workers round-robin */
        for (int i = 0; i < threads; i++) {
            pthread_create(&th[i], NULL, worker, NULL);
            cpu_set_t set; CPU_ZERO(&set); CPU_SET(i % 12, &set);
            pthread_setaffinity_np(th[i], sizeof(set), &set);
        }
        struct timespec dur = { (time_t)secs, 0 };
        nanosleep(&dur, NULL);
        atomic_store(&stop_flag, 1);
        for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
        uint64_t c1 = rdtsc_now();
        clock_gettime(CLOCK_MONOTONIC, &b);
        double el = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
        uint64_t ops = atomic_load(&total_ops);
        printf("{\"bench\":\"smp\",\"backend\":\"%s\",\"n\":%u,\"threads\":%d,"
               "\"ops\":%llu,\"sec\":%.3f,\"ops_per_sec\":%.0f,"
               "\"cycles_per_op\":%.1f,\"valid\":%d}\n",
               backend, n, threads, (unsigned long long)ops, el,
               el > 0 ? ops / el : 0, ops ? (double)(c1 - c0) / (double)ops : 0,
               pulse_validate_rq(&rq) ? 1 : 0);
        fflush(stdout);
        free(th);
    }
    free(svc); free(ents);
    return 0;
}
