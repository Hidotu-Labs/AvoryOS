"""Phase 9A extreme-weight fairness gate (single-CPU + SMP/migration).

Uses MAP_SHARED synchronized start/stop barriers so competing tasks enter and
exit the measurement window together (eliminating solo-spin tail artifacts),
and measures per-thread CPU time via CLOCK_THREAD_CPUTIME_ID.

Usage:
  AVORY_TEST_KERNEL=<kernel> python3 scripts/tests/test_pulse9_extreme_weight_boot.py --label <label> [--cpus 4]
"""

import argparse
import json
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from boot_probe import ROOT, run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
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
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void pin_cpu_mask(uint32_t mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 32; i++) {
        if (mask & (1U << i))
            CPU_SET(i, &set);
    }
    sched_setaffinity(0, sizeof(set), &set);
}

static void sleep_ns(uint64_t ns) {
    struct timespec ts = {
        .tv_sec = (time_t)(ns / 1000000000ULL),
        .tv_nsec = (long)(ns % 1000000000ULL),
    };
    nanosleep(&ts, NULL);
}

static void emitf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = sizeof(buf) - 1;
    ssize_t off = 0;
    while (off < n) {
        ssize_t w = write(1, buf + off, (size_t)(n - off));
        if (w <= 0) break;
        off += w;
    }
}

static int write_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = (write(fd, val, strlen(val)) == (ssize_t)strlen(val)) ? 0 : -1;
    close(fd);
    return rc;
}

static int make_cgroup(const char *name, const char *weight) {
    char cg[96], path[160];
    snprintf(cg, sizeof(cg), "/sys/fs/cgroup/%s", name);
    mkdir(cg, 0755);
    snprintf(path, sizeof(path), "%s/cpu.weight", cg);
    return write_file(path, weight);
}

struct shared_sync {
    volatile uint32_t ready;
    volatile uint32_t go;
    volatile uint32_t stop;
    volatile uint64_t cpu_ns[16];
};

/* mode: 0 = pure spin, 1 = frequent yield (every 16384 iters), 2 = periodic migrate (cpu 0<->1) */
static volatile uint64_t g_sink = 0;

static void child_work(struct shared_sync *sh, int idx, const char *cg, int nice_val,
                       uint32_t cpu_mask, int mode) {
    if (cpu_mask)
        pin_cpu_mask(cpu_mask);
    if (cg) {
        char path[160];
        snprintf(path, sizeof(path), "/sys/fs/cgroup/%s/cgroup.procs", cg);
        if (write_file(path, "0\n") != 0) _exit(2);
    }
    if (nice_val != 0) {
        errno = 0;
        if (nice(nice_val) == -1 && errno) _exit(3);
    }

    __atomic_fetch_add(&sh->ready, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&sh->go, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause" ::: "memory");
    }

    /* Brief synchronized warmup so both tasks are active on the rq */
    uint64_t w0 = now_ns();
    uint64_t x = 0x9e3779b97f4a7c15ULL ^ (uint64_t)idx;
    while (now_ns() - w0 < 100000000ULL) {
        for (int k = 0; k < 256; k++) { x ^= x << 13; x *= 0xff51afd7ed558ccdULL; }
    }

    uint64_t c0 = thread_cpu_ns();
    uint64_t it = 0;
    int mig_cpu = idx & 1;
    while (!__atomic_load_n(&sh->stop, __ATOMIC_ACQUIRE)) {
        for (int k = 0; k < 256; k++) { x ^= x << 13; x *= 0xff51afd7ed558ccdULL; }
        it++;
        if (mode == 1 && (it & 0x3FFF) == 0) {
            sched_yield();
        }
    }
    uint64_t c1 = thread_cpu_ns();
    g_sink += x;
    sh->cpu_ns[idx] = c1 - c0;
    _exit(0);
}

