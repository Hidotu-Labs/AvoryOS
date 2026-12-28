#!/usr/bin/env python3
"""Boot check of CPU time accounting against the TSC.

The guest program measures its own user and kernel time with RDTSC on a CPU it
has to itself, and compares that with getrusage, times, the CPU clocks,
/proc/<pid>/stat and /proc/stat.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MS 1000000ull
#define N 4
static int bad; static double hz;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("\nFAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static inline uint64_t tsc(void) { uint32_t a, d; __asm__ volatile("lfence; rdtsc" : "=a"(a), "=d"(d)); return (uint64_t)d << 32 | a; }
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 * MS + t.tv_nsec; }
static double secs(uint64_t c) { return c / hz; }
static double clk(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
static double tv(struct timeval t) { return t.tv_sec + t.tv_usec / 1e6; }
static void use(int who, double *u, double *s) { struct rusage r; getrusage(who, &r); *u = tv(r.ru_utime); *s = tv(r.ru_stime); }
static void pidstat(const char *p, double *u, double *s) { char b[1024] = ""; FILE *f = fopen(p, "r"); if (f) { fgets(b, sizeof b, f); fclose(f); } char *q = strrchr(b, ')'); unsigned long a = 0, c = 0; if (q) sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &a, &c); *u = a / 100.; *s = c / 100.; }
static void cpustat(int cpu, double *v) { char l[256]; FILE *f = fopen("/proc/stat", "r"); while (f && fgets(l, sizeof l, f)) { int c; long a, b, d, e; if (sscanf(l, "cpu%d %ld %ld %ld %ld", &c, &a, &b, &d, &e) == 5 && c == cpu) { v[0] = (a + b) / 100.; v[1] = d / 100.; v[2] = e / 100.; } } if (f) fclose(f); }
static void spin(uint64_t c) { uint64_t t = tsc(); while (tsc() - t < c); }
static inline void work(unsigned n) { for (unsigned i = 0; i < n; i++) __asm__ volatile("" ::: "memory"); }

/* Burn a known share of the CPU, always asleep at the end of each period. */
static void duty(const char *name, double share, double period_us) {
  double u0, s0, u1, s1, pu0, ps0, pu1, ps1, c0[3], c1[3]; uint64_t burn = share * period_us * hz / 1e6, burned = 0;
  cpustat(1, c0); pidstat("/proc/self/stat", &pu0, &ps0); use(RUSAGE_SELF, &u0, &s0); double k0 = clk(CLOCK_PROCESS_CPUTIME_ID); uint64_t t0 = tsc(), next = now();
  while (secs(tsc() - t0) < 2.5) { uint64_t a = tsc(); while (tsc() - a < burn); burned += tsc() - a; next += period_us * 1000; struct timespec w = {next / (1000 * MS), next % (1000 * MS)}; clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &w, 0); }
  uint64_t t1 = tsc(); double k1 = clk(CLOCK_PROCESS_CPUTIME_ID); use(RUSAGE_SELF, &u1, &s1); pidstat("/proc/self/stat", &pu1, &ps1); cpustat(1, c1);
  double wall = secs(t1 - t0), truth = 100 * secs(burned) / wall, ru = 100 * (u1 - u0) / wall, rs = 100 * (s1 - s0) / wall, ck = 100 * (k1 - k0) / wall, ps = 100 * (pu1 + ps1 - pu0 - ps0) / wall, cb = 100 * (c1[0] - c0[0]) / wall, all = 100 * (c1[0] + c1[1] + c1[2] - c0[0] - c0[1] - c0[2]) / wall;
  printf("\n%-12s burned %6.2f%%  rusage user %6.2f sys %5.2f  clock %6.2f  pid/stat %6.2f  cpu1 user %6.2f, all modes %6.2f", name, truth, ru, rs, ck, ps, cb, all);
  CHECK(ru - truth < 1 && truth - ru < 1, "%s: getrusage user off by %.2f points", name, ru - truth);
  CHECK(ck - ru - rs < 0.5 && ck - ru - rs > -0.5, "%s: clock and getrusage differ", name);
  CHECK(ps - ru - rs < 1.5 && ps - ru - rs > -1.5, "%s: /proc/self/stat differs", name);
  CHECK(cb - truth < 1.5 && truth - cb < 1.5, "%s: /proc/stat user off by %.2f", name, cb - truth); CHECK(all > 98 && all < 102, "%s: /proc/stat modes add up to %.2f%%", name, all); }

/* Kernel share: the same loop with and without the system call. */
static int fd; static char buf[4096]; static volatile long sink;
/* Inline, so that no library code counts as kernel time. */
static inline long sys4(long n, long a, long b, long c, long d) { long r; register long r10 __asm__("r10") = d; __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory"); return r; }
static struct stat st;
static uint64_t loop(int kind, unsigned user, unsigned n) { uint64_t t = tsc(); long nr = kind == 1 ? SYS_getppid : kind == 2 ? SYS_pread64 : SYS_stat, a = kind == 3 ? (long)"/bin/probe-init" : fd, b = kind == 3 ? (long)&st : (long)buf;
  for (unsigned i = 0; i < n; i++) { work(user); if (kind) sink = sys4(nr, a, b, sizeof buf, 0); } return tsc() - t; }
static int cmp(const void *a, const void *b) { uint64_t x = *(uint64_t *)a, y = *(uint64_t *)b; return x < y ? -1 : x > y; }
static void split(const char *name, int kind, unsigned user, double tol) {
  enum { R = 201 }; static uint64_t with[R], without[R]; double u0, s0, u1, s1, us = 0, ss = 0; uint64_t all = 0; unsigned n = 500; while (secs(loop(kind, user, n)) < 0.006) n *= 2;
  /* Interleaved, and medians: the clock speed and the host both vary. */
  for (int k = 0; k < R; k++) { without[k] = loop(0, user, n); use(RUSAGE_THREAD, &u0, &s0); all += with[k] = loop(kind, user, n); use(RUSAGE_THREAD, &u1, &s1); us += u1 - u0; ss += s1 - s0; }
  qsort(with, R, 8, cmp); qsort(without, R, 8, cmp); double w = with[R / 2], o = without[R / 2], truth = 100 * (w - o) / w, got = 100 * ss / (us + ss), total = 100 * (us + ss) / secs(all);
  printf("\n%-24s %7.1f ns/op, kernel share %6.2f%%  reported %6.2f%%  (total %6.2f%%)", name, secs(w) * 1e9 / n, truth, got, total);
  CHECK(got - truth < tol && truth - got < tol, "%s: split off by %.2f points", name, got - truth); CHECK(total > 99 && total < 101.5, "%s: total %.2f%%", name, total); }
static void *burner(void *a) { pin((long)a); spin(0.6 * hz); return 0; }
int main(void) {
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); mount("tmpfs", "/tmp", "tmpfs", 0, 0); sleep(4); puts("CPUTIME_BOOT: START"); pin(1);
  uint64_t t0 = tsc(), n0 = now(); usleep(500000); hz = (tsc() - t0) * 1e9 / (now() - n0);
  duty("25% 100Hz", .25, 10000); duty("75% 100Hz", .75, 10000); duty("25% 935Hz", .25, 1070); duty("30% 2700Hz", .30, 370); duty("5% 1000Hz", .05, 1000); duty("40% 77Hz", .40, 13000);
  /* Frequent calls are sampled by ticks: about 400 samples in each case, so
   * +-2.5 points, and some ns per call fall between the two modes. */
  fd = open("/tmp/f", O_CREAT | O_RDWR, 0600); write(fd, buf, sizeof buf);
  split("getppid + 0.05 us user", 1, 200, 14); split("getppid + 1 us", 1, 4000, 4); split("getppid + 10 us", 1, 40000, 1); split("pread 4K", 2, 0, 5); split("pread 4K + 0.2 us", 2, 800, 9); split("pread 4K + 2 us", 2, 8000, 6); split("stat + 1 us", 3, 4000, 7);
  { double u0, s0, u1, s1; char *m = mmap(0, 4096 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); use(RUSAGE_THREAD, &u0, &s0); uint64_t t = tsc(); while (secs(tsc() - t) < 1.5) { for (int i = 0; i < 4096; i++) m[i * 4096] = 1; madvise(m, 4096 * 4096, MADV_DONTNEED); } double w = secs(tsc() - t); use(RUSAGE_THREAD, &u1, &s1); printf("\npage faults: %.1f%% system, total %.1f%%", 100 * (s1 - s0) / w, 100 * (s1 + u1 - s0 - u0) / w); CHECK((s1 - s0) / w > .65, "page fault time is not system time"); }
  { double u0, s0, u1, s1; struct tms a, b; times(&a); use(RUSAGE_CHILDREN, &u0, &s0); pid_t p = fork(); if (!p) { if (!fork()) { spin(.2 * hz); _exit(0); } wait(0); spin(.3 * hz); _exit(0); } struct rusage r; wait4(p, 0, 0, &r); use(RUSAGE_CHILDREN, &u1, &s1); times(&b);
    printf("\nchildren: child %.3f s, with its own child %.3f s, times %.2f", tv(r.ru_utime), u1 - u0, (b.tms_cutime - a.tms_cutime) / 100.); CHECK(u1 - u0 > .49 && u1 - u0 < .52, "RUSAGE_CHILDREN user %.3f, wanted 0.5", u1 - u0); CHECK(tv(r.ru_utime) > .29 && tv(r.ru_utime) < .52, "wait4 rusage %.3f", tv(r.ru_utime)); CHECK(b.tms_cutime - a.tms_cutime >= 48, "times() children"); }
  { double u0, s0, u1, s1, p0, q0, p1, q1; pthread_t th[3]; use(RUSAGE_SELF, &u0, &s0); pidstat("/proc/self/stat", &p0, &q0); for (long i = 0; i < 3; i++) pthread_create(&th[i], 0, burner, (void *)(i + 1)); for (int i = 0; i < 3; i++) pthread_join(th[i], 0); use(RUSAGE_SELF, &u1, &s1); pidstat("/proc/self/stat", &p1, &q1);
    printf("\n3 threads of 0.6 s: rusage %.3f s, /proc/self/stat %.2f s", u1 + s1 - u0 - s0, p1 + q1 - p0 - q0); CHECK(u1 + s1 - u0 - s0 > 1.79 && u1 + s1 - u0 - s0 < 1.83, "threads: %.3f, wanted 1.8", u1 + s1 - u0 - s0); CHECK(p1 + q1 - p0 - q0 > 1.75, "/proc/self/stat leaves threads out"); }
  { double lu = 0, ls = 0; int back = 0; uint64_t t = tsc(); while (secs(tsc() - t) < 1) { double u, s; use(RUSAGE_SELF, &u, &s); back += u < lu || s < ls; lu = u; ls = s; } CHECK(!back, "getrusage went backwards %d times", back); }
  puts(bad ? "\nCPUTIME_BOOT: FAIL" : "\nCPUTIME_BOOT: PASS"); fflush(stdout); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('cputime-boot', INIT, 'CPUTIME_BOOT: PASS', timeout=80)
    print('PASS')
