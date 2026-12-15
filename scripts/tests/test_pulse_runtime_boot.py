"""Minimal runtime validation of PULSE scheduler backend on 1 and 4 vCPUs."""

import argparse
import shutil
import sys
from pathlib import Path

from boot_probe import run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void fail(const char *msg) {
    printf("PULSE_RUNTIME: FAIL (%s, errno=%d)\n", msg, errno);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    _exit(1);
}

/* 1. Thread creation, exit, yield, sleep, pipe wakeup */
struct ping_arg {
    int rfd;
    int wfd;
    int rounds;
};

static void *ping_worker(void *arg) {
    struct ping_arg *p = (struct ping_arg *)arg;
    for (int i = 0; i < p->rounds; i++) {
        char c = 0;
        if (read(p->rfd, &c, 1) != 1)
            fail("pipe read");
        if (i & 1) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };
            nanosleep(&ts, NULL);
        } else {
            sched_yield();
        }
        c++;
        if (write(p->wfd, &c, 1) != 1)
            fail("pipe write");
    }
    return (void *)(uintptr_t)0x1234;
}

static void test_threads_sleep_wake_yield(void) {
    pthread_t th[4];
    int p1[4][2], p2[4][2];
    struct ping_arg args[4];

    for (int i = 0; i < 4; i++) {
        if (pipe(p1[i]) != 0 || pipe(p2[i]) != 0)
            fail("pipe");
        args[i].rfd = p1[i][0];
        args[i].wfd = p2[i][1];
        args[i].rounds = 8;
        if (pthread_create(&th[i], NULL, ping_worker, &args[i]) != 0)
            fail("pthread_create");
    }

    for (int r = 0; r < 8; r++) {
        for (int i = 0; i < 4; i++) {
            char c = (char)r;
            if (write(p1[i][1], &c, 1) != 1)
                fail("main write");
        }
        for (int i = 0; i < 4; i++) {
            char c = 0;
            if (read(p2[i][0], &c, 1) != 1)
                fail("main read");
        }
    }

    for (int i = 0; i < 4; i++) {
        void *ret = NULL;
        if (pthread_join(th[i], &ret) != 0 || ret != (void *)(uintptr_t)0x1234)
            fail("pthread_join");
        close(p1[i][0]); close(p1[i][1]);
        close(p2[i][0]); close(p2[i][1]);
    }
    puts("PULSE_RUNTIME: threads_sleep_wake_yield OK");
}

/* 2. CPU affinity & migration */
static volatile int mig_stop = 0;
static volatile uint64_t mig_iters = 0;

static void *mig_worker(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&mig_stop, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&mig_iters, 1, __ATOMIC_RELAXED);
        if ((mig_iters & 0x3FF) == 0)
            sched_yield();
    }
    return NULL;
}

static void test_affinity_and_migration(long ncpus) {
    pthread_t t;
    if (pthread_create(&t, NULL, mig_worker, NULL) != 0)
        fail("mig pthread_create");

    for (long c = 0; c < ncpus; c++) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET((int)c, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0)
            fail("sched_setaffinity self");
        uint64_t before = __atomic_load_n(&mig_iters, __ATOMIC_RELAXED);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 15000000 }; /* 15 ms */
        nanosleep(&ts, NULL);
        uint64_t after = __atomic_load_n(&mig_iters, __ATOMIC_RELAXED);
        if (after <= before)
            fail("migration progress stalled");
    }

    cpu_set_t all;
    CPU_ZERO(&all);
    for (long c = 0; c < ncpus; c++)
        CPU_SET((int)c, &all);
    sched_setaffinity(0, sizeof(all), &all);

    __atomic_store_n(&mig_stop, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    printf("PULSE_RUNTIME: affinity_migration OK (ncpus=%ld, iters=%llu)\n",
           ncpus, (unsigned long long)mig_iters);
}

/* 3. Weighted CPU fairness, measured in per-thread CPU time.
 * Both workers are pinned to one CPU (the last one, away from BSP
 * housekeeping) and spin; each reads its own CLOCK_THREAD_CPUTIME_ID when
 * the main thread opens and closes the measurement window. CPU time only
 * advances while a worker runs, so a late read is still exact. */
