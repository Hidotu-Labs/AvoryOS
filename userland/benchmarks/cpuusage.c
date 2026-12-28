/*
 * bench_cpuusage — how much CPU the same work costs on AvoryOS and Linux.
 *
 * Run the same static binary on both systems, then diff the two result files.
 *
 *   idle     CPU the system burns with nothing running.
 *   fixed    Work done at a fixed rate (timers, syscalls, pipes, faults, ...).
 *            Both kernels do the same amount of work, so CPU % is directly
 *            comparable: lower is better.
 *   max      The same operations as fast as one CPU can do them.
 *   compute  User-mode integer/FP/memory loops on 1 and all CPUs, and twice
 *            as many tasks as CPUs (utilisation and fairness).
 *   account  A task burns a known share of a CPU; compares that with what
 *            getrusage() and /proc/stat claim.
 *
 * "real %" does not trust the kernel's own accounting, because the two kernels
 * account differently (AvoryOS charges whole milliseconds). A nice-19 process
 * spins on the measured CPU reading the TSC; any jump between two reads is time
 * something else, including interrupts, had the CPU. The CPU never idles
 * during that pass, so idle entry/exit cost is not part of it. "stat %" is
 * /proc/stat for the same CPU in a separate pass without the spinner. It is
 * often sampled by the timer tick, so treat it as a rough figure.
 * The real pass is split into short windows and the quietest one is used, which
 * keeps bursts from unrelated programs out of the result.
 *
 * Usage:
 *   bench_cpuusage [idle|fixed|max|compute|account ...] [-t SEC] [-c CPU]
 *                  [-j CPUS] [-o FILE]
 *   bench_cpuusage compare A.log B.log
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SEC 1000000000ull
#define MAX_CPU 256
#define GAP_NS 250          /* a TSC jump longer than this is stolen time */
#define TICK_NS 10000000ull /* pacing interval of the fixed-rate tests */
#define MAX_LAT 65536
#define SLEEPERS 64
#define ROUNDS 3            /* soak windows; the quietest one counts */
#define FAULT_PAGES 64

static uint64_t duration = SEC;
static int cpus[MAX_CPU], ncpu; /* CPUs we may run on */
static int target;              /* CPU the pinned tests use */
static double ticks_per_ns = 1;
static FILE *out;
static int errors;

/* ---- helpers ---------------------------------------------------------- */

static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * SEC + (uint64_t)t.tv_nsec;
}

static inline uint64_t ticks(void)
{
#ifdef __x86_64__
    return __builtin_ia32_rdtsc();
#else
    return now();
#endif
}

static void sleep_until(uint64_t when)
{
    struct timespec t = {(time_t)(when / SEC), (long)(when % SEC)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR)
        ;
}

static void calibrate(void)
{
#ifdef __x86_64__
    uint64_t n0 = now(), t0 = ticks(), n1;
    while ((n1 = now()) - n0 < SEC / 5)
        ;
    ticks_per_ns = (double)(ticks() - t0) / (double)(n1 - n0);
#endif
}

static int pin(int cpu)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    return sched_setaffinity(0, sizeof(s), &s);
}

/* Restrict to the first n usable CPUs, leaving placement to the scheduler. */
static int spread(void)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    for (int i = 0; i < ncpu; i++)
        CPU_SET(cpus[i], &s);
    return sched_setaffinity(0, sizeof(s), &s);
}

static double rusage_ns(void)
{
    struct rusage r;
    if (getrusage(RUSAGE_SELF, &r))
        return 0;
    return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e9 +
           (r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1e3;
}

struct cpustat { double user, sys, total; };

/* Sum /proc/stat over one CPU, or over all usable ones when cpu < 0. */
static struct cpustat read_stat(int cpu)
{
    struct cpustat s = {0, 0, 0};
    char line[512];
    FILE *f = fopen("/proc/stat", "r");
    if (!f)
        return s;
    while (fgets(line, sizeof(line), f)) {
        int id, use = 0;
        unsigned long long v[8] = {0};
        if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu", &id,
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) < 5)
            continue;
        for (int i = 0; i < ncpu; i++)
            use |= cpus[i] == id;
        if (cpu >= 0 ? id != cpu : !use)
            continue;
        s.user += v[0] + v[1];
        s.sys += v[2] + v[5] + v[6];
        for (int i = 0; i < 8; i++)
            s.total += v[i];
    }
    fclose(f);
    return s;
}

