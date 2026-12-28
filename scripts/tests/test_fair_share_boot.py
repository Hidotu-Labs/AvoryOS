#!/usr/bin/env python3
"""Boot check that busy tasks share the CPUs equally.

More tasks than CPUs start together from CPU 0 and only burn time. Each must do
about the same work, none of the total may be lost, and nice weights must hold.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MS 1000000ull
#define N 4
#define MAXT 16
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("\nFAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 * MS + t.tv_nsec; }
static void until(uint64_t w) { struct timespec t = {w / (1000 * MS), w % (1000 * MS)}; clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, 0); }
static void aff(unsigned m) { cpu_set_t s; CPU_ZERO(&s); for (int i = 0; i < N; i++) if (m >> i & 1) CPU_SET(i, &s); sched_setaffinity(0, sizeof s, &s); }
struct slot { uint64_t work; int moves; int8_t cpu[64]; };
/* Returns the total work; *ratio is the least work over the most. */
static double run(int tasks, int ms, const int *nice_of, unsigned mask, double *ratio, double *work) {
  struct slot *s = mmap(0, sizeof *s * MAXT, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  memset(s, 0, sizeof *s * MAXT); pid_t p[MAXT]; aff(1); fflush(stdout); uint64_t start = now() + 100 * MS, end = start + ms * MS;
  for (int i = 0; i < tasks; i++) if (!(p[i] = fork())) {
    aff(mask); if (nice_of) setpriority(PRIO_PROCESS, 0, nice_of[i]); until(start); uint64_t w = 0, t; int last = -1, at = -1;
    while ((t = now()) < end) { for (volatile int k = 0; k < 2000; k++); w++; int c = sched_getcpu(); if (c != last) { s[i].moves += last >= 0; last = c; } int n = (t - start) * 64 / (ms * MS); if (n != at) s[i].cpu[at = n] = c + 1; }
    s[i].work = w; _exit(0); }
  for (int i = 0; i < tasks; i++) waitpid(p[i], 0, 0);
  double lo = 1e18, hi = 0, sum = 0; int moves = 0;
  for (int i = 0; i < tasks; i++) { double w = s[i].work; if (work) work[i] = w; if (w < lo) lo = w; if (w > hi) hi = w; sum += w; moves += s[i].moves; }
  *ratio = hi ? lo / hi : 0; printf("\n%2d tasks %4d ms: least/most %.3f, total %.0f, moves %d, tasks per CPU over time:", tasks, ms, *ratio, sum, moves);
  for (int n = 1; n < 64; n += 9) { int c[N] = {0}; for (int i = 0; i < tasks; i++) if (s[i].cpu[n]) c[s[i].cpu[n] - 1]++; printf(" %d/%d/%d/%d", c[0], c[1], c[2], c[3]); }
  munmap(s, sizeof *s * MAXT); return sum;
}
int main(void) {
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); sleep(4);
  puts("FAIR_SHARE_BOOT: START"); double r, q[7];
  /* The host's own load moves the speed of a run by up to a third, so compare
   * neighbouring runs and take the median. */
  for (int k = 0; k < 7; k++) { double full = run(4, 1000, 0, 15, &r, 0), t = run(8, 2000, 0, 15, &r, 0) / 2 / full; CHECK(r >= 0.90, "8 tasks on 4 CPUs: %.3f", r);
    int i = k; for (; i > 0 && q[i - 1] > t; i--) q[i] = q[i - 1]; q[i] = t; }
  printf("\nthroughput of 8 tasks over 4: median %.3f, %.3f to %.3f", q[3], q[0], q[6]); CHECK(q[3] >= 0.96, "throughput fell to %.3f", q[3]);
  for (int k = 0; k < 2; k++) { run(12, 2000, 0, 15, &r, 0); CHECK(r >= 0.85, "12 tasks on 4 CPUs: %.3f", r); }
  run(8, 2000, 0, 3, &r, 0); CHECK(r >= 0.90, "8 tasks on 2 CPUs: %.3f", r);
  for (int k = 0; k < 3; k++) run(5, 2000, 0, 15, &r, 0);
  run(6, 2000, 0, 15, &r, 0);
  int nv[2] = {0, 5}; double w[MAXT]; run(2, 2000, nv, 1, &r, w); printf("\nnice 0 over nice 5 on one CPU: %.2f (weights 3.06)", w[0] / w[1]); CHECK(w[0] / w[1] > 2.6 && w[0] / w[1] < 3.6, "weights not kept");
  puts(bad ? "\nFAIR_SHARE_BOOT: FAIL" : "\nFAIR_SHARE_BOOT: PASS"); fflush(stdout);
  sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('fair-share-boot', INIT, 'FAIR_SHARE_BOOT: PASS', timeout=75)
    print('PASS')
