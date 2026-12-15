"""Phase 8A guest gate: weighted fairness under frequent sched_yield().

Reproduces the Phase 7 failing scenario exactly (cgroup weights 100 vs 400,
both spinning with sched_yield() every 16384 outer iterations, pinned to one
CPU, measured by CLOCK_THREAD_CPUTIME_ID) plus variants. On the Phase 7
kernel this yields ratio ~1.36 (ideal 4.0); Phase 8A must restore ~4.0.

Usage: AVORY_TEST_KERNEL=<kernel> python3 scripts/tests/test_pulse8_yield_boot.py --label <label> [--cpus 4]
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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <stdarg.h>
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

static int write_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = (write(fd, val, strlen(val)) == (ssize_t)strlen(val)) ? 0 : -1;
    close(fd);
    return rc;
}

/* Child spin modes:
 * 0 = pure spin, never yields
 * 1 = yield every 16384 outer iterations (the Phase 7 failing pattern)
 * 2 = yield every 1024 outer iterations (high frequency) */
static uint64_t g_cpu_changes = 0;
static int g_last_cpu = -1;
static void spin_window(int mode, uint64_t dur_ns) {
    uint64_t t0 = now_ns();
    uint64_t it = 0;
    g_cpu_changes = 0; g_last_cpu = sched_getcpu();
    if (mode >= 3) {
        /* clock check only every 4096 outer iterations (isolates syscall cost) */
        while (now_ns() - t0 < dur_ns) {
            for (int k = 0; k < 4096; k++) {
                for (int j = 0; j < 256; j++) __asm__ volatile("" ::: "memory");
                it++;
                if (mode == 4 && (it & 0x3FFF) == 0) sched_yield();
            }
            int cur = sched_getcpu();
            if (cur != g_last_cpu) { g_cpu_changes++; g_last_cpu = cur; }
        }
        return;
    }
    while (now_ns() - t0 < dur_ns) {
        for (int k = 0; k < 256; k++) __asm__ volatile("" ::: "memory");
        it++;
        if (mode == 1 && (it & 0x3FFF) == 0) sched_yield();
        else if (mode == 2 && (it & 0x3FF) == 0) sched_yield();
        if ((it & 0x3FF) == 0) { int cur = sched_getcpu(); if (cur != g_last_cpu) { g_cpu_changes++; g_last_cpu = cur; } }
    }
}

/* Run two children pinned to cpu0. child i: cgroup name (NULL = root),
 * nice value, spin mode. Each child: optional warmup spin (mode), records
 * thread cpu, window spin, reports dcpu (ns) on its pipe. Returns 0 ok. */
struct child_spec { const char *cg; int nice_val; int mode; };
static int run_pair_w(const char *tag, const struct child_spec specs[2], double ideal_ratio,
                    int resp_out[][2], uint64_t dcpu_out[2], uint64_t window_ns) {
    pid_t kids[2];
    for (int i = 0; i < 2; i++) {
        if (pipe(resp_out[i]) != 0) return -1;
        kids[i] = fork();
        if (kids[i] == 0) {
            pin_cpu(0);
            if (specs[i].cg) {
                char path[160];
                snprintf(path, sizeof(path), "/sys/fs/cgroup/%s/cgroup.procs", specs[i].cg);
                if (write_file(path, "0\n") != 0) _exit(2);
            }
            if (specs[i].nice_val != 0) {
                errno = 0;
                if (nice(specs[i].nice_val) == -1 && errno) _exit(3);
            }
            spin_window(specs[i].mode, 300000000ULL); /* warmup */
            uint64_t c0 = thread_cpu_ns();
            spin_window(specs[i].mode, window_ns);
            uint64_t dcpu = thread_cpu_ns() - c0;
            /* independent cross-check: /proc/self/stat utime+stime (10ms ticks) */
            long long stat_ticks = -1;
            {
                char sbuf[512];
                int sfd = open("/proc/self/stat", O_RDONLY);
                if (sfd >= 0) {
                    ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
                    close(sfd);
                    if (sn > 0) {
                        sbuf[sn] = '\0';
                        char *rp = strrchr(sbuf, ')');
                        if (rp) {
                            char *save = NULL;
                            char *tok = strtok_r(rp + 2, " ", &save);
                            long long vals[13] = {0};
                            int idx = 0;
                            while (tok && idx < 13) { vals[idx++] = strtoll(tok, NULL, 10); tok = strtok_r(NULL, " ", &save); }
                            /* vals[0]=state(3)... utime field14 -> vals[11], stime15 -> vals[12] */
                            stat_ticks = vals[11] + vals[12];
                        }
                    }
                }
            }
            char out[96];
            int len = snprintf(out, sizeof(out), "%llu %lld %llu %d\n", (unsigned long long)dcpu, stat_ticks,
                               (unsigned long long)g_cpu_changes, g_last_cpu);
            (void)!write(resp_out[i][1], out, len);
            _exit(0);
        }
        if (kids[i] < 0) return -1;
    }
    /* mid-window weight snapshot (parent sleeps; children unaffected) */
    sleep_ns(700000000ULL);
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
                        emitf("P8YIELD {\"scenario\":\"weight_diag\",\"for\":\"%s\",\"child\":%d,\"line\":\"%s\"}\n", tag, i, hit);
                    }
                }
            }
        }
    }
    dcpu_out[0] = dcpu_out[1] = 0;
    int ok = 1;
    for (int i = 0; i < 2; i++) {
        int st = 0;
        pid_t w = waitpid(kids[i], &st, 0);
        char buf[96];
        ssize_t n = read(resp_out[i][0], buf, sizeof(buf) - 1);
        close(resp_out[i][0]); close(resp_out[i][1]);
        if (n > 0) { buf[n] = '\0'; dcpu_out[i] = strtoull(buf, NULL, 10);
            long long st_ticks = strtoll(buf + strcspn(buf, " "), NULL, 10);
            emitf("P8YIELD {\"scenario\":\"stat_diag\",\"for\":\"%s\",\"child\":%d,\"exit_code\":%d,\"waitpid_rc\":%d,\"stat_ticks_total_lifetime\":%lld,\"report\":\"%s\"}\n",
                  tag, i, WIFEXITED(st) ? WEXITSTATUS(st) : -1, (int)w, st_ticks, buf); }
        if (dcpu_out[i] == 0) ok = 0; /* no report = scenario invalid */
    }
    if (!ok) return -1;
    double ratio = dcpu_out[0] ? (double)dcpu_out[1] / (double)dcpu_out[0] : 0;
    emitf("P8YIELD {\"scenario\":\"%s\",\"cpu0_ms\":%.3f,\"cpu1_ms\":%.3f,\"ratio\":%.4f,\"ideal\":%.4f,\"err_pct\":%.3f}\n",
           tag, dcpu_out[0] / 1e6, dcpu_out[1] / 1e6, ratio, ideal_ratio,
           ideal_ratio ? (ratio - ideal_ratio) / ideal_ratio * 100.0 : 0);
    return 0;
}

static int run_pair(const char *tag, const struct child_spec specs[2], double ideal_ratio,
                    int resp_out[][2], uint64_t dcpu_out[2]) {
    return run_pair_w(tag, specs, ideal_ratio, resp_out, dcpu_out, 1200000000ULL);
}
static int make_cgroup(const char *name, const char *weight) {
    char cg[96], path[160];
    snprintf(cg, sizeof(cg), "/sys/fs/cgroup/%s", name);
    mkdir(cg, 0755);
    snprintf(path, sizeof(path), "%s/cpu.weight", cg);
    return write_file(path, weight);
}

int main(void) {
    mkdir("/proc", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY) return 1;
    mkdir("/sys", 0755); mkdir("/sys/fs", 0755); mkdir("/sys/fs/cgroup", 0755);
    if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0 && errno != EBUSY) {
        emitf("P8YIELDFAIL mount cgroup2 errno=%d\n", errno);
        return 1;
    }
    /* policy line */
    {
        char buf[256];
        int fd = open("/proc/sched_debug", O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) { buf[n] = '\0'; char *nl = strchr(buf, '\n'); if (nl) *nl = 0;
                emitf("P8YIELD {\"scenario\":\"meta\",\"policy\":\"%s\"}\n", buf); }
        }
    }
    if (make_cgroup("p8w100", "100\n") || make_cgroup("p8w400", "400\n") ||
        make_cgroup("p8w100b", "100\n") || make_cgroup("p8w10", "10\n") ||
        make_cgroup("p8w1000", "1000\n")) {
        emitf("P8YIELDFAIL cgroup setup errno=%d\n", errno);
        return 1;
    }
    int resp[2][2]; uint64_t dcpu[2]; int rc = 0;
    /* S1: both yield (Phase 7 failing pattern), cg 100 vs 400, ideal 4 */
    rc |= run_pair("cg100v400_bothyield16384",
                   (struct child_spec[]){{"p8w100",0,1},{"p8w400",0,1}}, 4.0, resp, dcpu);
    /* S2: light yields, heavy pure spin */
    rc |= run_pair("cg100yield_v400spin",
                   (struct child_spec[]){{"p8w100",0,1},{"p8w400",0,0}}, 4.0, resp, dcpu);
    /* S3: light pure spin, heavy yields */
    rc |= run_pair("cg100spin_v400yield",
                   (struct child_spec[]){{"p8w100",0,0},{"p8w400",0,1}}, 4.0, resp, dcpu);
    /* S4: high-frequency yields both, cg 100 vs 400 */
    rc |= run_pair("cg100v400_bothyield1024",
                   (struct child_spec[]){{"p8w100",0,2},{"p8w400",0,2}}, 4.0, resp, dcpu);
    /* S5: equal weights, both yield -> ratio 1 */
    rc |= run_pair("cg100v100_bothyield",
                   (struct child_spec[]){{"p8w100",0,1},{"p8w100b",0,1}}, 1.0, resp, dcpu);
    /* S6: nice10 (child0) vs nice0 (child1), both yield, ideal 1024/110 */
    rc |= run_pair("nice10v0_bothyield",
                   (struct child_spec[]){{NULL,10,1},{NULL,0,1}}, 1024.0/110.0, resp, dcpu);
    /* S7: extreme cgroup weights 10 vs 1000 (eff 102 vs 10240), both yield.
     * 6s window: at 1.2s the light task's ~12ms entitlement is within one
     * dispatch quantum of measurement noise. */
    rc |= run_pair_w("cg10v1000_bothyield",
                   (struct child_spec[]){{"p8w10",0,1},{"p8w1000",0,1}}, 10240.0/102.0, resp, dcpu, 6000000000ULL);
    /* S8: no-yield control cg100 vs 400 */
    rc |= run_pair("cg100v400_noyield",
                   (struct child_spec[]){{"p8w100",0,0},{"p8w400",0,0}}, 4.0, resp, dcpu);
    /* S9/S10: extreme weights with infrequent clock checks (syscall isolation) */
    rc |= run_pair_w("cg10v1000_purespin_lowclock",
                   (struct child_spec[]){{"p8w10",0,3},{"p8w1000",0,3}}, 10240.0/102.0, resp, dcpu, 6000000000ULL);
    rc |= run_pair_w("cg10v1000_yield_lowclock",
                   (struct child_spec[]){{"p8w10",0,4},{"p8w1000",0,4}}, 10240.0/102.0, resp, dcpu, 6000000000ULL);
    /* S11: extreme weights, clock every outer iteration, no yield (mode 0) */
    rc |= run_pair_w("cg10v1000_purespin_hiclock",
                   (struct child_spec[]){{"p8w10",0,0},{"p8w1000",0,0}}, 10240.0/102.0, resp, dcpu, 6000000000ULL);

    /* rq validity at end */
    {
        static char sd[32768];
        int fd = open("/proc/sched_debug", O_RDONLY);
        int bad = -1, cpus = 0;
        if (fd >= 0) {
            ssize_t len = 0, n;
            while (len < (ssize_t)sizeof(sd) - 1 && (n = read(fd, sd + len, sizeof(sd) - 1 - (size_t)len)) > 0) len += n;
            close(fd);
            if (len > 0) { sd[len] = '\0'; bad = 0;
                for (const char *p = sd; (p = strstr(p, "rq_valid=")) != NULL; p += 9) { cpus++; if (p[9] != '1') bad++; } }
        }
        emitf("P8YIELD {\"scenario\":\"final_rq\",\"cpus\":%d,\"rq_invalid\":%d}\n", cpus, bad);
        if (bad != 0) rc = -1;
    }
    emitf("P8YIELD {\"scenario\":\"rc\",\"rc\":%d}\n", rc);
    if (rc == 0) emitf("P8YIELD PASS\n");
    reboot(RB_POWER_OFF);
    return rc ? 1 : 0;
}
"""


def run_case(label, cpus, keep_dir):
    name = f"p8yield-{label}-{cpus}cpu"
    try:
        out = run_probe(name, INIT, "P8YIELD PASS", cpus=cpus, accel="kvm", timeout=180)
    finally:
        out_dir = Path(__file__).resolve().parents[2] / "build" / name
        serial = out_dir / "serial.log"
        if keep_dir is not None and serial.exists():
            keep_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(serial, keep_dir / f"{label}-{cpus}cpu.log")
    text = serial.read_text(errors="replace") if serial.exists() else ""
    for bad in ("PANIC", "DEADLOCK", "triple fault", "Oops"):
        if bad in text:
            raise RuntimeError(f"Found {bad!r} in {serial}")
    print(f"=== p8yield {label} {cpus}cpu printed PASS ===")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--keep", default=None)
    args = ap.parse_args()
    run_case(args.label, args.cpus, Path(args.keep) if args.keep else None)