static struct cpustat stat_pct(struct cpustat a, struct cpustat b)
{
    struct cpustat r = {0, 0, b.total - a.total};
    if (r.total > 0) {
        r.user = 100 * (b.user - a.user) / r.total;
        r.sys = 100 * (b.sys - a.sys) / r.total;
    }
    return r;
}

/* better: '<' lower is better, '>' higher is better, '=' informational */
static void metric(const char *test, const char *what, double v, char better)
{
    if (out)
        fprintf(out, "M %s.%s %.4f %c\n", test, what, v, better);
}

static void fail(const char *test, const char *why)
{
    printf("%-16s ERROR: %s\n", test, why);
    if (out)
        fprintf(out, "E %s %s\n", test, why);
    errors++;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* ---- child processes -------------------------------------------------- */

struct result {
    double ops, busy_ns, cpu_ns, stolen_ns, gaps, max_gap_ns, elapsed_ns;
    double lat50_us, lat99_us;
    char err[64];
};

struct job {
    void (*fn)(struct job *);
    const struct op *op;
    int cpu;     /* -1: let the scheduler place it */
    int paced;   /* fixed rate instead of flat out */
    int kernel;  /* compute loop */
    double duty; /* account test */
    uint64_t period;
    uint64_t start, end;
    struct result r;
    pid_t pid;
    int fd;
};

static void job_err(struct job *j, const char *what)
{
    snprintf(j->r.err, sizeof(j->r.err), "%s: %s", what, strerror(errno));
}

/*
 * Run n jobs over one common window and collect results. Every job stops at
 * the deadline by itself; the poll timeout only catches a wedged one.
 * /proc/stat is sampled around the window. Returns 0 when all succeeded.
 */
static int run_jobs(const char *test, struct job *j, int n, int stat_cpu,
                    struct cpustat *st)
{
    uint64_t start = now() + 100000000ull + (uint64_t)n * 2000000;
    uint64_t end = start + duration;
    int bad = 0;

    fflush(NULL);
    for (int i = 0; i < n; i++) {
        int p[2];
        j[i].start = start;
        j[i].end = end;
        j[i].pid = -1;
        j[i].fd = -1;
        if (pipe2(p, O_CLOEXEC)) {
            snprintf(j[i].r.err, sizeof(j[i].r.err), "pipe failed");
            continue;
        }
        j[i].pid = fork();
        if (j[i].pid == 0) {
            setpgid(0, 0); /* so a timeout also kills helpers */
            close(p[0]);
            if ((j[i].cpu >= 0 ? pin(j[i].cpu) : spread()))
                job_err(&j[i], "sched_setaffinity");
            else
                j[i].fn(&j[i]);
            ssize_t w = write(p[1], &j[i].r, sizeof(j[i].r));
            _exit(w != (ssize_t)sizeof(j[i].r));
        }
        close(p[1]);
        j[i].fd = p[0];
        if (j[i].pid < 0)
            snprintf(j[i].r.err, sizeof(j[i].r.err), "fork failed");
    }

    sleep_until(start);
    struct cpustat a = read_stat(stat_cpu);
    sleep_until(end);
    struct cpustat b = read_stat(stat_cpu);
    if (st)
        *st = stat_pct(a, b);

    for (int i = 0; i < n; i++) {
        if (j[i].pid > 0) {
            struct pollfd pf = {j[i].fd, POLLIN, 0};
            if (poll(&pf, 1, 20000) <= 0) {
                kill(-j[i].pid, SIGKILL);
                kill(j[i].pid, SIGKILL);
                snprintf(j[i].r.err, sizeof(j[i].r.err), "timed out");
            } else if (read(j[i].fd, &j[i].r, sizeof(j[i].r)) !=
                       (ssize_t)sizeof(j[i].r)) {
                snprintf(j[i].r.err, sizeof(j[i].r.err), "worker died");
            }
            while (waitpid(j[i].pid, NULL, 0) < 0 && errno == EINTR)
                ;
        }
        if (j[i].fd >= 0)
            close(j[i].fd);
        if (j[i].r.err[0] && !bad++)
            fail(test, j[i].r.err);
    }
    return bad;
}

/* Spin at nice 19 and add up the time somebody else had this CPU. */
static void soak_job(struct job *j)
{
    if (setpriority(PRIO_PROCESS, 0, 19)) {
        job_err(j, "setpriority");
        return;
    }
    sleep_until(j->start - 20000000);
    while (now() < j->start)
        ;
    uint64_t thr = (uint64_t)(GAP_NS * ticks_per_ns);
    uint64_t t0 = ticks(), prev = t0, stolen = 0, gaps = 0, max = 0;
    uint64_t stop = t0 + (uint64_t)((double)(j->end - j->start) * ticks_per_ns);
    while (prev < stop) {
        uint64_t t = ticks(), d = t - prev;
        if (d > thr) {
            stolen += d;
            gaps++;
            if (d > max)
                max = d;
        }
        prev = t;
    }
    j->r.elapsed_ns = (double)(prev - t0) / ticks_per_ns;
    j->r.stolen_ns = (double)stolen / ticks_per_ns;
    j->r.max_gap_ns = (double)max / ticks_per_ns;
    j->r.gaps = (double)gaps;
}

static double real_pct(const struct result *r)
{
    return r->elapsed_ns > 0 ? 100 * r->stolen_ns / r->elapsed_ns : 0;
}

/*
 * Soak the target CPU in ROUNDS short windows, next to `load` if given, and
 * keep the quietest. Fills load->r and *real from that window.
 */
static int soak(const char *test, struct job *load, double *real)
{
    uint64_t full = duration;
    struct result best = {0};
    int bad = 0;
    *real = -1;
    duration = full / ROUNDS;
    for (int i = 0; i < ROUNDS && !bad; i++) {
        struct job j[2] = {{.fn = soak_job, .cpu = target}};
        if (load)
            j[1] = *load;
        bad = run_jobs(test, j, load ? 2 : 1, target, NULL);
        if (!bad && (*real < 0 || real_pct(&j[0].r) < *real)) {
            *real = real_pct(&j[0].r);
            best = j[1].r;
        }
    }
    duration = full;
    if (load)
        load->r = best;
    return bad;
}

/* ---- operations ------------------------------------------------------- */

static int fd_a = -1, fd_b = -1;
static pid_t helper = -1;
static char page[4096];

static int syscall_run(uint64_t n)
{
    while (n--)
        syscall(SYS_getppid);
    return 0;
}

static int read_setup(void)
{
    fd_a = (int)syscall(SYS_memfd_create, "bench", 0);
    if (fd_a < 0) {
        char path[] = "/tmp/bench-cpuusage-XXXXXX";
        fd_a = mkstemp(path);
        if (fd_a < 0)
            return -1;
        unlink(path);
    }
    for (int i = 0; i < 256; i++)
        if (write(fd_a, page, sizeof(page)) != (ssize_t)sizeof(page))
            return -1;
    return 0;
}

static int read_run(uint64_t n)
{
    static unsigned at;
    while (n--)
        if (pread(fd_a, page, sizeof(page), (off_t)(at++ % 256) * 4096) !=
            (ssize_t)sizeof(page))
            return -1;
    return 0;
}

/* Echo helper on the same CPU, so one round trip is two context switches. */
static int echo_start(int mine_r, int mine_w, int its_r, int its_w)
{
    helper = fork();
    if (helper < 0)
        return -1;
    if (!helper) {
        char c;
        close(mine_w);
        if (mine_r != mine_w)
            close(mine_r);
        while (read(its_r, &c, 1) == 1)
            if (write(its_w, &c, 1) != 1)
                break;
        _exit(0);
    }
    close(its_r);
    if (its_w != its_r)
        close(its_w);
    fd_a = mine_r;
    fd_b = mine_w;
    return 0;
}

static int pipe_setup(void)
{
    int to[2], from[2];
    if (pipe(to) || pipe(from))
        return -1;
    return echo_start(from[0], to[1], to[0], from[1]);
}

static int unix_setup(void)
{
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s))
        return -1;
    return echo_start(s[0], s[0], s[1], s[1]);
}