static int run_sync_pair(const char *tag, const char *cg0, const char *cg1,
                         int nice0, int nice1, int mode, uint64_t dur_ms,
                         double ideal_ratio, int with_sleeper) {
    struct shared_sync *sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) return -1;
    memset(sh, 0, sizeof(*sh));

    pid_t sleeper_pid = -1;
    volatile uint32_t *sleeper_stop = &sh->stop;
    if (with_sleeper) {
        sleeper_pid = fork();
        if (sleeper_pid == 0) {
            pin_cpu(0);
            while (!__atomic_load_n(sleeper_stop, __ATOMIC_ACQUIRE)) {
                sleep_ns(1000000ULL);
                for (int k = 0; k < 500; k++) __asm__ volatile("" ::: "memory");
            }
            _exit(0);
        }
    }

    pid_t k0 = fork();
    if (k0 == 0) child_work(sh, 0, cg0, nice0, 1U << 0, mode);
    pid_t k1 = fork();
    if (k1 == 0) child_work(sh, 1, cg1, nice1, 1U << 0, mode);

    while (__atomic_load_n(&sh->ready, __ATOMIC_ACQUIRE) < 2)
        sleep_ns(100000ULL);
    __atomic_store_n(&sh->go, 1, __ATOMIC_RELEASE);

    /* Wait warmup + measurement duration */
    if (mode == 2) {
        uint64_t end = now_ns() + (100ULL + dur_ms) * 1000000ULL;
        int cur = 0;
        while (now_ns() < end) {
            sleep_ns(100000000ULL);
            cur ^= 1;
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(cur, &set);
            sched_setaffinity(k0, sizeof(set), &set);
            sched_setaffinity(k1, sizeof(set), &set);
        }
    } else {
        sleep_ns((100ULL + dur_ms) * 1000000ULL);
    }
    __atomic_store_n(&sh->stop, 1, __ATOMIC_RELEASE);

    int st0 = 0, st1 = 0;
    waitpid(k0, &st0, 0);
    waitpid(k1, &st1, 0);
    if (sleeper_pid > 0) waitpid(sleeper_pid, NULL, 0);

    uint64_t c0 = sh->cpu_ns[0];
    uint64_t c1 = sh->cpu_ns[1];
    munmap(sh, sizeof(*sh));

    if (c0 == 0 || c1 == 0) {
        emitf("P9EW {\"scenario\":\"%s\",\"cpu0_ms\":%.3f,\"cpu1_ms\":%.3f,\"ratio\":0,\"ideal\":%.4f,\"err_pct\":-100.0}\n",
              tag, c0 / 1e6, c1 / 1e6, ideal_ratio);
        return -1;
    }
    double ratio = (double)c1 / (double)c0;
    double err_pct = (ratio - ideal_ratio) / ideal_ratio * 100.0;
    emitf("P9EW {\"scenario\":\"%s\",\"cpu0_ms\":%.3f,\"cpu1_ms\":%.3f,\"ratio\":%.4f,\"ideal\":%.4f,\"err_pct\":%.3f}\n",
          tag, c0 / 1e6, c1 / 1e6, ratio, ideal_ratio, err_pct);
    return 0;
}

static int run_smp_group(const char *tag, int n_light, int n_heavy,
                         const char *cg_light, const char *cg_heavy,
                         int mode, uint64_t dur_ms, double ideal_ratio) {
    struct shared_sync *sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) return -1;
    memset(sh, 0, sizeof(*sh));

    int total = n_light + n_heavy;
    pid_t pids[16];
    for (int i = 0; i < total; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            const char *cg = (i < n_light) ? cg_light : cg_heavy;
            /* Unpinned across all CPUs (mask=0) or 2-CPU migration */
            child_work(sh, i, cg, 0, 0, mode);
        }
    }

    while (__atomic_load_n(&sh->ready, __ATOMIC_ACQUIRE) < (uint32_t)total)
        sleep_ns(100000ULL);
    __atomic_store_n(&sh->go, 1, __ATOMIC_RELEASE);

    sleep_ns((100ULL + dur_ms) * 1000000ULL);
    __atomic_store_n(&sh->stop, 1, __ATOMIC_RELEASE);

    for (int i = 0; i < total; i++) waitpid(pids[i], NULL, 0);

    uint64_t sum_light = 0, sum_heavy = 0;
    for (int i = 0; i < n_light; i++) sum_light += sh->cpu_ns[i];
    for (int i = n_light; i < total; i++) sum_heavy += sh->cpu_ns[i];
    munmap(sh, sizeof(*sh));

    double avg_light = (double)sum_light / (double)n_light;
    double avg_heavy = (double)sum_heavy / (double)n_heavy;
    double ratio = (avg_light > 0) ? (avg_heavy / avg_light) : 0.0;
    double err_pct = (ratio - ideal_ratio) / ideal_ratio * 100.0;
    emitf("P9EW {\"scenario\":\"%s\",\"cpu0_ms\":%.3f,\"cpu1_ms\":%.3f,\"ratio\":%.4f,\"ideal\":%.4f,\"err_pct\":%.3f}\n",
          tag, avg_light / 1e6, avg_heavy / 1e6, ratio, ideal_ratio, err_pct);
    return (sum_light == 0 || sum_heavy == 0) ? -1 : 0;
}

