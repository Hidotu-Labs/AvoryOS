#!/usr/bin/env python3
"""Boot check for gathered munmap and run-based fork sharing.

Contents must survive every mix of partial unmap, fork, exit and copy-on-write,
freed frames must never be visible through a stale translation, and all memory
must come back afterwards.
"""
from boot_probe import run_probe
from test_file_fault_cluster_boot import prepare_disk

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define P 4096ul
#define MB (1ul << 20)
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED " __VA_ARGS__); puts(""); } } } while (0)
#define W(m, i) (*(volatile uint64_t *)((m) + (i) * P + 16))
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static char *anon(size_t n) { char *m = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (m == MAP_FAILED) { puts("FAILED mmap"); bad++; _exit(1); } return m; }
static void fill(char *m, uint64_t n, uint64_t k) { for (uint64_t i = 0; i < n; i++) W(m, i) = i * 31 + k; }
static void verify(char *m, uint64_t a, uint64_t n, uint64_t k, const char *w) {
  for (uint64_t i = a; i < n; i++) CHECK(W(m, i) == i * 31 + k, "%s page %lu = %lx", w, (unsigned long)i, (unsigned long)W(m, i)); }
static int faults(volatile char *p) { pid_t c = fork(); if (!c) { (void)*p; _exit(0); }
  int st = 0; waitpid(c, &st, 0); return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV; }
static void reap(pid_t c, const char *w) { int st = -1; errno = 0; pid_t r = waitpid(c, &st, 0); CHECK(r == c && !st, "%s status %x waitpid %d errno %d", w, st, r, errno); }
static long freekb(void) { static char b[4096]; int f = open("/proc/meminfo", O_RDONLY); int n = read(f, b, sizeof b - 1); close(f);
  b[n > 0 ? n : 0] = 0; char *p = strstr(b, "MemFree:"); return p ? atol(p + 8) : -1; }
static volatile int stop;
/* Keeps translations of the whole range live on another CPU. A page may read
 * as its own value or fault away with the mapping, never as someone else's. */
static char *shared_m; static volatile long phase;
static void *toucher(void *arg) { uint64_t s = 0; long id = (long)arg;
  while (!stop) { long ph = __atomic_load_n(&phase, __ATOMIC_ACQUIRE); if (ph & 1) continue;
    for (uint64_t i = id; i < 512; i += 3) { s = W(shared_m, i); if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != ph) break;
      CHECK(s == i * 31 + 5, "threaded page %lu = %lx", (unsigned long)i, (unsigned long)s); } } return 0; }
static void *mapper(void *arg) { unsigned s = (long)arg + 1; uint64_t k = (uint64_t)(long)arg << 32;
  while (!stop) { uint64_t n = 65 + rand_r(&s) % 1500; k = (k >> 32 << 32) + rand_r(&s); char *m = anon(n * P); fill(m, n, k); verify(m, 0, n, k, "mapper");
    uint64_t cut = rand_r(&s) % n; munmap(m, cut * P + P); verify(m, cut + 1, n, k, "mapper tail"); if (cut + 1 < n) munmap(m + (cut + 1) * P, (n - cut - 1) * P); } return 0; }
