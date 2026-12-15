"""Phase 7 PULSE vs EEVFD guest benchmark suite (QEMU/KVM probe).

Boots the kernel named by AVORY_TEST_KERNEL (default kernel/bin-x86_64/kernel)
with the benchmark program as /bin/probe-init. Every measurement is emitted
as one `P7 {...}` JSON line on serial; the host driver
(scripts/phase7_run.py) copies serial.log per boot and
scripts/phase7_analyze.py aggregates trials across boots/configs.

The guest program performs its own warmup runs (discarded) and repeated
measured trials per benchmark. Nothing is benchmarked concurrently.
"""

import argparse
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from boot_probe import run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#ifndef FUTEX_WAIT_PRIVATE
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#endif
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static uint64_t thread_cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static void pin_cpu(int cpu) {
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}
static void sleep_ns(uint64_t ns) {
    struct timespec ts = { .tv_sec = (time_t)(ns / 1000000000ULL),
                           .tv_nsec = (long)(ns % 1000000000ULL) };
    nanosleep(&ts, NULL);
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a, vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}
static uint64_t pct_of(uint64_t *sorted, int n, double q) {
    int idx = (int)(q * (double)n);
    if (idx >= n) idx = n - 1;
    if (idx < 0) idx = 0;
    return sorted[idx];
}
static volatile uint64_t g_sink = 0;
static uint64_t bench_work(uint64_t seed, uint64_t iters) {
    uint64_t x = seed ^ 0x9e3779b97f4a7c15ULL;
    for (uint64_t i = 0; i < iters; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
    }
    return x;
}
#define EMIT(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

/* ---------- CPU-bound & SMP scaling ---------- */
struct work_arg { int cpu; uint64_t iters; uint64_t seed; uint64_t result; uint64_t wall_ns; };
static void *work_worker(void *arg) {
    struct work_arg *w = arg;
    if (w->cpu >= 0) pin_cpu(w->cpu);
    uint64_t t0 = now_ns();
    w->result = bench_work(w->seed, w->iters);
    w->wall_ns = now_ns() - t0;
    return NULL;
}
static void bench_cpu_bound(void) {
    pin_cpu(0);
    const uint64_t iters = 60000000ULL;
    g_sink += bench_work(1, 2000000ULL); /* warmup */
    for (int t = 0; t < 7; t++) {
        uint64_t t0 = now_ns();
        g_sink += bench_work(0x1000 + t, iters);
        uint64_t dt = now_ns() - t0;
        EMIT("P7 {\"bench\":\"cpu_bound\",\"trial\":%d,\"iters\":%llu,\"wall_ms\":%.3f,\"mops\":%.3f}\n",
             t, (unsigned long long)iters, dt / 1e6, (double)iters / (double)dt * 1e9 / 1e6);
    }
}
static void bench_smp_scale(int ncpus) {
    const uint64_t iters = 60000000ULL;
    int wlist[3] = {1, 2, 4};
    for (int wi = 0; wi < 3; wi++) {
        int nw = wlist[wi];
        if (nw > ncpus) continue;
        for (int t = -1; t < 5; t++) {
            pthread_t th[4]; struct work_arg args[4];
            uint64_t t0 = now_ns();
            for (int i = 0; i < nw; i++) {
                args[i] = (struct work_arg){ .cpu = i, .iters = iters, .seed = 0x2000 + t * 17 + i };
                if (pthread_create(&th[i], NULL, work_worker, &args[i]) != 0) { EMIT("P7FAIL smp_scale create\n"); return; }
            }
            for (int i = 0; i < nw; i++) { pthread_join(th[i], NULL); g_sink += args[i].result; }
            uint64_t dt = now_ns() - t0;
            if (t >= 0)
                EMIT("P7 {\"bench\":\"smp_scale\",\"workers\":%d,\"trial\":%d,\"wall_ms\":%.3f,\"mops_total\":%.3f}\n",
                     nw, t, dt / 1e6, (double)nw * (double)iters / (double)dt * 1000.0);
        }
    }
}
/* Compile-like parallel throughput: independent buffers hashed/transformed. */
static unsigned char comp_buf[4][65536];
struct comp_arg { int idx; uint64_t result; };
static void *comp_worker(void *arg) {
    struct comp_arg *c = arg;
    pin_cpu(c->idx % 4);
    uint64_t x = 0x243f6a8885a308d3ULL ^ (uint64_t)c->idx;
    for (int pass = 0; pass < 20000; pass++) {
        for (int i = 0; i < 65536; i += 64) {
            comp_buf[c->idx][i] = (unsigned char)(comp_buf[c->idx][i] ^ (x >> (i & 56)));
            x ^= (uint64_t)comp_buf[c->idx][i] + 0x9e3779b97f4a7c15ULL + (x << 6) + (x >> 2);
        }
    }
    c->result = x;
    return NULL;
}
static void bench_compile_like(int ncpus) {
    int nw = ncpus < 4 ? ncpus : 4;
    for (int t = -1; t < 5; t++) {
        pthread_t th[4]; struct comp_arg args[4];
        uint64_t t0 = now_ns();
        for (int i = 0; i < nw; i++) {
            args[i] = (struct comp_arg){ .idx = i };
            memset(comp_buf[i], i + 1, sizeof(comp_buf[i]));
            pthread_create(&th[i], NULL, comp_worker, &args[i]);
        }
        for (int i = 0; i < nw; i++) { pthread_join(th[i], NULL); g_sink += args[i].result; }
        if (t >= 0) EMIT("P7 {\"bench\":\"compile_like\",\"workers\":%d,\"trial\":%d,\"wall_ms\":%.3f}\n",
                         nw, t, (now_ns() - t0) / 1e6);
    }
}

