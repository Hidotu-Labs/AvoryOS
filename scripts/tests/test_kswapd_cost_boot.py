#!/usr/bin/env python3
"""Measure what kswapd costs when most cached pages are in use.

Memory is nearly full of shared memory and of file pages that programs keep
mapped and touch. One program reads another file slowly, so a few pages can be
freed at any time, but never enough. This is Steam and a game on a 4 GB laptop.
Prints the CPU time of the kernel threads.
"""
import subprocess
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static long mem(const char *k) { char l[128]; long v = -1; FILE *f = fopen("/proc/meminfo", "r"); while (f && fgets(l, sizeof l, f)) if (!strncmp(l, k, strlen(k))) v = atol(strchr(l, ':') + 1); if (f) fclose(f); return v / 1024; }
static long ticks(const char *want) { long sum = 0; for (int p = 2; p < 60; p++) { char n[64], l[512]; snprintf(n, sizeof n, "/proc/%d/stat", p); FILE *f = fopen(n, "r"); if (!f) continue; if (fgets(l, sizeof l, f) && strstr(l, want)) { char *q = strrchr(l, ')') + 2; long u, s; if (sscanf(q, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &u, &s) == 2) sum += u + s; } fclose(f); } return sum; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("KSWAPD_COST: START"); mount("proc", "/proc", "proc", 0, 0);
  enum { MAPPED = 450 << 20 }; int a = open("/mapped", O_RDONLY), b = open("/stream", O_RDONLY);
  char *m = mmap(0, MAPPED, PROT_READ, MAP_SHARED, a, 0); if (a < 0 || b < 0 || m == MAP_FAILED) { puts("KSWAPD_COST: FAIL setup"); goto out; }
  volatile char x = 0; for (long i = 0; i < MAPPED; i += 4096) x += m[i];
  if (!fork()) for (;;) { for (long i = 0; i < MAPPED; i += 4096) x += m[i]; usleep(200000); }
  int s = syscall(SYS_memfd_create, "s", 1); ftruncate(s, 900 << 20); char *p = mmap(0, 900 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0);
  static char buf[65536]; for (int i = 0; i < 200 * 16; i++) read(b, buf, sizeof buf);
  /* Until little but the mapped file is left in the cache. */
  long at = 0; while (at < (900L << 20) && (mem("MemFree") > 24 || mem("Cached") - mem("Shmem") > 450 + 12)) { memset(p + at, 1, 1 << 20); at += 1 << 20; usleep(20000); }
  printf("free %ld MB, cached %ld MB, shmem %ld MB\n", mem("MemFree"), mem("Cached"), mem("Shmem"));
  long read_mb = 0; double t0 = now(), worst = 0; long k0 = ticks("(kswapd)"), z0 = ticks("(zramd)");
  while (now() - t0 < 12) { double r0 = now(); if (read(b, buf, sizeof buf) <= 0) lseek(b, 0, SEEK_SET); double d = now() - r0; if (d > worst) worst = d; read_mb++; usleep(5000); }
  double t = now() - t0; long hz = sysconf(_SC_CLK_TCK);
  double pct = (ticks("(kswapd)") - k0) * 100.0 / hz / t;
  printf("RESULT kswapd %.1f%% zramd %.1f%% of one CPU, read %.1f MB/s, slowest read %.1f ms, free %ld MB\n", pct, (ticks("(zramd)") - z0) * 100.0 / hz / t, read_mb / 16.0 / t, worst * 1000, mem("MemFree"));
  char w[4096]; int kw = open("/proc/kworkers", O_RDONLY); int n; while (kw >= 0 && (n = read(kw, w, sizeof w)) > 0) write(1, w, n);
  puts(pct < 5 ? "KSWAPD_COST: PASS" : "KSWAPD_COST: FAIL");
out: sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''


def prepare_disk(disk, out):
    root = out / 'root'
    for name, mib in (('mapped', 450), ('stream', 300)):
        with (root / name).open('wb') as f:
            for i in range(mib):
                f.write(bytes([i & 255 or 1]) * (1 << 20))
    subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext4', '-O',
                    'none,filetype,sparse_super,extent,has_journal',
                    '-d', str(root), str(disk)], check=True)


if __name__ == '__main__':
    run_probe('kswapd-cost-boot', INIT, 'KSWAPD_COST: PASS', timeout=80,
              filesystem='ext4', disk_mib=900, prepare_disk=prepare_disk)
    print('PASS')
