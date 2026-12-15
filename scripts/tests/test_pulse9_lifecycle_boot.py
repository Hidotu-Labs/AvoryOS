"""Phase 9C paired & interleaved thread lifecycle benchmark (create_join + fork_wait).

Measures both total wall_ms and split stage timings (pthread_create vs pthread_join,
fork vs waitpid) across repeated interleaved boots.

Usage:
  AVORY_TEST_KERNEL=<k> python3 scripts/tests/test_pulse9_lifecycle_boot.py --label <l> --boot <i>
"""

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from boot_probe import ROOT, run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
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
static void *noop_worker(void *arg) { (void)arg; return NULL; }

static void bench_create_join(void) {
    const int n = 400;
    for (int t = -2; t < 10; t++) {
        uint64_t c_ns = 0, j_ns = 0;
        uint64_t t0 = now_ns();
        for (int i = 0; i < n; i++) {
            pthread_t th;
            uint64_t a = now_ns();
            if (pthread_create(&th, NULL, noop_worker, NULL) != 0) {
                emitf("P9LCFAIL create_join\n");
                return;
            }
            uint64_t b = now_ns();
            pthread_join(th, NULL);
            uint64_t c = now_ns();
            c_ns += (b - a);
            j_ns += (c - b);
        }
        uint64_t dt = now_ns() - t0;
        if (t >= 0) {
            emitf("P9LC {\"bench\":\"create_join\",\"trial\":%d,\"wall_ms\":%.3f,\"create_us\":%.3f,\"join_us\":%.3f}\n",
                  t, dt / 1e6, c_ns / (double)n / 1e3, j_ns / (double)n / 1e3);
        }
    }
}

static void bench_fork_wait(void) {
    const int n = 80;
    for (int t = -2; t < 10; t++) {
        uint64_t f_ns = 0, w_ns = 0;
        uint64_t t0 = now_ns();
        for (int i = 0; i < n; i++) {
            uint64_t a = now_ns();
            pid_t pid = fork();
            if (pid == 0) _exit(0);
            uint64_t b = now_ns();
            if (pid > 0) { int st = 0; waitpid(pid, &st, 0); }
            uint64_t c = now_ns();
            f_ns += (b - a);
            w_ns += (c - b);
        }
        uint64_t dt = now_ns() - t0;
        if (t >= 0) {
            emitf("P9LC {\"bench\":\"fork_wait\",\"trial\":%d,\"wall_ms\":%.3f,\"fork_us\":%.3f,\"wait_us\":%.3f}\n",
                  t, dt / 1e6, f_ns / (double)n / 1e3, w_ns / (double)n / 1e3);
        }
    }
}

int main(void) {
    bench_create_join();
    bench_fork_wait();
    usleep(50000);
    emitf("\nP9LC PASS\n");
    usleep(50000);
    reboot(RB_POWER_OFF);
    return 0;
}
"""

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    ap.add_argument("--boot", type=int, default=0)
    args = ap.parse_args()
    name = f"p9lc-{args.label}-{args.boot}"
    run_probe(name, INIT, "P9LC PASS", cpus=4, accel="kvm", timeout=90)
    serial = ROOT / "build" / name / "serial.log"
    out_dir = ROOT / "build/phase9/results/9c"
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / f"{args.label}-{args.boot:02d}.log").write_bytes(serial.read_bytes())