/* ---------- pipe ping-pong ---------- */
struct pipe_arg { int rfd, wfd, rounds; int fail; };
static void *pipe_worker(void *arg) {
    struct pipe_arg *p = arg;
    pin_cpu(1);
    for (int i = 0; i < p->rounds; i++) {
        char c = 0;
        if (read(p->rfd, &c, 1) != 1) { p->fail = 1; return NULL; }
        c++;
        if (write(p->wfd, &c, 1) != 1) { p->fail = 1; return NULL; }
    }
    return NULL;
}
static int bench_pipe_pingpong(void) {
    pin_cpu(1);
    int req[2], rsp[2];
    if (pipe(req) || pipe(rsp)) return -1;
    for (int t = -1; t < 7; t++) {
        int rounds = (t < 0) ? 1000 : 20000;
        struct pipe_arg a = { .rfd = req[0], .wfd = rsp[1], .rounds = rounds };
        pthread_t th;
        if (pthread_create(&th, NULL, pipe_worker, &a) != 0) return -1;
        uint64_t t0 = now_ns();
        for (int i = 0; i < rounds; i++) {
            char c = (char)i;
            if (write(req[1], &c, 1) != 1) return -1;
            if (read(rsp[0], &c, 1) != 1) return -1;
        }
        uint64_t dt = now_ns() - t0;
        pthread_join(th, NULL);
        if (a.fail) return -1;
        if (t >= 0) EMIT("P7 {\"bench\":\"pipe_pingpong\",\"trial\":%d,\"rounds\":%d,\"wall_ms\":%.3f,\"rps\":%.1f,\"us_per_rtt\":%.3f}\n",
                         t, rounds, dt / 1e6, rounds * 1e9 / (double)dt, dt / (double)rounds / 1e3);
    }
    return 0;
}

/* ---------- futex ping-pong & wake latency ---------- */
static volatile int32_t futex_word = 0;
static int futex_wait_for(volatile int32_t *w, int32_t target) {
    for (int guard = 0; guard < 200; guard++) {
        int32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
        if (v == target) return 0;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000 };
        syscall(SYS_futex, (int32_t *)w, FUTEX_WAIT_PRIVATE, v, &ts);
    }
    return -1;
}
struct futex_arg { int rounds; int fail; };
static void *futex_worker(void *arg) {
    struct futex_arg *a = arg;
    pin_cpu(1);
    for (int i = 0; i < a->rounds; i++) {
        if (futex_wait_for(&futex_word, 1) != 0) { a->fail = 1; return NULL; }
        __atomic_store_n(&futex_word, 2, __ATOMIC_RELEASE);
        syscall(SYS_futex, (int32_t *)&futex_word, FUTEX_WAKE_PRIVATE, 1);
    }
    return NULL;
}
static int bench_futex_pingpong(void) {
    pin_cpu(1);
    for (int t = -1; t < 7; t++) {
        int rounds = (t < 0) ? 500 : 20000;
        __atomic_store_n(&futex_word, 0, __ATOMIC_RELEASE);
        struct futex_arg a = { .rounds = rounds };
        pthread_t th;
        if (pthread_create(&th, NULL, futex_worker, &a) != 0) return -1;
        uint64_t t0 = now_ns();
        for (int i = 0; i < rounds; i++) {
            __atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
            syscall(SYS_futex, (int32_t *)&futex_word, FUTEX_WAKE_PRIVATE, 1);
            if (futex_wait_for(&futex_word, 2) != 0) { a.fail = 1; break; }
        }
        uint64_t dt = now_ns() - t0;
        pthread_join(th, NULL);
        if (a.fail) return -1;
        if (t >= 0) EMIT("P7 {\"bench\":\"futex_pingpong\",\"trial\":%d,\"rounds\":%d,\"wall_ms\":%.3f,\"rps\":%.1f,\"us_per_rtt\":%.3f}\n",
                         t, rounds, dt / 1e6, rounds * 1e9 / (double)dt, dt / (double)rounds / 1e3);
    }
    return 0;
}
struct wake_arg { int rounds; uint64_t *samples; int fail; };
static void *wake_worker(void *arg) {
    struct wake_arg *a = arg;
    pin_cpu(2);
    for (int i = 0; i < a->rounds; i++) {
        if (futex_wait_for(&futex_word, 1) != 0) { a->fail = 1; return NULL; }
        uint64_t t1 = now_ns();
        int32_t t0lo; (void)t0lo;
        a->samples[i] = t1 - a->samples[i]; /* samples[i] preset to t0 by main via shared array below */
        __atomic_store_n(&futex_word, 2, __ATOMIC_RELEASE);
        syscall(SYS_futex, (int32_t *)&futex_word, FUTEX_WAKE_PRIVATE, 1);
    }
    return NULL;
}
/* Wake latency: main (same CPU pin) presets sample[i]=t0 before waking;
 * worker converts it in place to (t1-t0). Worker and main both pinned cpu2,
 * so the wake must schedule the worker on this CPU. */