static int echo_run(uint64_t n)
{
    char c = 'x';
    while (n--)
        if (write(fd_b, &c, 1) != 1 || read(fd_a, &c, 1) != 1)
            return -1;
    return 0;
}

static int fault_run(uint64_t n)
{
    /* n counts pages; work in whole small mappings, never huge pages. */
    size_t len = FAULT_PAGES * 4096;
    for (uint64_t done = 0; done < n; done += FAULT_PAGES) {
        volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return -1;
        madvise((void *)p, len, MADV_NOHUGEPAGE);
        for (size_t i = 0; i < len; i += 4096)
            p[i] = 1;
        if (munmap((void *)p, len))
            return -1;
    }
    return 0;
}

static int fork_run(uint64_t n)
{
    while (n--) {
        int status;
        pid_t p = fork();
        if (p < 0)
            return -1;
        if (!p)
            _exit(0);
        if (waitpid(p, &status, 0) != p || status)
            return -1;
    }
    return 0;
}

struct op {
    const char *name, *desc;
    unsigned rate;   /* ops per second in the fixed test */
    unsigned batch;  /* ops between clock checks; also the granularity */
    int threads;     /* >0: that many threads that only sleep */
    int (*setup)(void);
    int (*run)(uint64_t n);
};

static const struct op ops[] = {
    {"timer_100", "wake up 100 times/s", 100, 1, 1, NULL, NULL},
    {"timer_1000", "wake up 1000 times/s", 1000, 1, 1, NULL, NULL},
    {"sleepers_64", "64 threads, 100 wakeups/s each", 6400, 1, SLEEPERS, NULL,
     NULL},
    {"syscall", "getppid", 200000, 1000, 0, NULL, syscall_run},
    {"read_4k", "4 KiB cached pread", 50000, 100, 0, read_setup, read_run},
    {"pipe_rt", "pipe round trip, 2 processes", 5000, 10, 0, pipe_setup,
     echo_run},
    {"unix_rt", "unix socket round trip", 5000, 10, 0, unix_setup, echo_run},
    {"pagefault", "mmap, touch, munmap (per page)", 51200, FAULT_PAGES, 0,
     NULL, fault_run},
    {"fork_wait", "fork, exit, wait", 200, 1, 0, NULL, fork_run},
};
#define NOPS (sizeof(ops) / sizeof(ops[0]))

