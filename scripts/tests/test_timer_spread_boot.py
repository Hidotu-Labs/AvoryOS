#!/usr/bin/env python3
"""Boot check for timer wakeups and idle time on several CPUs.

Tasks that fall asleep on one CPU and wake together must spread over the idle
ones, /proc/stat must count idle time as it passes, and wakeups that move
between CPUs must not get lost while affinities change and signals arrive.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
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
#define MS 1000000ull
#define N 4
#define SLOTS 10
#define ROUNDS 10
#define THREADS 48
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("\nFAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 * MS + t.tv_nsec; }
static int until(uint64_t w) { struct timespec t = {w / (1000 * MS), w % (1000 * MS)}; return clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, 0); }
static void aff(unsigned m) { cpu_set_t s; CPU_ZERO(&s); for (int i = 0; i < N; i++) if (m >> i & 1) CPU_SET(i, &s); if (sched_setaffinity(0, sizeof s, &s)) CHECK(0, "affinity errno=%d", errno); }

/* All tasks start on CPU 0, may run anywhere, and wake at the same time. */
static void spread(void) {
  int idle = 0;
  for (int r = 0; r < ROUNDS; r++) {
    int (*cpu)[SLOTS] = mmap(0, sizeof(int[N][SLOTS]), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(cpu, 255, sizeof(int[N][SLOTS]));
    pid_t p[N]; aff(1); fflush(stdout); uint64_t start = now() + 108 * MS;
    for (int i = 0; i < N; i++) if (!(p[i] = fork())) {
      aff(15); until(start);
      for (uint64_t t; (t = now()) < start + SLOTS * 50 * MS;) { cpu[i][(t - start) / (50 * MS)] = sched_getcpu(); for (volatile int k = 0; k < 20000; k++); }
      _exit(0); }
    for (int i = 0; i < N; i++) waitpid(p[i], 0, 0);
    printf("\nround %d:", r);
    for (int s = 0; s < SLOTS; s++) { int m = 0; putchar(' '); for (int i = 0; i < N; i++) { if (cpu[i][s] >= 0) m |= 1 << cpu[i][s]; putchar(cpu[i][s] < 0 ? '-' : '0' + cpu[i][s]); } idle += N - __builtin_popcount(m); }
  }
  idle = idle * 100 / (ROUNDS * SLOTS * N);
  printf("\nCPUs left idle: %d%%\n", idle);
  CHECK(idle <= 5, "timer wakeups pile up");
}
static void stat_read(long *v) { char l[256]; FILE *f = fopen("/proc/stat", "r"); while (f && fgets(l, sizeof l, f)) { int c; long a, b, d, e; if (sscanf(l, "cpu%d %ld %ld %ld %ld", &c, &a, &b, &d, &e) == 5 && c < N) v[c] = a + b + d + e; } if (f) fclose(f); }
static void idle_time(void) {
  long a[N], b[N]; aff(1); stat_read(a); uint64_t t0 = now();
  for (int k = 0; k < 8; k++) { usleep(1000000); stat_read(b); uint64_t t1 = now(); long want = (t1 - t0) / (10 * MS); printf("\njiffies in %ld:", want);
    for (int i = 0; i < N; i++) { printf(" %ld", b[i] - a[i]); CHECK(labs(b[i] - a[i] - want) <= 4, "cpu%d counted %ld of %ld jiffies", i, b[i] - a[i], want); }
    memcpy(a, b, sizeof a); t0 = t1; } }
static uint64_t stop_at; static unsigned long wakes[THREADS]; static uint64_t worst;
static void on_usr1(int s) { (void)s; }
static void *stress(void *arg) {
  long id = (long)arg; unsigned r = id * 7919 + 1;
  while (now() < stop_at) {
    r = r * 1103515245 + 12345; unsigned x = r >> 16;
    if (x % 8 == 0) aff(x >> 3 & 15 ? x >> 3 & 15 : 15);
    uint64_t due = now() + x % 3000 * 1000; int rc = until(due); uint64_t t = now();
    if (!rc && t < due) CHECK(0, "woke early");
    if (t > due) { uint64_t late = t - due, w = __atomic_load_n(&worst, 0); while (late > w && !__atomic_compare_exchange_n(&worst, &w, late, 0, 0, 0)); }
    if (x % 5 == 0) for (volatile int k = 0; k < 20000; k++);
    wakes[id]++;
  } return 0; }
static void storm(void) {
  pthread_t th[THREADS]; unsigned long sum = 0, least = ~0ul; struct sigaction sa = {.sa_handler = on_usr1}; sigaction(SIGUSR1, &sa, 0);
  aff(15); stop_at = now() + 12000 * MS;
  for (long i = 0; i < THREADS; i++) if (pthread_create(&th[i], 0, stress, (void *)i)) { CHECK(0, "pthread_create"); return; }
  for (unsigned k = 0; now() + 200 * MS < stop_at; k++) { pthread_kill(th[k * 31 % THREADS], SIGUSR1); usleep(150); }
  for (int i = 0; i < THREADS; i++) { pthread_join(th[i], 0); sum += wakes[i]; if (wakes[i] < least) least = wakes[i]; }
  printf("\nstorm: %lu wakeups, fewest per thread %lu, worst delay %llu us\n", sum, least, (unsigned long long)worst / 1000);
  CHECK(worst < 500 * MS, "a wakeup was lost until a later tick");
  char l[512]; FILE *f = fopen("/proc/sched_debug", "r"); int n = 0;
  while (f && fgets(l, sizeof l, f)) if (strstr(l, "rq_valid=")) { n++; CHECK(strstr(l, "rq_valid=1"), "runqueue: %s", l); }
  if (f) fclose(f);
  CHECK(n == N, "sched_debug showed %d CPUs", n); }
int main(void) {
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); sleep(4);
  puts("TIMER_SPREAD_BOOT: START");
  spread(); idle_time(); storm();
  puts(bad ? "TIMER_SPREAD_BOOT: FAIL" : "TIMER_SPREAD_BOOT: PASS"); fflush(stdout);
  sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('timer-spread-boot', INIT, 'TIMER_SPREAD_BOOT: PASS', timeout=75)
    print('PASS')