static int bench_wake_latency(void) {
    pin_cpu(2);
    const int rounds = 1000;
    uint64_t *samples = malloc(sizeof(uint64_t) * rounds);
    if (!samples) return -1;
    for (int t = -1; t < 5; t++) {
        __atomic_store_n(&futex_word, 0, __ATOMIC_RELEASE);
        struct wake_arg a = { .rounds = (t < 0 ? 100 : rounds), .samples = samples };
        pthread_t th;
        if (pthread_create(&th, NULL, wake_worker, &a) != 0) return -1;
        for (int i = 0; i < a.rounds; i++) {
            samples[i] = now_ns(); /* t0 */
            __atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
            syscall(SYS_futex, (int32_t *)&futex_word, FUTEX_WAKE_PRIVATE, 1);
            if (futex_wait_for(&futex_word, 2) != 0) { a.fail = 1; break; }
        }
        pthread_join(th, NULL);
        if (a.fail) { free(samples); return -1; }
        if (t >= 0) {
            qsort(samples, rounds, sizeof(uint64_t), cmp_u64);
            EMIT("P7 {\"bench\":\"wake_latency_futex\",\"trial\":%d,\"n\":%d,\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f,\"p999_us\":%.3f,\"max_us\":%.3f}\n",
                 t, rounds, pct_of(samples, rounds, 0.50) / 1e3, pct_of(samples, rounds, 0.95) / 1e3,
                 pct_of(samples, rounds, 0.99) / 1e3, pct_of(samples, rounds, 0.999) / 1e3,
                 samples[rounds - 1] / 1e3);
        }
    }
    free(samples);
    return 0;
}

/* ---------- yield ping-pong (context-switch latency proxy) ---------- */
static volatile int yield_turn = 0;
struct yield_arg { int id; int rounds; int fail; };
static void *yield_worker(void *arg) {
    struct yield_arg *a = arg;
    pin_cpu(1);
    for (int i = 0; i < a->rounds; i++) {
        while (__atomic_load_n(&yield_turn, __ATOMIC_ACQUIRE) != a->id) sched_yield();
        g_sink += (uint64_t)i;
        __atomic_store_n(&yield_turn, 1 - a->id, __ATOMIC_RELEASE);
        sched_yield();
    }
    return NULL;
}
static int bench_yield_pingpong(void) {
    pin_cpu(1);
    for (int t = -1; t < 7; t++) {
        int rounds = (t < 0) ? 1000 : 20000;
        __atomic_store_n(&yield_turn, 1, __ATOMIC_RELEASE);
        struct yield_arg a = { .id = 0, .rounds = rounds };
        pthread_t th;
        if (pthread_create(&th, NULL, yield_worker, &a) != 0) return -1;
        uint64_t t0 = now_ns();
        for (int i = 0; i < rounds; i++) {
            while (__atomic_load_n(&yield_turn, __ATOMIC_ACQUIRE) != 1) sched_yield();
            __atomic_store_n(&yield_turn, 0, __ATOMIC_RELEASE);
            sched_yield();
        }
        uint64_t dt = now_ns() - t0;
        pthread_join(th, NULL);
        if (t >= 0) EMIT("P7 {\"bench\":\"yield_pingpong\",\"trial\":%d,\"rounds\":%d,\"wall_ms\":%.3f,\"us_per_pair\":%.3f,\"us_per_switch\":%.3f}\n",
                         t, rounds, dt / 1e6, dt / (double)rounds / 1e3, dt / (double)rounds / 2e3);
    }
    return 0;
}

/* ---------- scheduler throughput: create/join + fork/wait ---------- */
static void *noop_worker(void *arg) { (void)arg; return NULL; }
static void bench_create_join(void) {
    pin_cpu(0);
    for (int t = -1; t < 5; t++) {
        int n = (t < 0) ? 100 : 1000;
        uint64_t t0 = now_ns();
        for (int i = 0; i < n; i++) {
            pthread_t th;
            if (pthread_create(&th, NULL, noop_worker, NULL) != 0) { EMIT("P7FAIL create_join\n"); return; }
            pthread_join(th, NULL);
        }
        if (t >= 0) { uint64_t dt = now_ns() - t0; EMIT("P7 {\"bench\":\"create_join\",\"trial\":%d,\"n\":%d,\"wall_ms\":%.3f,\"creates_per_s\":%.1f}\n", t, n, dt / 1e6, n * 1e9 / (double)dt); }
    }
    for (int t = 0; t < 3; t++) {
        int n = 100;
        uint64_t t0 = now_ns();
        int ok = 0;
        for (int i = 0; i < n; i++) {
            pid_t p = fork();
            if (p == 0) _exit(0);
            if (p > 0) { int st; if (waitpid(p, &st, 0) == p) ok++; }
        }
        uint64_t dt = now_ns() - t0;
        EMIT("P7 {\"bench\":\"fork_wait\",\"trial\":%d,\"n\":%d,\"ok\":%d,\"wall_ms\":%.3f,\"forks_per_s\":%.1f}\n", t, n, ok, dt / 1e6, n * 1e9 / (double)dt);
    }
}