#define FAIR_WARMUP_NS   300000000ULL  /* 300 ms */
#define FAIR_WINDOW_NS  1500000000ULL  /* 1.5 s */
#define FAIR_TRIALS 3
#define FAIR_IDEAL (1024.0 / 110.0)    /* nice 0 : nice 10 weights */
#define FAIR_TOL 0.05

static uint64_t thread_cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct fair_arg {
    int nice_val;
    int cpu;
    volatile int *phase;     /* 0 wait, 1 warmup, 2 window, 3 stop */
    volatile int ready;
    uint64_t cpu_open;
    uint64_t cpu_close;
};

static void *fair_worker(void *arg) {
    struct fair_arg *f = (struct fair_arg *)arg;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(f->cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        fail("fair_worker setaffinity");
    if (f->nice_val != 0) {
        errno = 0;
        if (nice(f->nice_val) == -1 && errno)
            fail("fair_worker nice");
    }
    __atomic_store_n(&f->ready, 1, __ATOMIC_RELEASE);
    int seen = 0;
    for (;;) {
        int ph = __atomic_load_n(f->phase, __ATOMIC_ACQUIRE);
        if (ph != seen) {
            if (ph >= 2 && seen < 2)
                f->cpu_open = thread_cpu_ns();
            if (ph >= 3) {
                f->cpu_close = thread_cpu_ns();
                break;
            }
            seen = ph;
        }
        for (int k = 0; k < 256; k++)
            __asm__ volatile("" ::: "memory");
    }
    return NULL;
}

static double fair_trial(int cpu, int trial) {
    volatile int phase = 0;
    struct fair_arg a = { .nice_val = 0, .cpu = cpu, .phase = &phase };
    struct fair_arg b = { .nice_val = 10, .cpu = cpu, .phase = &phase };
    pthread_t ta, tb;
    if (pthread_create(&ta, NULL, fair_worker, &a) != 0 ||
        pthread_create(&tb, NULL, fair_worker, &b) != 0)
        fail("fair pthread_create");
    while (!__atomic_load_n(&a.ready, __ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    __atomic_store_n(&phase, 1, __ATOMIC_RELEASE);
    struct timespec w = { .tv_sec = 0, .tv_nsec = (long)FAIR_WARMUP_NS };
    nanosleep(&w, NULL);
    uint64_t t_open = now_ns();
    __atomic_store_n(&phase, 2, __ATOMIC_RELEASE);
    struct timespec d = { .tv_sec = (time_t)(FAIR_WINDOW_NS / 1000000000ULL),
                          .tv_nsec = (long)(FAIR_WINDOW_NS % 1000000000ULL) };
    nanosleep(&d, NULL);
    __atomic_store_n(&phase, 3, __ATOMIC_RELEASE);
    uint64_t t_close = now_ns();
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);

    uint64_t ra = a.cpu_close - a.cpu_open;
    uint64_t rb = b.cpu_close - b.cpu_open;
    if (ra == 0 || rb == 0)
        fail("fairness starvation");
    double ratio = (double)ra / (double)rb;
    double util = (double)(ra + rb) / (double)(t_close - t_open);
    printf("PULSE_RUNTIME: fairness trial=%d cpu=%d nice0_ms=%.2f nice10_ms=%.2f "
           "ratio=%.3f util=%.3f\n", trial, cpu, ra / 1e6, rb / 1e6, ratio, util);
    return ratio;
}

static void test_weighted_fairness(long ncpus) {
    int cpu = (int)(ncpus - 1);
    double r[FAIR_TRIALS];
    for (int i = 0; i < FAIR_TRIALS; i++)
        r[i] = fair_trial(cpu, i);
    /* median of three */
    double lo = r[0] < r[1] ? r[0] : r[1], hi = r[0] < r[1] ? r[1] : r[0];
    double med = r[2] < lo ? lo : (r[2] > hi ? hi : r[2]);
    double err = (med - FAIR_IDEAL) / FAIR_IDEAL;
    printf("PULSE_RUNTIME: weighted_fairness median_ratio=%.3f ideal=%.3f err=%+.2f%%\n",
           med, FAIR_IDEAL, err * 100.0);
    if (err > FAIR_TOL || err < -FAIR_TOL)
        fail("weighted CPU-time ratio outside 5% of ideal");
}

/* 3b. Strict CPU affinity: a thread must never run on a CPU its mask
 * excludes once sched_setaffinity() has returned (self), or shortly after
 * (remote, which takes an IPI). Background spinners keep every CPU busy so
 * the non-fast scheduling paths are exercised too. */
static volatile int aff_bg_stop = 0;
static uint64_t aff_bg_cpu_ns[8];
static void *aff_bg_spin(void *arg) {
    int idx = (int)(intptr_t)arg;
    while (!__atomic_load_n(&aff_bg_stop, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause" ::: "memory");
    aff_bg_cpu_ns[idx] = thread_cpu_ns();
    return NULL;
}

static volatile int aff_remote_stop = 0;
static volatile int aff_remote_expect = -1;
static volatile int aff_remote_tid = 0;
static volatile uint64_t aff_remote_viol = 0;
static volatile uint64_t aff_remote_samples = 0;
static uint64_t aff_remote_cpu_open = 0, aff_remote_cpu_close = 0;
static void *aff_remote_worker(void *arg) {
    (void)arg;
    aff_remote_cpu_open = thread_cpu_ns();
    __atomic_store_n(&aff_remote_tid, (int)syscall(SYS_gettid), __ATOMIC_RELEASE);
    while (!__atomic_load_n(&aff_remote_stop, __ATOMIC_ACQUIRE)) {
        int exp = __atomic_load_n(&aff_remote_expect, __ATOMIC_ACQUIRE);
        int cur = sched_getcpu();
        if (exp >= 0) {
            __atomic_add_fetch(&aff_remote_samples, 1, __ATOMIC_RELAXED);
            /* Re-check: expect may have been retargeted between the loads. */
            if (cur != exp && __atomic_load_n(&aff_remote_expect, __ATOMIC_ACQUIRE) == exp)
                __atomic_add_fetch(&aff_remote_viol, 1, __ATOMIC_RELAXED);
        }
    }
    aff_remote_cpu_close = thread_cpu_ns();
    return NULL;
}

static void test_affinity_enforcement(long ncpus) {
    if (ncpus < 2) {
        puts("PULSE_RUNTIME: affinity_enforcement SKIP (1 cpu)");
        return;
    }
    pthread_t bg[8];
    int nbg = (int)(ncpus < 8 ? ncpus : 8);
    for (int i = 0; i < nbg; i++)
        if (pthread_create(&bg[i], NULL, aff_bg_spin, (void *)(intptr_t)i) != 0)
            fail("aff bg pthread_create");

    cpu_set_t set;
    int self_viol = 0;
    for (int round = 0; round < 64; round++) {
        int c = (int)((round * 7 + 3) % ncpus);
        CPU_ZERO(&set);
        CPU_SET(c, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0)
            fail("aff self setaffinity");
        for (int k = 0; k < 4; k++) {
            int cur = sched_getcpu();
            if (cur != c) {
                if (self_viol < 4)
                    printf("PULSE_RUNTIME: affinity self violation round=%d want=%d on=%d\n",
                           round, c, cur);
                self_viol++;
            }
            if (k == 1)
                sched_yield();
        }
    }

    pthread_t rw;
    if (pthread_create(&rw, NULL, aff_remote_worker, NULL) != 0)
        fail("aff remote pthread_create");
    while (!__atomic_load_n(&aff_remote_tid, __ATOMIC_ACQUIRE))
        sched_yield();
    uint64_t remote_t0 = now_ns();
    /* Keep main off the CPUs it retargets so it never competes for them. */
    for (int round = 0; round < 3 * (int)ncpus; round++) {
        int c = (int)((round * 5 + 1) % ncpus);
        __atomic_store_n(&aff_remote_expect, -1, __ATOMIC_RELEASE);
        CPU_ZERO(&set);
        CPU_SET(c, &set);
        if (sched_setaffinity(aff_remote_tid, sizeof(set), &set) != 0)
            fail("aff remote setaffinity");
        struct timespec grace = { .tv_sec = 0, .tv_nsec = 5000000 };
        nanosleep(&grace, NULL);
        __atomic_store_n(&aff_remote_expect, c, __ATOMIC_RELEASE);
        struct timespec win = { .tv_sec = 0, .tv_nsec = 20000000 };
        nanosleep(&win, NULL);
    }
    __atomic_store_n(&aff_remote_expect, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&aff_remote_stop, 1, __ATOMIC_RELEASE);
    pthread_join(rw, NULL);
    uint64_t remote_wall = now_ns() - remote_t0;
    __atomic_store_n(&aff_bg_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < nbg; i++)
        pthread_join(bg[i], NULL);

    CPU_ZERO(&set);
    for (long c = 0; c < ncpus; c++)
        CPU_SET((int)c, &set);
    sched_setaffinity(0, sizeof(set), &set);

    printf("PULSE_RUNTIME: affinity_enforcement self_viol=%d remote_viol=%llu remote_samples=%llu\n",
           self_viol, (unsigned long long)aff_remote_viol,
           (unsigned long long)aff_remote_samples);
    uint64_t bg_sum = 0;
    for (int i = 0; i < nbg; i++)
        bg_sum += aff_bg_cpu_ns[i];
    printf("PULSE_RUNTIME: affinity_share remote_cpu_ms=%.1f wall_ms=%.1f bg_avg_cpu_ms=%.1f nbg=%d\n",
           (aff_remote_cpu_close - aff_remote_cpu_open) / 1e6, remote_wall / 1e6,
           bg_sum / 1e6 / nbg, nbg);
    if (self_viol || aff_remote_viol)
        fail("thread ran on a CPU outside its affinity mask");
    if (!aff_remote_samples)
        fail("remote affinity worker made no progress");
}

/* 4. Cgroup v2 throttling. Quota 2 ms per 100 ms: a ~300 ms busy loop must
 * be throttled and its charged usage must stay near the quota (a bypass
 * shows up as usage close to the wall time). With in_thread, the busy loop
 * runs in a pthread of the cgroup member: CLONE_THREAD must inherit it. */
#define CG_USAGE_MAX_USEC 60000LL

static void cg_spin_300ms(const char *tag) {
    uint64_t t0 = now_ns();
    uint64_t iters = 0;
    while (now_ns() - t0 < 300000000ULL) {
        for (int k = 0; k < 256; k++)
            __asm__ volatile("" ::: "memory");
        iters++;
        if ((iters & 0x7FFF) == 0)
            sched_yield();
    }
    printf("PULSE_RUNTIME: %s dt=%llums iters=%llu\n", tag,
           (unsigned long long)((now_ns() - t0) / 1000000ULL), (unsigned long long)iters);
    fflush(stdout);
}

static void *cg_thread_body(void *arg) {
    (void)arg;
    cg_spin_300ms("cgroup_thread");
    return NULL;
}

static void cgroup_case(const char *name, int in_thread) {
    char cg[96], path[160];
    snprintf(cg, sizeof(cg), "/sys/fs/cgroup/%s", name);
    if (mkdir(cg, 0755) != 0 && errno != EEXIST)
        fail("mkdir cgroup");

    snprintf(path, sizeof(path), "%s/cpu.max", cg);
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        fail("open cpu.max");
    const char *quota = "2000 100000\n";
    if (write(fd, quota, strlen(quota)) != (ssize_t)strlen(quota))
        fail("write cpu.max");
    close(fd);

    int cpfd[2];
    if (pipe(cpfd) != 0)
        fail("cgroup pipe");
    pid_t pid = fork();
    if (pid < 0)
        fail("cgroup fork");
    if (pid == 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(0, &set);
        sched_setaffinity(0, sizeof(set), &set);
        snprintf(path, sizeof(path), "%s/cgroup.procs", cg);
        int cfd = open(path, O_WRONLY);
        if (cfd < 0 || write(cfd, "0\n", 2) != 2)
            _exit(2);
        close(cfd);
        char c = 0;
        if (read(cpfd[0], &c, 1) != 1)
            _exit(3);
        if (in_thread) {
            pthread_t t;
            if (pthread_create(&t, NULL, cg_thread_body, NULL) != 0)
                _exit(4);
            pthread_join(t, NULL);
        } else {
            cg_spin_300ms("cgroup_child");
        }
        _exit(0);
    }

    struct timespec cg_prep = { .tv_sec = 0, .tv_nsec = 15000000 };
    nanosleep(&cg_prep, NULL);
    if (write(cpfd[1], "x", 1) != 1)
        fail("cgroup pipe write");
    close(cpfd[0]); close(cpfd[1]);

    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
        fail("cgroup child failed");

    char statbuf[1024];
    snprintf(path, sizeof(path), "%s/cpu.stat", cg);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        fail("open cpu.stat");
    ssize_t n = read(fd, statbuf, sizeof(statbuf) - 1);
    close(fd);
    if (n <= 0)
        fail("read cpu.stat");
    statbuf[n] = '\0';

    long long nr_throttled = 0, usage = -1;
    const char *p = strstr(statbuf, "nr_throttled ");
    if (p)
        nr_throttled = atoll(p + strlen("nr_throttled "));
    p = strstr(statbuf, "usage_usec ");
    if (p)
        usage = atoll(p + strlen("usage_usec "));
    printf("PULSE_RUNTIME: cgroup %s nr_throttled=%lld usage_usec=%lld\n",
           name, nr_throttled, usage);
    if (nr_throttled <= 0 || usage <= 0 || usage > CG_USAGE_MAX_USEC) {
        printf("PULSE_RUNTIME: cgroup_stat:\n%s\n", statbuf);
        fail(nr_throttled <= 0 ? "cgroup did not throttle" : "cgroup usage out of bounds");
    }
}

static void test_cgroup_throttle(long ncpus) {
    (void)ncpus;
    mkdir("/sys", 0755);
    mkdir("/sys/fs", 0755);
    mkdir("/sys/fs/cgroup", 0755);
    if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0 && errno != EBUSY)
        fail("mount cgroup2");
    cgroup_case("pulse_throttle", 0);
    cgroup_case("pulse_throttle_thread", 1);
}

/* 5. Signal & ITIMER_REAL wakeup */
static volatile sig_atomic_t sigalrm_seen = 0;
static void on_sigalrm(int sig) {
    (void)sig;
    sigalrm_seen = 1;
}

static void test_signal_itimer_wakeup(long ncpus) {
    (void)ncpus;
    int spfd[2];
    if (pipe(spfd) != 0)
        fail("itimer pipe");
    pid_t pid = fork();
    if (pid < 0)
        fail("itimer fork");
    if (pid == 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(0, &set);
        sched_setaffinity(0, sizeof(set), &set);
        char c = 0;
        if (read(spfd[0], &c, 1) != 1)
            _exit(2);

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_sigalrm;
        if (sigaction(SIGALRM, &sa, NULL) != 0)
            _exit(3);

        struct itimerval it;
        memset(&it, 0, sizeof(it));
        it.it_value.tv_usec = 30000; /* 30 ms */
        if (setitimer(ITIMER_REAL, &it, NULL) != 0)
            _exit(4);

        struct timespec slp = { .tv_sec = 0, .tv_nsec = 200000000 }; /* 200 ms max */
        nanosleep(&slp, NULL);
        _exit(sigalrm_seen ? 0 : 5);
    }

    struct timespec prep = { .tv_sec = 0, .tv_nsec = 15000000 };
    nanosleep(&prep, NULL);
    if (write(spfd[1], "s", 1) != 1)
        fail("itimer pipe write");
    close(spfd[0]); close(spfd[1]);

    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
        fail("SIGALRM itimer did not fire");
    puts("PULSE_RUNTIME: signal_itimer_wakeup OK");
}

/* Every CPU's runqueue must pass the policy's invariant check. */
static void check_rq_invariants(const char *when) {
    static char sd[32768];
    int fd = open("/proc/sched_debug", O_RDONLY);
    if (fd < 0)
        fail("open /proc/sched_debug");
    ssize_t len = 0, n;
    while (len < (ssize_t)sizeof(sd) - 1 &&
           (n = read(fd, sd + len, sizeof(sd) - 1 - (size_t)len)) > 0)
        len += n;
    close(fd);
    sd[len > 0 ? len : 0] = '\0';
    int cpus = 0, bad = 0;
    for (const char *p = sd; (p = strstr(p, "rq_valid=")) != NULL; p += 9) {
        cpus++;
        if (p[9] != '1')
            bad++;
    }
    printf("PULSE_RUNTIME: rq_invariants %s cpus=%d invalid=%d\n", when, cpus, bad);
    if (cpus == 0 || bad)
        fail("runqueue invariant violation");
}

int main(void) {
    mkdir("/proc", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY)
        fail("mount proc");

    int sdfd = open("/proc/sched_debug", O_RDONLY);
    if (sdfd < 0)
        fail("open /proc/sched_debug");
    char sdbuf[512];
    ssize_t sdlen = read(sdfd, sdbuf, sizeof(sdbuf) - 1);
    close(sdfd);
    if (sdlen <= 0)
        fail("read /proc/sched_debug");
    sdbuf[sdlen] = '\0';
    char *nl = strchr(sdbuf, '\n');
    if (nl)
        *nl = '\0';
    printf("PULSE_RUNTIME: policy %s\n", sdbuf);

    long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
    printf("PULSE_RUNTIME: START ncpus=%ld\n", ncpus);

    test_threads_sleep_wake_yield();
    test_affinity_and_migration(ncpus);
    test_cgroup_throttle(ncpus);
    test_affinity_enforcement(ncpus);
    check_rq_invariants("mid");
    test_weighted_fairness(ncpus);
    test_signal_itimer_wakeup(ncpus);
    check_rq_invariants("end");

    puts("PULSE_RUNTIME: PASS");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
"""

def run_case(cpus, attempt=0, keep_dir=None):
    name = f"pulse-runtime-{cpus}cpu"
    try:
        out = run_probe(name, INIT, "PULSE_RUNTIME: PASS", cpus=cpus, accel="kvm", timeout=90)
    finally:
        out_dir = Path(__file__).resolve().parents[2] / "build" / name
        if keep_dir is not None and (out_dir / "serial.log").exists():
            keep_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(out_dir / "serial.log", keep_dir / f"{cpus}cpu-{attempt:03d}.log")
    serial = (out / "serial.log").read_text(errors="replace")
    for bad in ("PANIC", "DEADLOCK", "triple fault", "Oops"):
        if bad in serial:
            raise RuntimeError(f"Found {bad!r} in {out / 'serial.log'}")
    print(f"=== {cpus}-vCPU serial check clean ===")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--cpus", default="1,4", help="comma-separated vCPU counts")
    ap.add_argument("--repeat", type=int, default=1, help="boots per vCPU count")
    ap.add_argument("--keep", default=None, help="copy every serial log into this directory")
    args = ap.parse_args()
    keep = Path(args.keep) if args.keep else None
    failures = []
    for cpus in [int(c) for c in args.cpus.split(",") if c]:
        for i in range(args.repeat):
            try:
                run_case(cpus, i, keep)
            except Exception as exc:  # keep going; report every failure
                failures.append((cpus, i, str(exc)))
                print(f"!!! {cpus}-vCPU attempt {i} FAILED: {exc}")
    total = args.repeat * len([c for c in args.cpus.split(",") if c])
    print(f"=== PULSE runtime: {total - len(failures)}/{total} boots passed ===")
    if failures:
        sys.exit(1)