struct sleeper {
    uint64_t first, end, period, count;
    uint32_t *lat;
    pthread_t th;
};

static void *sleeper_main(void *arg)
{
    struct sleeper *s = arg;
    for (uint64_t next = s->first; next < s->end; next += s->period) {
        sleep_until(next);
        uint64_t late = now() - next;
        if (s->count < MAX_LAT)
            s->lat[s->count] = late > UINT32_MAX ? UINT32_MAX : (uint32_t)late;
        s->count++;
    }
    return NULL;
}

static void sleepers_job(struct job *j)
{
    static struct sleeper s[SLEEPERS];
    static uint32_t all[MAX_LAT];
    int n = j->op->threads, made = 0;
    size_t total = 0;
    uint64_t period = SEC * (uint64_t)n / j->op->rate;

    for (; made < n; made++) {
        s[made].period = period;
        s[made].first = j->start + period + period * (uint64_t)made / (uint64_t)n;
        s[made].end = j->end;
        s[made].lat = calloc(MAX_LAT, sizeof(uint32_t));
        if (!s[made].lat ||
            (errno = pthread_create(&s[made].th, NULL, sleeper_main, &s[made]))) {
            job_err(j, "pthread_create");
            break;
        }
    }
    for (int i = 0; i < made; i++) {
        pthread_join(s[i].th, NULL);
        j->r.ops += (double)s[i].count;
        for (uint64_t k = 0; k < s[i].count && k < MAX_LAT && total < MAX_LAT; k++)
            all[total++] = s[i].lat[k];
    }
    if (total) {
        qsort(all, total, sizeof(all[0]), cmp_u32);
        j->r.lat50_us = all[total / 2] / 1e3;
        j->r.lat99_us = all[total * 99 / 100] / 1e3;
    }
}

static void op_job(struct job *j)
{
    const struct op *op = j->op;
    if (op->threads) {
        sleepers_job(j);
        return;
    }
    if (op->setup && op->setup()) {
        job_err(j, "setup");
        return;
    }
    uint64_t done = 0;
    int rc = 0;
    if (j->paced) {
        for (uint64_t t = j->start + TICK_NS; t <= j->end && !rc; t += TICK_NS) {
            sleep_until(t);
            uint64_t due = (t - j->start) / 1000 * op->rate / 1000000;
            /* Overloaded: stop at the deadline and report what was done. */
            while (done + op->batch <= due && !rc && now() < j->end) {
                rc = op->run(op->batch);
                done += op->batch;
            }
        }
    } else {
        sleep_until(j->start);
        while (!rc && now() < j->end) {
            rc = op->run(op->batch);
            done += op->batch;
        }
    }
    if (rc)
        job_err(j, op->name);
    j->r.ops = (double)done;
    if (helper > 0) {
        close(fd_a);
        if (fd_b != fd_a)
            close(fd_b);
        waitpid(helper, NULL, 0);
    }
}

