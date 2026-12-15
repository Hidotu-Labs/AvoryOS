"""Phase 8E focused mixed-interactive bistability probe.

Same workload as the Phase 7 guest suite's mixed_interactive bench:
spinning hogs on CPUs 0..2 plus one hog sharing the interactive CPU (3);
an interactive thread on CPU 3 exchanges pipe bytes with main and records
wake latency per sample. 7 trials x 500 samples per boot. Run many
independent boots per config to measure mode stability (fast ~7-15us p50
vs slow ~500-1000us p50) rather than relying on medians.

Usage: AVORY_TEST_KERNEL=<k> python3 scripts/tests/test_pulse8_mixed_boot.py --label <l> --attempt N [--keep dir]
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
#include <time.h>
#include <unistd.h>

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
static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a, vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}
static uint64_t pct_of(uint64_t *s, int n, double q) {
    int idx = (int)(q * (double)n);
    if (idx >= n) idx = n - 1;
    return s[idx];
}
static volatile int hog_stop = 0;
static volatile uint64_t g_sink = 0;
static void *hog_worker(void *arg) {
    int cpu = (int)(intptr_t)arg;
    pin_cpu(cpu);
    uint64_t x = 0x1234 ^ (uint64_t)cpu;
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
                emitf("P8MIX {\"bench\":\"meta\",\"policy\":\"%s\"}\n", buf); }
        }
    }
    const int ncpus = 4, icpu = 3;
    __atomic_store_n(&hog_stop, 0, __ATOMIC_RELEASE);
    pthread_t hogs[3], hogm;
    for (int i = 0; i < 3; i++) pthread_create(&hogs[i], NULL, hog_worker, (void *)(intptr_t)i);
    pthread_create(&hogm, NULL, hog_worker, (void *)(intptr_t)icpu);
    int req[2], rsp[2];
    if (pipe(req) || pipe(rsp)) return 1;
    const int rounds = 500;
    uint64_t *samples = malloc(sizeof(uint64_t) * rounds);
    pin_cpu(0);
    int rc = 0;
    for (int t = -1; t < 7; t++) {
        int nr = (t < 0) ? 100 : rounds;
        struct mix_arg a = { .rfd = req[0], .wfd = rsp[1], .rounds = nr, .samples = samples, .cpu = icpu };
        pthread_t th;
        if (pthread_create(&th, NULL, mix_worker, &a) != 0) { rc = 1; break; }
        for (int i = 0; i < nr; i++) {
            samples[i] = now_ns();
            char c = 'x';
            if (write(req[1], &c, 1) != 1 || read(rsp[0], &c, 1) != 1) { a.fail = 1; break; }
        }
        pthread_join(th, NULL);
        if (a.fail) { rc = 1; break; }
        if (t >= 0) {
            qsort(samples, rounds, sizeof(uint64_t), cmp_u64);
            emitf("P8MIX {\"bench\":\"mixed\",\"trial\":%d,\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f,\"max_us\":%.3f}\n",
                  t, pct_of(samples, rounds, 0.50) / 1e3, pct_of(samples, rounds, 0.95) / 1e3,
                  pct_of(samples, rounds, 0.99) / 1e3, samples[rounds - 1] / 1e3);
        }
    }
    free(samples);
    __atomic_store_n(&hog_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; i++) pthread_join(hogs[i], NULL);
    pthread_join(hogm, NULL);
    emitf("P8MIX {\"bench\":\"done\",\"rc\":%d,\"sink\":%llu}\n", rc, (unsigned long long)g_sink);
    if (rc == 0) emitf("P8MIX PASS\n");
    reboot(RB_POWER_OFF);
    return rc;
}
"""


def run_case(label, attempt, keep_dir):
    name = f"p8mix-{label}-{attempt}"
    try:
        out = run_probe(name, INIT, "P8MIX PASS", cpus=4, accel="kvm", timeout=120)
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
    print(f"=== p8mix {label} attempt={attempt} PASS ===")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    ap.add_argument("--attempt", type=int, default=0)
    ap.add_argument("--keep", default=None)
    args = ap.parse_args()
    run_case(args.label, args.attempt, Path(args.keep) if args.keep else None)
