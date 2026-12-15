"""Phase 9B diagnostic probe: runs mixed_interactive and dumps /proc/sched_debug btrace counters."""

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from boot_probe import ROOT, run_probe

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
    const int icpu = 3;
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
            emitf("P9BTR {\"trial\":%d,\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f}\n",
                  t, pct_of(samples, rounds, 0.50) / 1e3, pct_of(samples, rounds, 0.95) / 1e3,
                  pct_of(samples, rounds, 0.99) / 1e3);
        }
    }
    free(samples);
    __atomic_store_n(&hog_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; i++) pthread_join(hogs[i], NULL);
    pthread_join(hogm, NULL);

    static char sdb[32768];
    int fd = open("/proc/sched_debug", O_RDONLY);
    if (fd >= 0) {
        ssize_t len = 0, n;
        while (len < (ssize_t)sizeof(sdb) - 1 && (n = read(fd, sdb + len, sizeof(sdb) - 1 - (size_t)len)) > 0) len += n;
        close(fd);
        sdb[len] = '\0';
        for (char *p = sdb; (p = strstr(p, "btrace:")) != NULL; p += 7) {
            char *eol = strchr(p, '\n');
            if (eol) *eol = '\0';
            emitf("P9BTRACE %s\n", p);
            if (eol) p = eol + 1; else break;
        }
    }
    emitf("P9BTR PASS\n");
    reboot(RB_POWER_OFF);
    return rc;
}
"""

def run_boots(n):
    for i in range(n):
        name = f"p9btr-bucket-{i}"
        run_probe(name, INIT, "P9BTR PASS", cpus=4, accel="kvm", timeout=120)
        serial = ROOT / "build" / name / "serial.log"
        lines = serial.read_text(errors="replace").splitlines()
        p50s = []
        btraces = []
        for l in lines:
            if l.startswith("P9BTR {"):
                p50s.append(json.loads(l[6:])["p50_us"])
            elif l.startswith("P9BTRACE "):
                btraces.append(l[9:])
        med = sorted(p50s)[len(p50s)//2] if p50s else -1
        mode = "SLOW" if med > 100 else "FAST"
        print(f"Boot {i}: mode={mode} median_p50={med:.1f}us p50s={[round(x,1) for x in p50s]}")
        for idx in (0, 3):
            if idx < len(btraces):
                print(f"  CPU{idx}: {btraces[idx]}")

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--boots", type=int, default=8)
    args = ap.parse_args()
    run_boots(args.boots)