/* ---- compute ---------------------------------------------------------- */

#define MEM_BYTES (32u << 20)
static const char *const kernels[] = {"int", "fp", "mem"};
static volatile uint64_t sink_u;
static volatile double sink_d;

static void compute_job(struct job *j)
{
    uint64_t *a = NULL, *b = NULL, x = 88172645463325252ull, units = 0;
    double f = 1.0;
    if (j->kernel == 2) {
        a = malloc(MEM_BYTES);
        b = malloc(MEM_BYTES);
        if (!a || !b) {
            job_err(j, "malloc");
            return;
        }
        memset(a, 1, MEM_BYTES);
        memset(b, 2, MEM_BYTES);
    }
    sleep_until(j->start);
    double cpu0 = rusage_ns();
    uint64_t t0 = now();
    while (now() < j->end) {
        if (j->kernel == 0) {
            for (int i = 0; i < 100000; i++) {
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
                x += x * 0x9E3779B97F4A7C15ull >> 32;
            }
            units += 100000;
        } else if (j->kernel == 1) {
            for (int i = 0; i < 100000; i++)
                f = f * 0.999999 + 1.0 / (f + 1.0);
            units += 100000;
        } else {
            for (size_t i = 0; i < MEM_BYTES / 8; i++)
                b[i] = a[i] + 3;
            __asm__ volatile("" : : "r"(b) : "memory");
            units += MEM_BYTES >> 20;
        }
    }
    j->r.elapsed_ns = (double)(now() - t0);
    j->r.cpu_ns = rusage_ns() - cpu0;
    j->r.ops = (double)units / (j->r.elapsed_ns / 1e9);
    sink_u = x;
    sink_d = f;
}

/* Burn a known part of every period. */
static void duty_job(struct job *j)
{
    uint64_t burn = (uint64_t)((double)j->period * j->duty);
    sleep_until(j->start);
    double cpu0 = rusage_ns();
    uint64_t t0 = now();
    for (uint64_t t = j->start; t < j->end; t += j->period) {
        sleep_until(t);
        uint64_t s = now(), e;
        while ((e = now()) - s < burn)
            ;
        j->r.busy_ns += (double)(e - s);
    }
    j->r.cpu_ns = rusage_ns() - cpu0;
    j->r.elapsed_ns = (double)(now() - t0);
}

/* ---- sections --------------------------------------------------------- */

static double idle_real = -1; /* background load of the target CPU, % */

static void section_idle(void)
{
    static struct job j[MAX_CPU];
    struct cpustat st;
    printf("\nIDLE  nothing running, %d CPUs\n", ncpu);
    if (run_jobs("idle", NULL, 0, -1, &st))
        return;
    printf("  /proc/stat busy        %8.2f %%  (user %.2f, system %.2f)\n",
           st.user + st.sys, st.user, st.sys);
    metric("idle", "stat_pct", st.user + st.sys, '<');

    for (int i = 0; i < ncpu; i++)
        j[i] = (struct job){.fn = soak_job, .cpu = cpus[i]};
    if (run_jobs("idle", j, ncpu, -1, NULL))
        return;
    double sum = 0, gaps = 0, worst = 0, max = 0;
    for (int i = 0; i < ncpu; i++) {
        double p = real_pct(&j[i].r);
        sum += p;
        gaps += j[i].r.gaps / (j[i].r.elapsed_ns / 1e9);
        if (p > worst)
            worst = p;
        if (j[i].r.max_gap_ns > max)
            max = j[i].r.max_gap_ns;
    }
    printf("  taken from busy CPUs   %8.3f %%  (worst CPU %.3f %%)\n",
           sum / ncpu, worst);
    printf("  interruptions          %8.0f /s per CPU, longest %.1f us\n",
           gaps / ncpu, max / 1e3);
    metric("idle", "real_pct", sum / ncpu, '<');
    metric("idle", "worst_cpu_pct", worst, '<');
    metric("idle", "interrupts_per_s", gaps / ncpu, '<');
    metric("idle", "longest_gap_us", max / 1e3, '<');
}