static void rounds(void) {
  uint64_t n = 5000; char *m = anon(n * P); fill(m, n, 1);
  /* Holes, unaligned edges and spans crossing 2 MB tables. */
  munmap(m + 100 * P, 1 * P); munmap(m + 700 * P, 65 * P); munmap(m + 1111 * P, 1500 * P); munmap(m + 90 * P, 30 * P);
  verify(m, 0, 90, 1, "low"); verify(m, 120, 700, 1, "mid"); verify(m, 765, 1111, 1, "mid2"); verify(m, 2611, n, 1, "high");
  CHECK(faults(m + 90 * P) && faults(m + 119 * P) && faults(m + 700 * P) && faults(m + 764 * P) && faults(m + 1111 * P) && faults(m + 2610 * P), "unmapped page readable");
  /* Children share, write their half, unmap in pieces and exit. */
  pid_t c[4];
  for (int k = 0; k < 4; k++) if (!(c[k] = fork())) { verify(m, 2611, n, 1, "child sees parent");
      for (uint64_t i = 2611 + k; i < n; i += 4) W(m, i) = i * 31 + 100 + k;
      if (k & 1) munmap(m + 3000 * P, 1000 * P);
      for (uint64_t i = 2611; i < n; i++) if (!((k & 1) && i >= 3000 && i < 4000))
          CHECK(W(m, i) == i * 31 + ((i - 2611) % 4 == (uint64_t)k ? 100 + k : 1), "child %d page %lu", k, (unsigned long)i);
      pid_t g = fork(); if (!g) { munmap(m, n * P); _exit(bad != 0); } reap(g, "grandchild"); _exit(bad != 0); }
  for (uint64_t i = 2611; i < n; i += 2) W(m, i) = i * 31 + 1;
  for (int k = 0; k < 4; k++) reap(c[k], "child");
  verify(m, 2611, n, 1, "parent after children"); munmap(m, n * P);
  /* Child outlives the parent's unmap; the frames must stay its own. */
  m = anon(1000 * P); fill(m, 1000, 9); int pp[2]; CHECK(!pipe(pp), "pipe"); pid_t k = fork();
  if (!k) { char x; close(pp[1]); read(pp[0], &x, 1); verify(m, 0, 1000, 9, "survivor"); _exit(bad != 0); }
  close(pp[0]); munmap(m, 1000 * P); char *o = anon(4000 * P); fill(o, 4000, 77); close(pp[1]); reap(k, "survivor"); verify(o, 0, 4000, 77, "reused"); munmap(o, 4000 * P);
  /* 2 MB pages, whole and cut in the middle. */
  m = anon(10 * MB); madvise(m, 10 * MB, MADV_HUGEPAGE); fill(m, 2560, 3);
  k = fork(); if (!k) { verify(m, 0, 2560, 3, "huge child"); munmap(m + 3 * MB + P, 3 * MB); verify(m, 0, 769, 3, "huge cut"); verify(m, 1537, 2560, 3, "huge cut tail"); _exit(bad != 0); }
  reap(k, "huge child"); verify(m, 0, 2560, 3, "huge parent"); munmap(m + MB, 5 * MB); verify(m, 0, 256, 3, "huge head"); verify(m, 1536, 2560, 3, "huge tail"); munmap(m, 10 * MB);
  /* Reads of untouched memory share the zero page. */
  m = anon(300 * P); for (int i = 0; i < 300; i++) CHECK(!W(m, i), "zero page"); W(m, 7) = 1; k = fork();
  if (!k) { CHECK(!W(m, 8) && W(m, 7) == 1, "zero child"); _exit(bad != 0); } reap(k, "zero child"); munmap(m, 300 * P);
  /* Shared anonymous, shared file and private file ranges in one unmap. */
  char *z = anon(900 * P); int f = open("/root/shared", O_CREAT | O_TRUNC | O_RDWR, 0600); CHECK(!ftruncate(f, 300 * P), "truncate");
  mmap(z + 200 * P, 300 * P, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, f, 0); mmap(z + 600 * P, 200 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, f, 0);
  fill(z, 600, 4); k = fork(); if (!k) { W(z, 250) = 1234; W(z, 10) = 1234; _exit(0); } reap(k, "mixed child");
  CHECK(W(z, 250) == 1234 && W(z, 10) == 314, "shared or private write went the wrong way"); for (int i = 600; i < 800; i++) W(z, i) = 1;
  munmap(z, 900 * P); uint64_t v; for (uint64_t i = 0; i < 300; i++) { v = 0; pread(f, &v, 8, i * P + 16); CHECK(v == (i == 50 ? 1234 : (i + 200) * 31 + 4), "file page %lu", (unsigned long)i); } close(f);
  /* The program break shrinks through the same code. */
  uint64_t b0 = syscall(SYS_brk, 0); b0 = (b0 + P - 1) & ~(P - 1); char *b = (char *)b0;
  CHECK((uint64_t)syscall(SYS_brk, b0 + 3000 * P) == b0 + 3000 * P, "brk grow"); fill(b, 3000, 6);
  CHECK((uint64_t)syscall(SYS_brk, b0 + 1000 * P) == b0 + 1000 * P, "brk shrink"); verify(b, 0, 1000, 6, "brk"); CHECK(faults(b + 1500 * P), "freed brk page readable"); syscall(SYS_brk, b0);
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); pid_t body = fork();
  if (body) { int st = 0; while (waitpid(body, &st, 0) != body); if (st) printf("body status %x\n", st); sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
  puts("UNMAP_FORK_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0);
  rounds(); sleep(1); long before = freekb();
  for (int i = 0; i < 25 && !bad; i++) rounds();
  /* Threads of one address space: live translations against unmap and reuse. */
  pthread_t t[5]; shared_m = anon(512 * P); fill(shared_m, 512, 5); char *home = shared_m;
  for (long i = 0; i < 2; i++) pthread_create(&t[i], 0, toucher, (void *)i);
  for (long i = 2; i < 5; i++) pthread_create(&t[i], 0, mapper, (void *)i);
  double end = now() + 8e6; long loops = 0;
  while (now() < end && !bad) { pid_t c = fork(); if (!c) { verify(home, 0, 512, 5, "threaded child"); _exit(bad != 0); } reap(c, "threaded child"); loops++; }
  stop = 1; for (int i = 0; i < 5; i++) pthread_join(t[i], 0); munmap(home, 512 * P);
  sleep(2); long after = freekb(); CHECK(before > 0 && before - after < 8192, "leak: free %ld kB before, %ld kB after", before, after);
  char *m = anon(256 * MB); for (size_t i = 0; i < 256 * MB; i += P) m[i] = 1; double s = now(); munmap(m, 256 * MB); double u = now() - s;
  m = anon(64 * MB); for (size_t i = 0; i < 64 * MB; i += P) m[i] = 1; double best = 1e9;
  for (int i = 0; i < 50; i++) { s = now(); pid_t c = fork(); if (!c) _exit(0); waitpid(c, 0, 0); s = now() - s; if (s < best) best = s; }
  printf("munmap256=%.0fus fork64=%.0fus loops=%ld free=%ld->%ld bad=%d\n", u, best, loops, before, after, bad);
  puts(bad ? "UNMAP_FORK_BOOT: FAIL" : "UNMAP_FORK_BOOT: PASS"); return bad != 0;
}
'''


if __name__ == '__main__':
    run_probe('unmap-fork-boot', INIT, 'UNMAP_FORK_BOOT: PASS',
              filesystem='ext4', timeout=90, prepare_disk=prepare_disk)
    print('PASS')