/* ---------- mixed interactive + CPU-bound ---------- */
static volatile int hog_stop = 0;
static void *hog_worker(void *arg) {
    int cpu = (int)(intptr_t)arg;
    pin_cpu(cpu);
    uint64_t x = 0x1234;
    while (!__atomic_load_n(&hog_stop, __ATOMIC_ACQUIRE)) { x ^= x << 13; x *= 0xff51afd7ed558ccdULL; }
    g_sink += x;
    return NULL;
}
struct mix_arg { int rfd, wfd, rounds; uint64_t *samples; int fail; int cpu; };
static void *mix_worker(void *arg) {
    struct mix_arg *a = arg;
    pin_cpu(a->cpu);
    for (int i = 0; i < a->rounds; i++) {
        char c = 0;
        if (read(a->rfd, &c, 1) != 1) { a->fail = 1; return NULL; }
        uint64_t t1 = now_ns();
        a->samples[i] = t1 - a->samples[i];
        if (write(a->wfd, &c, 1) != 1) { a->fail = 1; return NULL; }
    }
    return NULL;
}
static int bench_mixed(int ncpus) {
    if (ncpus < 2) return 0;
    int icpu = ncpus - 1;
    __atomic_store_n(&hog_stop, 0, __ATOMIC_RELEASE);
    pthread_t hogs[3]; int nhog = ncpus - 1; if (nhog > 3) nhog = 3;
    for (int i = 0; i < nhog; i++) pthread_create(&hogs[i], NULL, hog_worker, (void *)(intptr_t)i);
    /* one hog shares the interactive CPU */
    pthread_t hogm;
    pthread_create(&hogm, NULL, hog_worker, (void *)(intptr_t)icpu);
    int req[2], rsp[2];
    if (pipe(req) || pipe(rsp)) { __atomic_store_n(&hog_stop, 1, __ATOMIC_RELEASE); return -1; }
    const int rounds = 500;
    uint64_t *samples = malloc(sizeof(uint64_t) * rounds);
    pin_cpu(0);
    int rc = 0;
    for (int t = -1; t < 5 && rc == 0; t++) {
        int nr = (t < 0) ? 100 : rounds;
        struct mix_arg a = { .rfd = req[0], .wfd = rsp[1], .rounds = nr, .samples = samples, .cpu = icpu };
        pthread_t th;
        if (pthread_create(&th, NULL, mix_worker, &a) != 0) { rc = -1; break; }
        for (int i = 0; i < nr; i++) {
            samples[i] = now_ns();
            char c = 'x';
            if (write(req[1], &c, 1) != 1) { a.fail = 1; break; }
            if (read(rsp[0], &c, 1) != 1) { a.fail = 1; break; }
        }
        pthread_join(th, NULL);
        if (a.fail) { rc = -1; break; }
        if (t >= 0) {
            qsort(samples, rounds, sizeof(uint64_t), cmp_u64);
            EMIT("P7 {\"bench\":\"mixed_interactive\",\"trial\":%d,\"n\":%d,\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f,\"max_us\":%.3f}\n",
                 t, rounds, pct_of(samples, rounds, 0.50) / 1e3, pct_of(samples, rounds, 0.95) / 1e3,
                 pct_of(samples, rounds, 0.99) / 1e3, samples[rounds - 1] / 1e3);
        }
    }
    free(samples);
    __atomic_store_n(&hog_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < nhog; i++) pthread_join(hogs[i], NULL);
    pthread_join(hogm, NULL);
    return rc;
}

/* ---------- migration overhead ---------- */
static void bench_migration_self(int ncpus) {
    if (ncpus < 2) return;
    for (int t = 0; t < 3; t++) {
        const int cycles = 2000;
        uint64_t t0 = now_ns();
        for (int i = 0; i < cycles; i++) pin_cpu(i % ncpus);
        uint64_t dt = now_ns() - t0;
        EMIT("P7 {\"bench\":\"migration_self\",\"trial\":%d,\"cycles\":%d,\"wall_ms\":%.3f,\"us_per_setaffinity\":%.3f}\n",
             t, cycles, dt / 1e6, dt / (double)cycles / 1e3);
    }
    pin_cpu(0);
}
static volatile int mig_remote_stop = 0;
static volatile uint64_t mig_remote_changes = 0, mig_remote_iters = 0;
static void *mig_remote_worker(void *arg) {
    int ncpus = (int)(intptr_t)arg;
    int step = 0;
    uint64_t local = 0;
    int last = -1;
    while (!__atomic_load_n(&mig_remote_stop, __ATOMIC_ACQUIRE)) {
        pin_cpu(step % ncpus);
        step++;
        g_sink += bench_work(0xabc000ULL + step, 2000000ULL); /* ~4ms chunk */
        local++;
        int cur = sched_getcpu();
        if (last >= 0 && cur != last)
            __atomic_add_fetch(&mig_remote_changes, 1, __ATOMIC_RELAXED);
        last = cur;
    }
    __atomic_store_n(&mig_remote_iters, local, __ATOMIC_RELEASE);
    return NULL;
}
static void bench_migration_remote(int ncpus) {
    if (ncpus < 2) return;
    pin_cpu(0);
    for (int t = 0; t < 3; t++) {
        __atomic_store_n(&mig_remote_stop, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&mig_remote_changes, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mig_remote_iters, 0, __ATOMIC_RELAXED);
        pthread_t th;
        if (pthread_create(&th, NULL, mig_remote_worker, (void *)(intptr_t)ncpus) != 0) return;
        uint64_t t0 = now_ns();
        sleep_ns(600000000ULL);
        uint64_t dt = now_ns() - t0;
        __atomic_store_n(&mig_remote_stop, 1, __ATOMIC_RELEASE);
        pthread_join(th, NULL);
        EMIT("P7 {\"bench\":\"migration_remote\",\"trial\":%d,\"wall_ms\":%.3f,\"cpu_changes_observed\":%llu,\"worker_chunks\":%llu}\n",
             t, dt / 1e6, (unsigned long long)mig_remote_changes, (unsigned long long)mig_remote_iters);
    }
    pin_cpu(0);
}

