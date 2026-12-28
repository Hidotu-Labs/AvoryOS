#!/usr/bin/env python3
"""Boot check that threads are spread over cores before sharing one.

The guest has 2 cores with 2 hardware threads each, pinned to two real cores of
the host, so sharing a core costs what it costs on hardware. Runs with SMT
placement on and, for comparison, off (sched_smt=off); `--off` runs only that.
"""
import json
import subprocess
import sys
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <cpuid.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define MS 1000000ull
static int core_of[4], strict, bad;
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 * MS + t.tv_nsec; }
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); if (c < 0) for (int i = 0; i < 4; i++) CPU_SET(i, &s); else CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
static __thread uint64_t sink;
/* One unit is about 10 us. The lanes are independent, so one thread nearly fills
 * a core and two on the same core slow each other down. */
static void work(int units) { static __thread uint32_t m[2048]; uint64_t x[8]; for (int j = 0; j < 8; j++) x[j] = sink + j * 2 + 1;
  for (int k = 0; k < units * 3000; k++) { for (int j = 0; j < 8; j++) { x[j] ^= x[j] << 13; x[j] ^= x[j] >> 7; x[j] += k; __asm__("" : "+r"(x[j])); } m[x[0] & 2047] += x[1]; }
  for (int j = 0; j < 8; j++) sink += x[j]; sink += m[7]; }
static volatile int stop, cur[8];
static struct { uint64_t n; char pad[56]; } cnt[8];
static void *hog(void *a) { int i = (long)a; while (!stop) { work(1); cnt[i].n++; cur[i] = sched_getcpu(); } return 0; }
static void ms(int n) { struct timespec t = {n / 1000, n % 1000 * 1000000}; nanosleep(&t, 0); }
/* n busy threads, all created by the main thread; reports how often two of them share a core. */
static double hogs(int n, int start_together, double *shared) {
  pthread_t t[8]; stop = 0; memset(cnt, 0, sizeof cnt);
  cpu_set_t s; if (start_together) { CPU_ZERO(&s); for (int i = 0; i < 4; i++) if (core_of[i] == core_of[0]) CPU_SET(i, &s); sched_setaffinity(0, sizeof s, &s); }
  for (long i = 0; i < n; i++) pthread_create(&t[i], 0, hog, (void *)i);
  ms(100); if (start_together) { CPU_ZERO(&s); for (int i = 0; i < 4; i++) CPU_SET(i, &s); for (int i = 0; i < n; i++) pthread_setaffinity_np(t[i], sizeof s, &s); pin(-1); }
  ms(50); uint64_t a = 0, b = 0, t0 = now(); for (int i = 0; i < n; i++) a += cnt[i].n; int sh = 0;
  for (int k = 0; k < 90; k++) { ms(10); int used[4] = {0}, two = 0; for (int i = 0; i < n; i++) if (++used[core_of[cur[i] & 3]] > 1) two = 1; sh += two; }
  for (int i = 0; i < n; i++) b += cnt[i].n; double r = (b - a) * 1e9 / (now() - t0); stop = 1; for (int i = 0; i < n; i++) pthread_join(t[i], 0);
  *shared = sh / 90.0; return r;
}
/* A game: a frame is drawing work, then a short wait; every few frames it hands
 * chunks to builder threads that sleep between jobs. */
