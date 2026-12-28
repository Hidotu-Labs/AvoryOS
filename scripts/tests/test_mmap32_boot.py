#!/usr/bin/env python3
"""i386 address space and mremap: how much a 32-bit program can map, where, and
what growing a block costs in memory and time."""
from pathlib import Path
import shutil
import subprocess

from boot_probe import ROOT, run_probe

# Runs as i386 and again as x86-64.
CHILD = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MB (1ul << 20)
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static long memfree(void) { static char b[4096]; int f = open("/proc/meminfo", O_RDONLY), n = read(f, b, 4095); close(f); b[n > 0 ? n : 0] = 0; char *p = strstr(b, "MemFree:"); return p ? atol(p + 8) >> 10 : -1; }
static void space(void) {
  static char *at[4096]; int fd = open("/tmp/map", O_RDWR | O_CREAT, 0600), n = 0; ftruncate(fd, 7 * MB); pwrite(fd, "hi", 2, 0);
  /* The 7 MB size at which the game's GPU mappings failed. */
  while (n < 4096) { char *p = mmap(0, 7 * MB, PROT_READ | PROT_WRITE, n % 2 ? MAP_SHARED : MAP_PRIVATE, fd, 0); if (p == MAP_FAILED) break; at[n++] = p; }
  uintptr_t top = 0; for (int i = 0; i < n; i++) { CHECK(at[i][0] == 'h' && at[i][1] == 'i', "map %d at %p", i, at[i]); if ((uintptr_t)at[i] > top) top = (uintptr_t)at[i]; }
  printf("file maps: %d MB, highest %p\n", n * 7, (void *)top); CHECK(n * 7 > 3300, "only %d MB", n * 7); CHECK(top > 0xE0000000u, "nothing high");
  /* A pointer above 3 GB must work as a system call argument. */
  int p[2]; pipe(p); char *hi = (char *)top; memcpy(hi + 100, "data", 4); CHECK(write(p[1], hi + 100, 4) == 4, "write from high memory: %d", errno); CHECK(read(p[0], hi + 200, 4) == 4 && !memcmp(hi + 200, "data", 4), "read into high memory");
  munmap(at[n / 2], 7 * MB); char *q = mmap(0, 7 * MB, PROT_READ, MAP_PRIVATE, fd, 0); CHECK(q == at[n / 2], "the hole at %p was not reused: %p", at[n / 2], q);
  for (int i = 0; i < n; i++) munmap(at[i], 7 * MB); close(fd);
}
static int deep(int n) { volatile int a[1024]; a[0] = n; return n ? deep(n - 1) + a[0] - n : 0; }
static void moves(void) {
  size_t len = 64 * MB; char *p = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); for (size_t i = 0; i < len; i += 4096) *(size_t *)(p + i) = i ^ 0x5a5a;
  char *wall = mmap(p + len, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); long before = memfree(); double t = now();
  char *q = mremap(p, len, 4 * len, MREMAP_MAYMOVE); t = now() - t; long used = before - memfree(); CHECK(q != MAP_FAILED && q != p, "mremap: %d", errno); if (q == MAP_FAILED) return;
  size_t wrong = 0; for (size_t i = 0; i < len; i += 4096) wrong += *(size_t *)(q + i) != (i ^ 0x5a5a); CHECK(!wrong, "%zu pages wrong", wrong); CHECK(q[len] == 0 && q[4 * len - 1] == 0, "tail not zero"); q[4 * len - 1] = 1;
  printf("moved and grew 64 to 256 MB in %.2f ms, %ld MB used\n", t, used); CHECK(used < 16, "used %ld MB", used);
  unsigned char v; CHECK(mincore(p, 4096, &v) < 0 && errno == ENOMEM, "old range still mapped");
  /* Shared with a child: each side must keep its own data after a move. */
  pid_t pid = fork(); if (!pid) { char *r = mremap(q, len, 5 * len, MREMAP_MAYMOVE); if (r == MAP_FAILED) _exit(2); memset(r, 7, len); _exit(0); }
  int st; waitpid(pid, &st, 0); CHECK(!st, "child %x", st); wrong = 0; for (size_t i = 0; i < len; i += 4096) wrong += *(size_t *)(q + i) != (i ^ 0x5a5a); CHECK(!wrong, "the child changed %zu parent pages", wrong);
  munmap(q, 4 * len); munmap(wall, 4096);
}
int main(void) { setvbuf(stdout, 0, _IOLBF, 0); printf("%d-bit\n", (int)sizeof(long) * 8); if (sizeof(long) == 4) space(); CHECK(deep(1500) == 0, "stack"); moves(); return bad != 0; }
'''

INIT = r'''
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static int run(const char *p) { pid_t c = fork(); if (!c) { execl(p, p, (char *)0); _exit(99); } int st; waitpid(c, &st, 0); printf("%s: status %x\n", p, st); return st; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0); puts("MMAP32_BOOT: START");
  int bad = run("/bin/child32"); bad |= run("/bin/child64");
  puts(bad ? "MMAP32_BOOT: FAIL" : "MMAP32_BOOT: PASS"); sleep(1); reboot(RB_POWER_OFF); for (;;) pause();
}
'''


def setup(root):
    source = root.parent / 'child.c'
    source.write_text(CHILD)
    for bits in ('32', '64'):
        subprocess.run([shutil.which('gcc'), f'-m{bits}', '-O1', '-w', '-static',
                        str(source), '-o', str(root / f'bin/child{bits}')], check=True)


if __name__ == '__main__':
    run_probe('mmap32-boot', INIT, 'MMAP32_BOOT: PASS', setup=setup, timeout=120)
    print('PASS')