static void section_fixed(void)
{
    printf("\nFIXED RATE  same work per second on CPU %d, lower is better\n",
           target);
    if (soak("fixed.background", NULL, &idle_real))
        return;
    printf("  background load %.2f %%, already subtracted from us/op\n", idle_real);
    metric("fixed.background", "real_pct", idle_real, '<');
    printf("  %-12s %9s %8s %8s %9s %9s %9s\n", "test", "ops/s", "real %",
           "stat %", "us/op", "late p50", "late p99");
    for (size_t i = 0; i < NOPS; i++) {
        const struct op *op = &ops[i];
        char name[48];
        struct cpustat st;
        struct job plain = {.fn = op_job, .op = op, .cpu = target, .paced = 1};
        struct job busy = plain;
        double real;
        snprintf(name, sizeof(name), "fixed.%s", op->name);
        if (run_jobs(name, &plain, 1, target, &st) ||
            soak(name, &busy, &real))
            continue;
        double rate = plain.r.ops / ((double)duration / 1e9);
        double busy_rate = busy.r.ops / ((double)duration / ROUNDS / 1e9);
        double net = real - idle_real;
        double per_op = busy_rate > 0 ? net * 1e4 / busy_rate : 0;
        int slow = rate < op->rate * 0.9 || busy_rate < op->rate * 0.9;
        printf("  %-12s %9.0f %8.2f %8.2f", op->name, rate, real,
               st.user + st.sys);
        if (per_op > 0)
            printf(" %9.3f", per_op);
        else
            printf(" %9s", "noise");
        if (op->threads)
            printf(" %6.1f us %6.1f us", plain.r.lat50_us, plain.r.lat99_us);
        printf("%s\n", slow ? "  (could not keep up)" : "");
        metric(name, "ops_per_s", rate, '=');
        metric(name, "real_pct", real, '<');
        metric(name, "stat_pct", st.user + st.sys, '=');
        if (per_op > 0)
            metric(name, "us_per_op", per_op, '<');
        if (op->threads) {
            metric(name, "late_p50_us", plain.r.lat50_us, '<');
            metric(name, "late_p99_us", plain.r.lat99_us, '<');
            metric(name, "busy_late_p99_us", busy.r.lat99_us, '<');
        }
    }
}

static void section_max(void)
{
    printf("\nMAX SPEED  one CPU flat out, higher ops/s is better\n");
    printf("  %-12s %12s %10s %8s %8s\n", "test", "ops/s", "ns/op", "user %",
           "system %");
    for (size_t i = 0; i < NOPS; i++) {
        const struct op *op = &ops[i];
        char name[48];
        struct cpustat st;
        if (op->threads)
            continue;
        struct job j = {.fn = op_job, .op = op, .cpu = target};
        snprintf(name, sizeof(name), "max.%s", op->name);
        if (run_jobs(name, &j, 1, target, &st))
            continue;
        double rate = j.r.ops / ((double)duration / 1e9);
        printf("  %-12s %12.0f %10.0f %8.1f %8.1f   %s\n", op->name, rate,
               rate > 0 ? 1e9 / rate : 0, st.user, st.sys, op->desc);
        metric(name, "ops_per_s", rate, '>');
        metric(name, "user_pct", st.user, '=');
        metric(name, "system_pct", st.sys, '=');
    }
}

static void compute_one(int kernel, int tasks)
{
    struct job *j = calloc((size_t)tasks, sizeof(*j));
    struct cpustat st;
    char name[48];
    snprintf(name, sizeof(name), "compute.%s_%s", kernels[kernel],
             tasks == 1 ? "one" : tasks == ncpu ? "all" : "2x");
    if (!j) {
        fail(name, "out of memory");
        return;
    }
    for (int i = 0; i < tasks; i++)
        j[i] = (struct job){.fn = compute_job, .cpu = -1, .kernel = kernel};
    if (!run_jobs(name, j, tasks, -1, &st)) {
        double sum = 0, lo = 0, hi = 0;
        for (int i = 0; i < tasks; i++) {
            sum += j[i].r.ops;
            if (!i || j[i].r.ops < lo)
                lo = j[i].r.ops;
            if (j[i].r.ops > hi)
                hi = j[i].r.ops;
        }
        double rate = kernel == 2 ? sum : sum / 1e6;
        printf("  %-12s %6d %11.1f %-7s %8.1f %8.1f %9.2f\n",
               name + strlen("compute."), tasks, rate,
               kernel == 2 ? "MiB/s" : "Mops/s", st.user, st.sys,
               hi > 0 ? lo / hi : 0);
        metric(name, "rate", rate, '>');
        metric(name, "user_pct", st.user, '=');
        metric(name, "system_pct", st.sys, '<');
        if (tasks > 1)
            metric(name, "slowest_vs_fastest", hi > 0 ? lo / hi : 0, '>');
    }
    free(j);
}