static sem_t jobs; static volatile uint64_t chunks;
static void *builder(void *a) { for (;;) { sem_wait(&jobs); if (stop) return 0; work(150); __atomic_add_fetch(&chunks, 1, __ATOMIC_RELAXED); } }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
static void game(int builders, double *fps, double *worst, double *cps) {
  static double f[4000]; pthread_t t[4]; stop = 0; chunks = 0; sem_init(&jobs, 0, 0); for (int i = 0; i < builders; i++) pthread_create(&t[i], 0, builder, 0);
  int n = 0; uint64_t s = now(), p = s; while (p - s < 1500 * MS && n < 4000) { if (n % 2 == 0) for (int i = 0; i < builders; i++) sem_post(&jobs); work(100); struct timespec w = {0, 300000}; nanosleep(&w, 0); uint64_t q = now(); f[n++] = (q - p) / 1e6; p = q; }
  *fps = n * 1e9 / (p - s); *cps = chunks * 1e9 / (p - s); stop = 1; for (int i = 0; i < builders; i++) sem_post(&jobs); for (int i = 0; i < builders; i++) pthread_join(t[i], 0); sem_destroy(&jobs);
  qsort(f, n, 8, cmp); *worst = f[n * 99 / 100];
}
static int pp[2], pq[2];
static void *echo(void *a) { char c; while (read(pp[0], &c, 1) == 1 && c) write(pq[1], &c, 1); return 0; }
static double pingpong(void) { pthread_t t; char c = 1; pipe(pp); pipe(pq); pthread_create(&t, 0, echo, 0); uint64_t s = now(); int n = 0; while (now() - s < 500 * MS) { write(pp[1], &c, 1); read(pq[0], &c, 1); n++; } double r = (now() - s) / 1e3 / n; c = 0; write(pp[1], &c, 1); pthread_join(t, 0); for (int i = 0; i < 2; i++) close(pp[i]), close(pq[i]); return r; }
static double med(double *v, int n) { qsort(v, n, 8, cmp); return v[n / 2]; }
int main(void) {
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); char cl[512] = ""; FILE *c = fopen("/proc/cmdline", "r"); if (c) { fgets(cl, sizeof cl, c); fclose(c); }
  strict = !strstr(cl, "sched_smt=off"); sleep(3); puts("SMT_PLACEMENT_BOOT: START");
  for (int i = 0; i < 4; i++) { unsigned a, b, x, d; pin(i); __cpuid_count(0xB, 0, a, b, x, d); core_of[i] = (d >> (a & 31)) & 1; printf("cpu %d apic %u core %d\n", i, d, core_of[i]); } pin(-1);
  double v[8][9], x; enum { R = 7 };
  for (int k = 0; k < R; k++) { v[0][k] = hogs(1, 0, &x); v[1][k] = hogs(2, 0, &v[2][k]) / v[0][k]; v[3][k] = hogs(2, 1, &v[4][k]) / v[0][k]; }
  double two = med(v[1], R), sh = med(v[2], R), stuck = med(v[3], R), ssh = med(v[4], R);
  printf("2 busy threads: %.2f x one thread, sharing a core %.0f%% of the time\n", two, sh * 100);
  printf("2 threads started on one core: %.2f x one thread, sharing %.0f%%\n", stuck, ssh * 100);
  if (strict && (sh > 0.1 || ssh > 0.1)) { bad = 1; puts("FAIL: busy threads share a core while another is idle"); }
  for (int b = 0; b < 4; b++) { for (int k = 0; k < R; k++) game(b, &v[0][k], &v[1][k], &v[2][k]); double lo = v[0][0], hi = lo; for (int k = 0; k < R; k++) { if (v[0][k] < lo) lo = v[0][k]; if (v[0][k] > hi) hi = v[0][k]; }
    printf("game, %d builders: %.0f frames/s (%.0f to %.0f), slowest 1%% %.2f ms, %.0f chunks/s\n", b, med(v[0], R), lo, hi, med(v[1], R), med(v[2], R)); }
  for (int k = 0; k < R; k++) v[0][k] = pingpong(); printf("pipe round trip: %.1f us\n", med(v[0], R));
  puts(bad ? "SMT_PLACEMENT_BOOT: FAIL" : "SMT_PLACEMENT_BOOT: PASS"); fflush(stdout); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''


def host_threads():
    """Hardware threads of two host cores, core by core; the last ones, which
    are usually the least used."""
    cores = {}
    for line in subprocess.check_output(['lscpu', '-p=CPU,CORE'], text=True).splitlines():
        if not line.startswith('#'):
            cpu, core = map(int, line.split(','))
            cores.setdefault(core, []).append(cpu)
    pairs = [c for c in cores.values() if len(c) == 2][-2:]
    return sum(pairs, []) if len(pairs) == 2 else None


def pin(process, _out):
    threads = host_threads()
    if not threads:
        print('note: the host has no SMT, so only the placement is checked')
        return
    def command(name):
        process.stdin.write(json.dumps({'execute': name}).encode() + b'\n')
        process.stdin.flush()
        while True:
            reply = json.loads(process.stdout.readline())
            if 'return' in reply:
                return reply['return']
    process.stdout.readline()
    command('qmp_capabilities')
    for cpu in command('query-cpus-fast'):
        subprocess.run(['taskset', '-pc', str(threads[cpu['cpu-index']]), str(cpu['thread-id'])],
                       check=True, stdout=subprocess.DEVNULL)


if __name__ == '__main__':
    amd = 'AuthenticAMD' in open('/proc/cpuinfo').read()
    modes = ['off'] if '--off' in sys.argv else ['on'] if '--on' in sys.argv else ['off', 'on']
    for mode in modes:
        print(f'--- SMT placement {mode}')
        run_probe('smt-placement-boot', INIT, 'SMT_PLACEMENT_BOOT: PASS', timeout=110, qmp_stdio=True, started=pin,
                  qemu_args=['-cpu', 'host,topoext=on' if amd else 'host', '-smp', '4,sockets=1,cores=2,threads=2'],
                  kernel_cmdline='kpi_amdgpu=0 init=/bin/probe-init' + (' sched_smt=off' if mode == 'off' else ''))
    print('PASS')