/* ---------- runqueue contention: many threads, one CPU, yielding ---------- */
static volatile int rq_stop = 0;
static volatile uint64_t rq_ops = 0;
static void *rq_worker(void *arg) {
    (void)arg;
    pin_cpu(1);
    uint64_t local = 0;
    while (!__atomic_load_n(&rq_stop, __ATOMIC_ACQUIRE)) {
        local++;
        if ((local & 0xF) == 0) sched_yield();
    }
    __atomic_add_fetch(&rq_ops, local, __ATOMIC_RELAXED);
    return NULL;
}
static void bench_rq_contention(void) {
    for (int t = -1; t < 3; t++) {
        const int n = 16;
        __atomic_store_n(&rq_stop, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&rq_ops, 0, __ATOMIC_RELAXED);
        pthread_t th[16];
        for (int i = 0; i < n; i++) if (pthread_create(&th[i], NULL, rq_worker, NULL) != 0) { EMIT("P7FAIL rq_contention\n"); return; }
        sleep_ns(400000000ULL);
        __atomic_store_n(&rq_stop, 1, __ATOMIC_RELEASE);
        for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
        if (t >= 0) EMIT("P7 {\"bench\":\"rq_contention\",\"threads\":%d,\"trial\":%d,\"ops_400ms\":%llu,\"ops_per_s\":%.1f}\n",
                        n, t, (unsigned long long)rq_ops, rq_ops * 1e9 / 4e8);
    }
}