static void section_compute(void)
{
    printf("\nCOMPUTE  user-mode work, %% is of all %d CPUs\n", ncpu);
    printf("  %-12s %6s %19s %8s %8s %9s\n", "test", "tasks", "rate", "user %",
           "system %", "slow/fast");
    for (int k = 0; k < 3; k++) {
        compute_one(k, 1);
        if (ncpu > 1)
            compute_one(k, ncpu);
    }
    compute_one(0, ncpu * 2);
}

static void section_account(void)
{
    static const struct { const char *name; double duty; uint64_t period; } t[] = {
        {"25pct_100hz", 0.25, 10000000},
        {"75pct_100hz", 0.75, 10000000},
        /* Not a multiple of any usual tick, or tick sampling would alias. */
        {"25pct_935hz", 0.25, 1070000},
        {"30pct_2700hz", 0.30, 370000},
    };
    printf("\nACCOUNTING  does the kernel report the CPU a task really used?\n");
    printf("  %-12s %10s %10s %10s\n", "test", "burned %", "rusage %", "stat %");
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char name[48];
        struct cpustat st;
        struct job j = {.fn = duty_job, .cpu = target, .duty = t[i].duty,
                        .period = t[i].period};
        snprintf(name, sizeof(name), "account.%s", t[i].name);
        if (run_jobs(name, &j, 1, target, &st))
            continue;
        double burned = 100 * j.r.busy_ns / j.r.elapsed_ns;
        double ru = 100 * j.r.cpu_ns / j.r.elapsed_ns;
        double stat = st.user + st.sys;
        printf("  %-12s %10.1f %10.1f %10.1f\n", t[i].name, burned, ru, stat);
        metric(name, "burned_pct", burned, '=');
        metric(name, "rusage_error", ru > burned ? ru - burned : burned - ru, '<');
        metric(name, "stat_error", stat > burned ? stat - burned : burned - stat,
               '<');
    }
}

/* ---- compare ---------------------------------------------------------- */

struct entry { char key[80]; double v; char better; };

static struct entry *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "r");
    char line[512];
    size_t cap = 0;
    struct entry *e = NULL;
    *n = 0;
    if (!f) {
        perror(path);
        exit(1);
    }
    while (fgets(line, sizeof(line), f)) {
        struct entry t;
        if (line[0] == 'I' || line[0] == 'E')
            printf("%s: %s", path, line + 2);
        if (sscanf(line, "M %79s %lf %c", t.key, &t.v, &t.better) != 3)
            continue;
        if (*n == cap) {
            cap = cap ? cap * 2 : 128;
            e = realloc(e, cap * sizeof(*e));
            if (!e) {
                perror("realloc");
                exit(1);
            }
        }
        e[(*n)++] = t;
    }
    fclose(f);
    return e;
}

static int compare(const char *pa, const char *pb)
{
    size_t na, nb, matched = 0;
    struct entry *a = load(pa, &na), *b = load(pb, &nb);
    printf("\nA = %s\nB = %s\n\n%-36s %12s %12s %8s\n", pa, pb, "metric", "A",
           "B", "B/A");
    for (size_t i = 0; i < na; i++)
        for (size_t k = 0; k < nb; k++) {
            if (strcmp(a[i].key, b[k].key))
                continue;
            const char *verdict = "";
            double x = a[i].v, y = b[k].v;
            matched++;
            if (a[i].better != '=') {
                double hi = x > y ? x : y, lo = x > y ? y : x;
                if (hi - lo > 0.1 * hi && hi - lo > 0.05)
                    verdict = (y < x) == (a[i].better == '<') ? "B better"
                                                              : "A better";
                else
                    verdict = "same";
            }
            printf("%-36s %12.2f %12.2f ", a[i].key, x, y);
            if (x > 0)
                printf("%7.2fx  %s\n", y / x, verdict);
            else
                printf("%8s  %s\n", "-", verdict);
            break;
        }
    printf("\nDifferences under 10%% count as the same.\n");
    free(a);
    free(b);
    if (!matched)
        fprintf(stderr, "no metrics in common\n");
    return matched ? 0 : 1;
}

