"""Phase 8F/8G focused probe.

8F: futex wake-to-run latency measured with TSC (calibrated in-guest)
    instead of CLOCK_MONOTONIC (whose ~0.34us quantization floor limited
    Phase 7), plus pthread create/join throughput. Paired across kernels.
8G: nanosleep(1ms) per-sleep latency distribution + a busy TSC polling
    loop recording max gap between successive reads (host vCPU steal /
    timer delivery gaps show up there; sleep-path-only overshoot does not).

Usage: AVORY_TEST_KERNEL=<k> python3 scripts/tests/test_pulse8_futex_timer_boot.py --label <l>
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
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef FUTEX_WAIT_PRIVATE
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#endif

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static void pin_cpu(int cpu) {
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}
static void emitf(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = sizeof(buf) - 1;
    ssize_t off = 0;
    while (off < n) { ssize_t w = write(1, buf + off, (size_t)(n - off)); if (w <= 0) break; off += w; }
}
static inline uint64_t rdtsc_now(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static double tsc_hz = 0;
static double calibrate_tsc(void) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t t0 = rdtsc_now();
    volatile uint64_t sink = 0;
    for (int i = 0; i < 30000000; i++) sink += (uint64_t)i;
    (void)sink;
    uint64_t t1 = rdtsc_now();
    clock_gettime(CLOCK_MONOTONIC, &b);
    double sec = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
    tsc_hz = (double)(t1 - t0) / sec;
    return tsc_hz;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a, vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}
static uint64_t pct_of(uint64_t *s, int n, double q) {
    int idx = (int)(q * (double)n);
    if (idx >= n) idx = n - 1;
    return s[idx];
}

/* ---------- futex wake latency (TSC) ---------- */
static volatile int32_t futex_word = 0;
static volatile uint64_t futex_t0_tsc = 0;
static int futex_wait_for(volatile int32_t *w, int32_t target) {
    for (int g = 0; g < 200; g++) {
        int32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
        if (v == target) return 0;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000 };
        syscall(SYS_futex, (int32_t *)w, FUTEX_WAIT_PRIVATE, v, &ts);
    }
    return -1;
}
struct fw_arg { int rounds; uint64_t *samples_cyc; int fail; };
static void *fw_worker(void *arg) {
    struct fw_arg *a = arg;
    pin_cpu(1);
    for (int i = 0; i < a->rounds; i++) {
        if (futex_wait_for(&futex_word, 1) != 0) { a->fail = 1; return NULL; }
        uint64_t t1 = rdtsc_now();
        a->samples_cyc[i] = t1 - __atomic_load_n(&futex_t0_tsc, __ATOMIC_ACQUIRE);
        __atomic_store_n(&futex_word, 2, __ATOMIC_RELEASE);
        syscall(SYS_futex, (int32_t *)&futex_word, FUTEX_WAKE_PRIVATE, 1);
    }
    return NULL;
}
static int bench_futex_wake_tsc(void) {
    pin_cpu(1);
    const int rounds = 20000;
    uint64_t *samples = malloc(sizeof(uint64_t) * rounds);
    if (!samples) return -1;
    for (int t = -1; t < 3; t++) {
        int nr = (t < 0) ? 1000 : rounds;
        __atomic_store_n(&futex_word, 0, __ATOMIC_RELEASE);
        struct fw_arg a = { .rounds = nr, .samples_cyc = samples };
        pthread_t th;
        if (pthread_create(&th, NULL, fw_worker, &a) != 0) { free(samples); return -1; }
        for (int i = 0; i < nr; i++) {
            __atomic_store_n(&futex_t0_tsc, rdtsc_now(), __ATOMIC_RELEASE);
            __atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
            syscall(SYS_futex, (int32_t *)&futex_word, FUTEX_WAKE_PRIVATE, 1);
            if (futex_wait_for(&futex_word, 2) != 0) { a.fail = 1; break; }
        }
        pthread_join(th, NULL);
        if (a.fail) { free(samples); return -1; }
        if (t >= 0) {
            qsort(samples, nr, sizeof(uint64_t), cmp_u64);
            emitf("P8FT {\"bench\":\"futex_wake_tsc\",\"trial\":%d,\"n\":%d,\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f,\"p999_us\":%.3f,\"max_us\":%.3f}\n",
                  t, nr, pct_of(samples, nr, 0.50) / tsc_hz * 1e6, pct_of(samples, nr, 0.95) / tsc_hz * 1e6,
                  pct_of(samples, nr, 0.99) / tsc_hz * 1e6, pct_of(samples, nr, 0.999) / tsc_hz * 1e6,
                  samples[nr - 1] / tsc_hz * 1e6);
        }
    }
    free(samples);
    return 0;
}

/* ---------- create/join ---------- */
static void *noop_worker(void *arg) { (void)arg; return NULL; }
static void bench_create_join(void) {
    pin_cpu(0);
    for (int t = -1; t < 5; t++) {
        int n = (t < 0) ? 200 : 2000;
        uint64_t t0 = now_ns();
        for (int i = 0; i < n; i++) {
            pthread_t th;
            if (pthread_create(&th, NULL, noop_worker, NULL) != 0) { emitf("P8FTFAIL create_join\n"); return; }
            pthread_join(th, NULL);
        }
        if (t >= 0) { uint64_t dt = now_ns() - t0;
            emitf("P8FT {\"bench\":\"create_join\",\"trial\":%d,\"n\":%d,\"wall_ms\":%.3f,\"per_create_us\":%.3f}\n", t, n, dt / 1e6, dt / (double)n / 1e3); }
    }
}

/* ---------- nanosleep distribution ---------- */
static void bench_sleep_dist(void) {
    pin_cpu(0);
    const int n = 5000;
    uint64_t buckets[6] = {0,0,0,0,0,0}; /* <1.1, 1.1-2, 2-3.5, 3.5-5.5, 5.5-10, >10 ms */
    uint64_t mx = 0;
    struct timespec one_ms = { .tv_sec = 0, .tv_nsec = 1000000 };
    for (int i = 0; i < n; i++) {
        uint64_t t0 = now_ns();
        nanosleep(&one_ms, NULL);
        uint64_t d = now_ns() - t0;
        if (d > mx) mx = d;
        if (d < 1100000ULL) buckets[0]++;
        else if (d < 2000000ULL) buckets[1]++;
        else if (d < 3500000ULL) buckets[2]++;
        else if (d < 5500000ULL) buckets[3]++;
        else if (d < 10000000ULL) buckets[4]++;
        else buckets[5]++;
    }
    emitf("P8FT {\"bench\":\"sleep1ms_dist\",\"n\":%d,\"lt1p1ms\":%llu,\"b1p1_2ms\":%llu,\"b2_3p5ms\":%llu,\"b3p5_5p5ms\":%llu,\"b5p5_10ms\":%llu,\"gt10ms\":%llu,\"max_us\":%.1f}\n",
          n, (unsigned long long)buckets[0], (unsigned long long)buckets[1], (unsigned long long)buckets[2],
          (unsigned long long)buckets[3], (unsigned long long)buckets[4], (unsigned long long)buckets[5], mx / 1e3);
}

/* ---------- TSC polling gaps (host steal detector) ---------- */
static void bench_poll_gaps(void) {
    pin_cpu(0);
    uint64_t t_end = now_ns() + 10000000000ULL; /* 10s */
    uint64_t prev = rdtsc_now();
    uint64_t max_gap_ns = 0, gaps_over_1ms = 0, gaps_over_5ms = 0, iters = 0;
    while (now_ns() < t_end) {
        uint64_t cur = rdtsc_now();
        uint64_t gap_ns = (uint64_t)((double)(cur - prev) / tsc_hz * 1e9);
        if (gap_ns > max_gap_ns) max_gap_ns = gap_ns;
        if (gap_ns > 1000000ULL) gaps_over_1ms++;
        if (gap_ns > 5000000ULL) gaps_over_5ms++;
        prev = cur;
        iters++;
    }
    emitf("P8FT {\"bench\":\"tsc_poll_gaps\",\"iters\":%llu,\"max_gap_us\":%.1f,\"gaps_gt1ms\":%llu,\"gaps_gt5ms\":%llu}\n",
          (unsigned long long)iters, max_gap_ns / 1e3, (unsigned long long)gaps_over_1ms, (unsigned long long)gaps_over_5ms);
}

int main(void) {
    mkdir("/proc", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY) return 1;
    {
        char buf[256];
        int fd = open("/proc/sched_debug", O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) { buf[n] = '\0'; char *nl = strchr(buf, '\n'); if (nl) *nl = 0;
                emitf("P8FT {\"bench\":\"meta\",\"policy\":\"%s\"}\n", buf); }
        }
    }
    calibrate_tsc();
    emitf("P8FT {\"bench\":\"tsc\",\"hz\":%.1f}\n", tsc_hz);
    int rc = 0;
    if (bench_futex_wake_tsc() != 0) { emitf("P8FTFAIL futex_wake_tsc\n"); rc = 1; }
    bench_create_join();
    bench_sleep_dist();
    bench_poll_gaps();
    emitf("P8FT {\"bench\":\"done\",\"rc\":%d}\n", rc);
    if (rc == 0) emitf("P8FT PASS\n");
    reboot(RB_POWER_OFF);
    return rc;
}
"""


def run_case(label, attempt, keep_dir):
    name = f"p8ft-{label}-{attempt}"
    try:
        out = run_probe(name, INIT, "P8FT PASS", cpus=4, accel="kvm", timeout=180)
    finally:
        out_dir = Path(__file__).resolve().parents[2] / "build" / name
        serial = out_dir / "serial.log"
        if keep_dir is not None and serial.exists():
            keep_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(serial, keep_dir / f"{label}-{attempt:03d}.log")
    if serial.exists():
        text = serial.read_text(errors="replace")
        for bad in ("PANIC", "DEADLOCK", "triple fault", "Oops"):
            if bad in text:
                raise RuntimeError(f"Found {bad!r} in {serial}")
    print(f"=== p8ft {label} attempt={attempt} PASS ===")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    ap.add_argument("--attempt", type=int, default=0)
    ap.add_argument("--keep", default=None)
    args = ap.parse_args()
    run_case(args.label, args.attempt, Path(args.keep) if args.keep else None)