/* ---------- timer / idle ---------- */
static int read_lapic_timer_total(void) {
    static char buf[8192];
    int fd = open("/proc/interrupts", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    char *p = strstr(buf, "LAPIC timer");
    if (!p) return -1;
    /* numbers are on this line before the label; scan backwards is awkward,
     * instead find line start then sum integers on it */
    char *line = p;
    while (line > buf && line[-1] != '\n') line--;
    long long total = 0;
    char *q = line;
    while (q < p) {
        if (*q >= '0' && *q <= '9') { total += strtoll(q, &q, 10); }
        else q++;
    }
    /* first integer on line is none (label at end); vector numbers are on
     * separate format "%20llu" fields only, so total is timer count */
    return (int)total;
}
static void bench_timer_sleep(void) {
    pin_cpu(0);
    const int grp[2] = {1000000, 100000};
    const char *names[2] = {"sleep_1ms", "sleep_100us"};
    for (int g = 0; g < 2; g++) {
        for (int t = 0; t < 3; t++) {
            const int n = 1000;
            uint64_t t0 = now_ns();
            for (int i = 0; i < n; i++) sleep_ns((uint64_t)grp[g]);
            uint64_t dt = now_ns() - t0;
            EMIT("P7 {\"bench\":\"%s\",\"trial\":%d,\"n\":%d,\"avg_us\":%.3f,\"total_ms\":%.3f}\n",
                 names[g], t, n, dt / (double)n / 1e3, dt / 1e6);
        }
    }
}
static void bench_idle(void) {
    pin_cpu(0);
    for (int t = 0; t < 3; t++) {
        struct rusage ru0, ru1;
        getrusage(RUSAGE_SELF, &ru0);
        long long lap0 = read_lapic_timer_total();
        uint64_t t0 = now_ns();
        sleep_ns(2000000000ULL);
        uint64_t dt = now_ns() - t0;
        getrusage(RUSAGE_SELF, &ru1);
        long long lap1 = read_lapic_timer_total();
        double cpu_ms = ((ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) + (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec)) * 1e3
                      + ((ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) + (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec)) / 1e3;
        EMIT("P7 {\"bench\":\"idle\",\"trial\":%d,\"wall_ms\":%.3f,\"self_cpu_ms\":%.3f,\"lapic_timer_delta\":%lld,\"lapic_timer_per_s\":%.1f}\n",
             t, dt / 1e6, cpu_ms, (long long)(lap1 - lap0), (lap1 - lap0) * 1e9 / (double)dt);
    }
}

/* ---------- fairness (nice) + cgroup quota/weight ---------- */
struct fair_arg { int nice_val, cpu; volatile int *phase; volatile int ready; uint64_t cpu_open, cpu_close; };
static void *fair_worker(void *arg) {
    struct fair_arg *f = arg;
    pin_cpu(f->cpu);
    if (f->nice_val != 0) { errno = 0; if (nice(f->nice_val) == -1 && errno) { } }
    __atomic_store_n(&f->ready, 1, __ATOMIC_RELEASE);
    int seen = 0;
    for (;;) {
        int ph = __atomic_load_n(f->phase, __ATOMIC_ACQUIRE);
        if (ph != seen) {
            if (ph >= 2 && seen < 2) f->cpu_open = thread_cpu_ns();
            if (ph >= 3) { f->cpu_close = thread_cpu_ns(); break; }
            seen = ph;
        }
        for (int k = 0; k < 256; k++) __asm__ volatile("" ::: "memory");
    }
    return NULL;
}
static void bench_fairness_nice(int ncpus) {
    int cpu = ncpus - 1;
    for (int t = 0; t < 3; t++) {
        volatile int phase = 0;
        struct fair_arg a = { .nice_val = 0, .cpu = cpu, .phase = &phase };
        struct fair_arg b = { .nice_val = 10, .cpu = cpu, .phase = &phase };
        pthread_t ta, tb;
        if (pthread_create(&ta, NULL, fair_worker, &a) || pthread_create(&tb, NULL, fair_worker, &b)) { EMIT("P7FAIL fairness_nice\n"); return; }
        while (!a.ready || !b.ready) sched_yield();
        __atomic_store_n(&phase, 1, __ATOMIC_RELEASE);
        sleep_ns(300000000ULL);
        uint64_t t0 = now_ns();
        __atomic_store_n(&phase, 2, __ATOMIC_RELEASE);
        sleep_ns(1200000000ULL);
        __atomic_store_n(&phase, 3, __ATOMIC_RELEASE);
        uint64_t t1 = now_ns();
        pthread_join(ta, NULL); pthread_join(tb, NULL);
        uint64_t ra = a.cpu_close - a.cpu_open, rb = b.cpu_close - b.cpu_open;
        double ratio = rb ? (double)ra / (double)rb : 0;
        double ideal = 1024.0 / 110.0;
        EMIT("P7 {\"bench\":\"fairness_nice\",\"trial\":%d,\"nice0_ms\":%.3f,\"nice10_ms\":%.3f,\"ratio\":%.4f,\"ideal\":%.4f,\"err_pct\":%.3f,\"util\":%.4f}\n",
             t, ra / 1e6, rb / 1e6, ratio, ideal, (ratio - ideal) / ideal * 100.0,
             (double)(ra + rb) / (double)(t1 - t0));
    }
}
static int write_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = (write(fd, val, strlen(val)) == (ssize_t)strlen(val)) ? 0 : -1;
    close(fd);
    return rc;
}
static void bench_cgroup_quota(void) {
    mkdir("/sys", 0755); mkdir("/sys/fs", 0755); mkdir("/sys/fs/cgroup", 0755);
    if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0 && errno != EBUSY) { EMIT("P7FAIL cgroup_quota mount errno=%d\n", errno); return; }
    const char *cg = "/sys/fs/cgroup/p7quota";
    mkdir(cg, 0755);
    if (write_file("/sys/fs/cgroup/p7quota/cpu.max", "20000 100000\n") != 0) { EMIT("P7FAIL cgroup_quota cpu.max\n"); return; }
    for (int t = 0; t < 2; t++) {
        int cpfd[2];
        if (pipe(cpfd)) return;
        pid_t pid = fork();
        if (pid == 0) {
            pin_cpu(0);
            if (write_file("/sys/fs/cgroup/p7quota/cgroup.procs", "0\n") != 0) _exit(2);
            char c = 0;
            if (read(cpfd[0], &c, 1) != 1) _exit(3);
            uint64_t t0 = now_ns(); uint64_t it = 0;
            while (now_ns() - t0 < 1000000000ULL) {
                for (int k = 0; k < 256; k++) __asm__ volatile("" ::: "memory");
                if ((++it & 0x7FFF) == 0) sched_yield();
            }
            _exit(0);
        }
        sleep_ns(15000000ULL);
        if (write(cpfd[1], "x", 1) != 1) { EMIT("P7FAIL cgroup_quota pipe\n"); return; }
        close(cpfd[0]); close(cpfd[1]);
        int st = 0;
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { EMIT("P7FAIL cgroup_quota child st=%d\n", st); return; }
        static char statbuf[1024];
        int fd = open("/sys/fs/cgroup/p7quota/cpu.stat", O_RDONLY);
        if (fd < 0) return;
        ssize_t n = read(fd, statbuf, sizeof(statbuf) - 1); close(fd);
        if (n <= 0) return;
        statbuf[n] = '\0';
        long long nr = -1, usage = -1;
        const char *p;
        if ((p = strstr(statbuf, "nr_throttled "))) nr = atoll(p + strlen("nr_throttled "));
        if ((p = strstr(statbuf, "usage_usec "))) usage = atoll(p + strlen("usage_usec "));
        /* Expected over ~1s at 20ms/100ms: ~200ms minus first-period ramp.
         * Report raw; analyzer computes error vs usage at last trial minus
         * cumulative baseline is not tracked, so also emit raw fields. */
        EMIT("P7 {\"bench\":\"cgroup_quota\",\"trial\":%d,\"quota_us\":20000,\"period_us\":100000,\"nr_throttled_cum\":%lld,\"usage_usec_cum\":%lld}\n", t, nr, usage);
    }
}
static void *cg_weight_child(void *arg) { (void)arg; return NULL; }
static void bench_cgroup_weight(void) {
    /* two leaf cgroups weights 100 vs 400, both nice 0, pinned cpu0 */
    const char *names[2] = {"p7w100", "p7w400"};
    const char *weights[2] = {"100\n", "400\n"};
    for (int i = 0; i < 2; i++) {
        char cg[96], path[160];
        snprintf(cg, sizeof(cg), "/sys/fs/cgroup/%s", names[i]);
        mkdir(cg, 0755);
        snprintf(path, sizeof(path), "%s/cpu.weight", cg);
        if (write_file(path, weights[i]) != 0) { EMIT("P7FAIL cgroup_weight write %s errno=%d\n", path, errno); return; }
    }
    (void)cg_weight_child;
    for (int t = 0; t < 3; t++) {
        int resp[2][2];
        pid_t kids[2];
        int ok = 1;
        for (int i = 0; i < 2; i++) {
            if (pipe(resp[i])) { ok = 0; break; }
            kids[i] = fork();
            if (kids[i] == 0) {
                pin_cpu(0);
                char cgpath[160];
                snprintf(cgpath, sizeof(cgpath), "/sys/fs/cgroup/%s/cgroup.procs", names[i]);
                if (write_file(cgpath, "0\n") != 0) _exit(2);
                /* warmup 300ms, then record cpu for 1.2s window. Pure spin:
                 * sched_yield() here would invoke the yield-peer bypass on
                 * every yield and distort the weight ratio (see report). */
                uint64_t t0 = now_ns(); uint64_t it = 0;
                while (now_ns() - t0 < 300000000ULL) { for (int k = 0; k < 256; k++) __asm__ volatile("" ::: "memory"); it++; }
                uint64_t c0 = thread_cpu_ns();
                t0 = now_ns();
                while (now_ns() - t0 < 1200000000ULL) { for (int k = 0; k < 256; k++) __asm__ volatile("" ::: "memory"); it++; }
                uint64_t dcpu = thread_cpu_ns() - c0;
                /* diagnostic readbacks: own cgroup line + cpu.weight value */
                char cgline[128] = "?"; char wline[32] = "?";
                int cfd = open("/proc/self/cgroup", O_RDONLY);
                if (cfd >= 0) { ssize_t rn = read(cfd, cgline, sizeof(cgline) - 1); if (rn > 0) { cgline[rn] = 0; char *nl2 = strchr(cgline, '\n'); if (nl2) { /* keep v2 line (line 2) */ char *l2 = nl2 + 1; memmove(cgline, l2, strlen(l2) + 1); } } close(cfd); }
                char wpath[160];
                snprintf(wpath, sizeof(wpath), "/sys/fs/cgroup/%s/cpu.weight", names[i]);
                int wfd2 = open(wpath, O_RDONLY);
                if (wfd2 >= 0) { ssize_t rn = read(wfd2, wline, sizeof(wline) - 1); if (rn > 0) { wline[rn] = 0; char *nl2 = strchr(wline, '\n'); if (nl2) *nl2 = 0; } close(wfd2); }
                char out[256]; int len = snprintf(out, sizeof(out), "%llu %d %s %s\n", (unsigned long long)dcpu, (int)getpid(), cgline, wline);
                (void)!write(resp[i][1], out, len);
                _exit(0);
            }
            if (kids[i] < 0) ok = 0;
        }
        if (!ok) { EMIT("P7FAIL cgroup_weight fork\n"); return; }
        /* mid-window sched_debug snapshot: capture entity WEIGHT columns */
        sleep_ns(800000000ULL);
        {
            static char sdb[32768];
            int sdfd = open("/proc/sched_debug", O_RDONLY);
            if (sdfd >= 0) {
                ssize_t len2 = 0, rn2;
                while (len2 < (ssize_t)sizeof(sdb) - 1 && (rn2 = read(sdfd, sdb + len2, sizeof(sdb) - 1 - (size_t)len2)) > 0) len2 += rn2;
                close(sdfd);
                if (len2 > 0) {
                    sdb[len2] = '\0';
                    for (int i = 0; i < 2; i++) {
                        char needle[32];
                        snprintf(needle, sizeof(needle), "  %d ", (int)kids[i]);
                        char *hit = strstr(sdb, needle);
                        if (hit) {
                            char *eol = strchr(hit, '\n');
                            if (eol) *eol = '\0';
                            EMIT("P7 {\"bench\":\"cgroup_weight_sched\",\"trial\":%d,\"child\":%d,\"pid\":%d,\"line\":\"%s\"}\n", t, i, (int)kids[i], hit);
                        } else {
                            EMIT("P7 {\"bench\":\"cgroup_weight_sched\",\"trial\":%d,\"child\":%d,\"pid\":%d,\"line\":\"NOT_FOUND\"}\n", t, i, (int)kids[i]);
                        }
                    }
                }
            }
        }
        uint64_t cpu[2] = {0, 0};
        for (int i = 0; i < 2; i++) {
            int st = 0; waitpid(kids[i], &st, 0);
            char buf[256]; ssize_t n = read(resp[i][0], buf, sizeof(buf) - 1);
            close(resp[i][0]); close(resp[i][1]);
            if (n > 0) { buf[n] = '\0'; cpu[i] = strtoull(buf, NULL, 10); buf[strcspn(buf, "\n")] = 0;
                EMIT("P7 {\"bench\":\"cgroup_weight_diag\",\"trial\":%d,\"child\":%d,\"group\":\"%s\",\"report\":\"%s\"}\n", t, i, names[i], buf); }
        }
        double ratio = cpu[0] ? (double)cpu[1] / (double)cpu[0] : 0; /* w400/w100 ideal 4 */
        EMIT("P7 {\"bench\":\"cgroup_weight\",\"trial\":%d,\"w100_cpu_ms\":%.3f,\"w400_cpu_ms\":%.3f,\"ratio_w400_w100\":%.4f,\"ideal\":4.0,\"err_pct\":%.3f}\n",
             t, cpu[0] / 1e6, cpu[1] / 1e6, ratio, (ratio - 4.0) / 4.0 * 100.0);
    }
}