/* ---- main ------------------------------------------------------------- */

static void usage(void)
{
    fputs("usage: bench_cpuusage [idle|fixed|max|compute|account ...]\n"
          "                      [-t SEC] [-c CPU] [-j CPUS] [-o FILE]\n"
          "       bench_cpuusage compare A.log B.log\n"
          "  -t SEC   length of each measurement (default 1, whole run ~45 s)\n"
          "  -c CPU   CPU for the single-CPU tests (default: last one)\n"
          "  -j CPUS  use only the first CPUS processors\n"
          "  -o FILE  save results for compare\n",
          stderr);
    exit(2);
}

static long num(const char *s, long lo, long hi)
{
    char *end;
    if (!s)
        usage();
    long v = strtol(s, &end, 10);
    if (!*s || *end || v < lo || v > hi)
        usage();
    return v;
}

static void cpu_model(char *buf, size_t len)
{
    char line[512];
    FILE *f = fopen("/proc/cpuinfo", "r");
    snprintf(buf, len, "unknown");
    while (f && fgets(line, sizeof(line), f)) {
        char *p = strchr(line, ':');
        if (!strncmp(line, "model name", 10) && p) {
            line[strcspn(line, "\n")] = 0;
            snprintf(buf, len, "%s", p + 1 + (p[1] == ' '));
            break;
        }
    }
    if (f)
        fclose(f);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } sections[] = {
        {"idle", section_idle},       {"fixed", section_fixed},
        {"max", section_max},         {"compute", section_compute},
        {"account", section_account},
    };
    unsigned want = 0;
    int want_cpu = -1, limit = MAX_CPU;
    const char *path = NULL;

    if (argc > 1 && !strcmp(argv[1], "compare")) {
        if (argc != 4)
            usage();
        return compare(argv[2], argv[3]);
    }
    for (int i = 1; i < argc; i++) {
        size_t s;
        if (!strcmp(argv[i], "-t"))
            duration = (uint64_t)num(argv[++i], 1, 600) * SEC;
        else if (!strcmp(argv[i], "-c"))
            want_cpu = (int)num(argv[++i], 0, CPU_SETSIZE - 1);
        else if (!strcmp(argv[i], "-j"))
            limit = (int)num(argv[++i], 1, MAX_CPU);
        else if (!strcmp(argv[i], "-o")) {
            if (!(path = argv[++i]))
                usage();
        } else {
            for (s = 0; s < 5 && strcmp(argv[i], sections[s].name); s++)
                ;
            if (s == 5)
                usage();
            want |= 1u << s;
        }
    }

    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set)) {
        perror("sched_getaffinity");
        return 1;
    }
    for (int i = 0; i < CPU_SETSIZE && ncpu < limit; i++)
        if (CPU_ISSET(i, &set))
            cpus[ncpu++] = i;
    if (!ncpu) {
        fputs("no usable CPUs\n", stderr);
        return 1;
    }
    if (want_cpu >= 0 && !CPU_ISSET(want_cpu, &set)) {
        fprintf(stderr, "CPU %d is not available\n", want_cpu);
        return 1;
    }
    target = want_cpu >= 0 ? want_cpu : cpus[ncpu - 1];
    /* Keep the coordinating process off the measured CPU when possible. */
    if (ncpu > 1)
        pin(cpus[0] == target ? cpus[1] : cpus[0]);

    if (path && !(out = fopen(path, "w"))) {
        perror(path);
        return 1;
    }

    struct utsname u;
    char model[256];
    memset(&u, 0, sizeof(u));
    uname(&u);
    cpu_model(model, sizeof(model));
    calibrate();
    char info[1024];
    snprintf(info, sizeof(info), "%s %s | %s | cpus=%d target=%d sec=%llu tsc=%.0fMHz",
             u.sysname, u.release, model, ncpu, target,
             (unsigned long long)(duration / SEC), ticks_per_ns * 1000);
    printf("%s\n", info);
    if (out)
        fprintf(out, "I %s\n", info);

    for (size_t s = 0; s < 5; s++)
        if (!want || (want & (1u << s))) {
            sections[s].fn();
            fflush(NULL);
        }
    if (out) {
        if (fflush(out) || fsync(fileno(out)) || fclose(out)) {
            perror(path);
            return 1;
        }
        printf("\nSaved to %s\n", path);
    }
    if (errors)
        printf("\n%d test(s) failed\n", errors);
    return errors ? 1 : 0;
}