int main(void) {
    mkdir("/proc", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY) return 1;
    mkdir("/sys", 0755);
    mkdir("/sys/fs", 0755);
    mkdir("/sys/fs/cgroup", 0755);
    if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0 && errno != EBUSY) {
        emitf("P9EWFAIL mount cgroup2 errno=%d\n", errno);
        return 1;
    }

    {
        char buf[256];
        int fd = open("/proc/sched_debug", O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                char *nl = strchr(buf, '\n');
                if (nl) *nl = 0;
                emitf("P9EW {\"scenario\":\"meta\",\"policy\":\"%s\"}\n", buf);
            }
        }
    }

    if (make_cgroup("w10", "10\n") || make_cgroup("w20", "20\n") ||
        make_cgroup("w40", "40\n") || make_cgroup("w100", "100\n") ||
        make_cgroup("w100b", "100\n") || make_cgroup("w200", "200\n") ||
        make_cgroup("w400", "400\n") || make_cgroup("w1000", "1000\n") ||
        make_cgroup("w10000", "10000\n") || make_cgroup("w1", "1\n")) {
        emitf("P9EWFAIL cgroup setup\n");
        return 1;
    }

    int rc = 0;
    /* Single-CPU pure-spin ratio sweep */
    rc |= run_sync_pair("spin_1_1",     "w100", "w100b",  0, 0, 0, 1500, 1.0, 0);
    rc |= run_sync_pair("spin_2_1",     "w100", "w200",   0, 0, 0, 1500, 2.0, 0);
    rc |= run_sync_pair("spin_4_1",     "w100", "w400",   0, 0, 0, 1500, 4.0, 0);
    rc |= run_sync_pair("spin_10_1",    "w100", "w1000",  0, 0, 0, 2000, 10.0, 0);
    rc |= run_sync_pair("spin_25_1",    "w40",  "w1000",  0, 0, 0, 3000, 10240.0 / 409.0, 0);
    rc |= run_sync_pair("spin_50_1",    "w20",  "w1000",  0, 0, 0, 4000, 10240.0 / 204.0, 0);
    rc |= run_sync_pair("spin_100_1",   "w10",  "w1000",  0, 0, 0, 6000, 10240.0 / 102.0, 0);
    /* Max cgroup ratio 500:1 (20 vs 10000 -> 204 vs 102400) */
    rc |= run_sync_pair("spin_500_1",   "w20",  "w10000", 0, 0, 0, 15000, 102400.0 / 204.0, 0);

    /* Single-CPU frequent-yield */
    rc |= run_sync_pair("yield_4_1",    "w100", "w400",   0, 0, 1, 1500, 4.0, 0);
    rc |= run_sync_pair("yield_25_1",   "w40",  "w1000",  0, 0, 1, 3000, 10240.0 / 409.0, 0);
    rc |= run_sync_pair("yield_100_1",  "w10",  "w1000",  0, 0, 1, 6000, 10240.0 / 102.0, 0);

    /* Single-CPU mixed block/wakeup interference */
    rc |= run_sync_pair("mixblk_4_1",   "w100", "w400",   0, 0, 0, 2000, 4.0, 1);
    rc |= run_sync_pair("mixblk_100_1", "w10",  "w1000",  0, 0, 0, 6000, 10240.0 / 102.0, 1);

    /* SMP + work-stealing migration (only if nproc >= 2) */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu >= 2) {
        rc |= run_smp_group("smp_4v4_100_1", 4, 4, "w10", "w1000", 0, 4000, 10240.0 / 102.0);
        rc |= run_smp_group("smp_4v4_yield", 4, 4, "w10", "w1000", 1, 4000, 10240.0 / 102.0);
    }

    /* Check rq validity */
    {
        static char sd[32768];
        int fd = open("/proc/sched_debug", O_RDONLY);
        int bad = -1, cpus = 0;
        if (fd >= 0) {
            ssize_t len = 0, n;
            while (len < (ssize_t)sizeof(sd) - 1 && (n = read(fd, sd + len, sizeof(sd) - 1 - (size_t)len)) > 0) len += n;
            close(fd);
            if (len > 0) {
                sd[len] = '\0';
                bad = 0;
                for (const char *p = sd; (p = strstr(p, "rq_valid=")) != NULL; p += 9) {
                    cpus++;
                    if (p[9] != '1') bad++;
                }
            }
        }
        emitf("P9EW {\"scenario\":\"final_rq\",\"cpus\":%d,\"rq_invalid\":%d}\n", cpus, bad);
        if (bad != 0) rc = -1;
    }

    emitf("P9EW {\"scenario\":\"rc\",\"rc\":%d}\n", rc);
    if (rc == 0) emitf("P9EW PASS\n");
    reboot(RB_POWER_OFF);
    return rc;
}
"""


def run_case(label, cpus, keep_dir):
    name = f"p9ew-{label}-{cpus}cpu"
    run_probe(name, INIT, "P9EW PASS", cpus=cpus, accel="kvm", timeout=180)
    serial = ROOT / "build" / name / "serial.log"
    if keep_dir is not None and serial.exists():
        keep_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(serial, keep_dir / f"{label}-{cpus}cpu.log")
    rows = []
    for line in serial.read_text(errors="replace").splitlines():
        if line.startswith("P9EW "):
            payload = line[5:].strip()
            if payload.startswith("{"):
                try:
                    rows.append(json.loads(payload))
                except json.JSONDecodeError:
                    pass
    print(f"=== {label} ({cpus} vCPU) ===")
    for r in rows:
        if "err_pct" in r:
            print(f"  {r['scenario']:<16} cpu0={r['cpu0_ms']:8.2f}ms cpu1={r['cpu1_ms']:8.2f}ms "
                  f"ratio={r['ratio']:8.3f} ideal={r['ideal']:8.3f} err={r['err_pct']:+7.2f}%")
    return rows


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--keep", default="build/phase9/results/9a")
    args = ap.parse_args()
    run_case(args.label, args.cpus, Path(args.keep) if args.keep else None)