/* ---------- correctness gate: concurrent exit + migration stress ---------- */
struct stress_arg { uint64_t state; int iters; int fail; };
static void *stress_worker(void *arg) {
    struct stress_arg *a = arg;
    uint64_t s = a->state;
    for (int i = 0; i < a->iters; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        pin_cpu((int)(s % 4));
        volatile uint64_t x = s;
        for (int k = 0; k < 2000; k++) x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        g_sink += x;
        if ((i & 7) == 0) sleep_ns(100000ULL);
        if ((i & 15) == 0) sched_yield();
    }
    a->state = s;
    return NULL;
}
static int check_sched_debug(uint64_t *floors, int maxcpu, int *bad_out) {
    static char sd[32768];
    int fd = open("/proc/sched_debug", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t len = 0, n;
    while (len < (ssize_t)sizeof(sd) - 1 && (n = read(fd, sd + len, sizeof(sd) - 1 - (size_t)len)) > 0) len += n;
    close(fd);
    if (len <= 0) return -1;
    sd[len] = '\0';
    int cpus = 0, bad = 0;
    for (const char *p = sd; (p = strstr(p, "CPU#")) != NULL; p += 4) {
        int id = atoi(p + 4);
        const char *v = strstr(p, "vtime=");
        if (v && id < maxcpu) floors[id] = strtoull(v + 6, NULL, 10);
        const char *r = strstr(p, "rq_valid=");
        cpus++;
        if (r && r[9] != '1') bad++;
    }
    *bad_out = bad;
    return cpus;
}
static int bench_stress_exit_migrate(int ncpus) {
    enum { ROUNDS = 60, NTH = 8 };
    uint64_t floors0[16] = {0}, floors1[16] = {0};
    int bad = -1;
    int c0 = check_sched_debug(floors0, 16, &bad);
    if (c0 <= 0 || bad != 0) { EMIT("P7FAIL stress precheck cpus=%d bad=%d\n", c0, bad); return -1; }
    pin_cpu(0);
    for (int round = 0; round < ROUNDS; round++) {
        pthread_t th[NTH]; struct stress_arg args[NTH];
        int created = 0;
        for (int i = 0; i < NTH; i++) {
            args[i].state = 0x2545F4914F6CDD1DULL ^ (uint64_t)(round * 131 + i * 17 + 1);
            args[i].iters = 6 + (int)(args[i].state % 20);
            args[i].fail = 0;
            if (pthread_create(&th[i], NULL, stress_worker, &args[i]) != 0) break;
            created++;
        }
        for (int i = 0; i < created; i++) pthread_join(th[i], NULL);
        if (created != NTH) { EMIT("P7FAIL stress create round=%d created=%d\n", round, created); return -1; }
    }
    int bad1 = -1;
    int c1 = check_sched_debug(floors1, 16, &bad1);
    int floor_mono = 1;
    for (int i = 0; i < ncpus && i < 16; i++) if (floors1[i] < floors0[i]) floor_mono = 0;
    EMIT("P7 {\"bench\":\"stress_exit_migrate\",\"rounds\":%d,\"threads_per_round\":%d,\"cpus\":%d,\"rq_invalid_pre\":%d,\"rq_invalid_post\":%d,\"floor_monotonic\":%d}\n",
         ROUNDS, NTH, c1, bad, bad1, floor_mono);
    return (bad1 == 0 && floor_mono) ? 0 : -1;
}

/* ---------- main ---------- */
static void emit_policy(void) {
    char buf[512];
    int fd = open("/proc/sched_debug", O_RDONLY);
    if (fd < 0) { EMIT("P7FAIL no sched_debug\n"); return; }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    EMIT("P7 {\"bench\":\"meta\",\"policy_line\":\"%s\"}\n", buf);
}
static const char *g_fail_tracking = "";
int main(void) {
    mkdir("/proc", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY) { EMIT("P7FAIL mount proc errno=%d\n", errno); return 1; }
    long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus < 1) ncpus = 1;
    int cpu_arg = ncpus > 4 ? 4 : (int)ncpus;
    emit_policy();
    EMIT("P7 {\"bench\":\"start\",\"ncpus\":%ld}\n", ncpus);
    int core_fail = 0;
    bench_cpu_bound();
    if (bench_pipe_pingpong() != 0) { EMIT("P7FAIL pipe_pingpong\n"); core_fail = 1; }
    if (bench_futex_pingpong() != 0) { EMIT("P7FAIL futex_pingpong\n"); }
    bench_yield_pingpong();
    if (bench_wake_latency() != 0) { EMIT("P7FAIL wake_latency_futex\n"); core_fail = 1; }
    bench_smp_scale(cpu_arg);
    bench_compile_like((int)ncpus);
    if (bench_mixed((int)ncpus) != 0) { EMIT("P7FAIL mixed_interactive\n"); }
    bench_create_join();
    bench_migration_self((int)ncpus);
    bench_migration_remote((int)ncpus);
    bench_rq_contention();
    bench_timer_sleep();
    bench_idle();
    bench_fairness_nice((int)ncpus);
    bench_cgroup_quota();
    bench_cgroup_weight();
    if (bench_stress_exit_migrate((int)ncpus) != 0) { EMIT("P7FAIL stress_exit_migrate\n"); core_fail = 1; }
    /* final rq validity snapshot */
    {
        uint64_t fl[16] = {0}; int bad = -1;
        int c = check_sched_debug(fl, 16, &bad);
        EMIT("P7 {\"bench\":\"final_rq\",\"cpus\":%d,\"rq_invalid\":%d,\"sink\":%llu}\n", c, bad, (unsigned long long)g_sink);
    }
    EMIT("P7 {\"bench\":\"done\",\"core_fail\":%d}\n", core_fail);
    if (!core_fail) puts("P7BENCH PASS");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    (void)g_fail_tracking;
    return core_fail ? 1 : 0;
}
"""
# reboot() needs sys/reboot.h in guest; ensured by include below via patch-up
INIT = INIT.replace("#include <sys/mount.h>", "#include <sys/mount.h>\n#include <sys/stat.h>\n#include <sys/reboot.h>")


def run_case(label, cpus, attempt, keep_dir):
    name = f"p7bench-{label}-{cpus}cpu"
    try:
        out = run_probe(name, INIT, "P7BENCH PASS", cpus=cpus, accel="kvm", timeout=300)
    finally:
        out_dir = Path(__file__).resolve().parents[2] / "build" / name
        serial = out_dir / "serial.log"
        if keep_dir is not None and serial.exists():
            keep_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(serial, keep_dir / f"{label}-{cpus}cpu-{attempt:03d}.log")
    if serial.exists():
        text = serial.read_text(errors="replace")
        for bad in ("PANIC", "DEADLOCK", "triple fault", "Oops"):
            if bad in text:
                raise RuntimeError(f"Found {bad!r} in {serial}")
    print(f"=== p7bench {label} {cpus}cpu attempt={attempt} printed PASS ===")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--attempt", type=int, default=0)
    ap.add_argument("--keep", default=None)
    args = ap.parse_args()
    keep = Path(args.keep) if args.keep else None
    run_case(args.label, args.cpus, args.attempt, keep)
