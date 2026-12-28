#!/usr/bin/env python3
"""2 MB pages: growing heaps, policy files, fork sharing, partial release, swapping, speed."""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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
#define M2 (2ul << 20)
#define DIR_ "/sys/kernel/mm/transparent_hugepage/"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static char *get(const char *p) { static char b[4096]; int f = open(p, O_RDONLY), n = f < 0 ? -1 : read(f, b, 4095); close(f); b[n > 0 ? n : 0] = 0; return b; }
static int put(const char *p, const char *v) { int f = open(p, O_WRONLY | O_TRUNC), n = write(f, v, strlen(v)); close(f); return n; }
static long info(const char *k) { char *p = strstr(get("/proc/meminfo"), k); return p ? atol(p + strlen(k)) : -1; }
static uint8_t *area(size_t n, int advice) { uint8_t *p = mmap(0, n + M2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); p = (uint8_t *)(((uintptr_t)p + M2 - 1) & ~(M2 - 1)); CHECK(!madvise(p, n, advice), "madvise"); return p; }
/* Resident although only one byte was touched: a 2 MB page backs it. */
static int huge(uint8_t *p) { uint8_t v[512]; memset(v, 0, 512); mincore(p, M2, v); int n = 0; for (int i = 0; i < 512; i++) n += v[i] & 1; return n == 512; }
/* kB in 2 MB pages between p and p + n, from smaps. */
static long smaps_huge(uint8_t *p, size_t n) {
  FILE *f = fopen("/proc/self/smaps", "r"); char l[512]; unsigned long a = 0, b = 0, x, y; long kb = 0, v;
  while (f && fgets(l, sizeof l, f)) { if (sscanf(l, "%lx-%lx ", &x, &y) == 2) { a = x; b = y; } else if (sscanf(l, "AnonHugePages: %ld", &v) == 1 && a < (uintptr_t)p + n && b > (uintptr_t)p) kb += v; }
  if (f) fclose(f); return kb;
}
/* Memory in 1 MB steps, as Wine gives it to games. Returns the 2 MB pages. */
static long steps(void) {
  size_t n = 32ul << 20; uint8_t *r = mmap(0, n + 2 * M2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0), *p = (uint8_t *)(((uintptr_t)r + 2 * M2 - 1) & ~(M2 - 1));
  for (size_t i = 0; i < n; i += M2 / 2) { CHECK(!mprotect(p + i, M2 / 2, PROT_READ | PROT_WRITE), "commit"); for (size_t j = i; j < i + M2 / 2; j += 4096) *(uint64_t *)(p + j) = j + 1; }
  size_t wrong = 0; for (size_t j = 0; j < n; j += 4096) wrong += *(uint64_t *)(p + j) != j + 1; CHECK(!wrong, "steps: %zu pages wrong", wrong);
  long kb = smaps_huge(p, n); if (kb) usleep(600000); /* meminfo counts these every 500 ms */
  long all = info("AnonHugePages:"); CHECK(all >= kb, "meminfo %ld < smaps %ld", all, kb); munmap(r, n + 2 * M2); return kb / 2048;
}
static volatile int stop; static uint32_t *shared; static long lost;
static void *writer(void *arg) { long id = (long)arg; uint32_t mine[2048] = {0}; for (unsigned k = 0; !stop; k++) { unsigned i = (k * 2654435761u >> 7) % 2048; uint32_t *w = shared + i * 1024 + id; if (*w != mine[i]) __atomic_add_fetch(&lost, 1, __ATOMIC_RELAXED); *w = ++mine[i]; } return 0; }
static void growing(void) {
  long small = steps(); CHECK(small == 0, "a small program got %ld", small); size_t n = 400ul << 20; uint8_t *big = area(n, MADV_NOHUGEPAGE); memset(big, 1, n);
  /* Converting copies 2 MB inside a page fault, so the default mode leaves it out. */
  long normal = steps(); CHECK(normal == 0, "default mode converted %ld", normal);
  munmap(big, n); put(DIR_ "enabled", "always"); big = area(n, MADV_NOHUGEPAGE); memset(big, 1, n); /* now measured as large */
  long large = steps(); printf("1 MB steps: %ld of 16 regions in 2 MB pages, default mode %ld, small program %ld\n", large, normal, small); CHECK(large >= 12, "large program got only %ld", large);
  /* Threads write to regions while those are converted. One page is touched in
   * madvise mode first: an empty region would get its 2 MB page at once. */
  long converted = 0;
  for (int k = 0; k < 20; k++) { put(DIR_ "enabled", "madvise"); uint8_t *p = area(4 * M2, MADV_NORMAL); for (int i = 0; i < 4; i++) p[i * M2] = 7; put(DIR_ "enabled", "always"); shared = (uint32_t *)p; stop = 0; pthread_t t[3]; for (long i = 0; i < 3; i++) pthread_create(t + i, 0, writer, (void *)(i + 1)); for (size_t j = 0; j < 4 * M2; j += 4096) { p[j] = 7; if (j % 65536 == 0) usleep(20); } stop = 1; for (int i = 0; i < 3; i++) pthread_join(t[i], 0); converted += smaps_huge(p, 4 * M2) / 2048; munmap(p, 4 * M2); }
  put(DIR_ "enabled", "madvise"); printf("converted under writes: %ld of 80 (gives up when a page changes)\n", converted); CHECK(!lost, "%ld writes lost", lost); munmap(big, n);
}
static void policy(void) {
  CHECK(!strcmp(get(DIR_ "enabled"), "always [madvise] never\n"), "enabled: %s", get(DIR_ "enabled")); CHECK(atol(get(DIR_ "hpage_pmd_size")) == M2, "size");
  uint8_t *a = area(M2, MADV_HUGEPAGE), *b = area(M2, MADV_NORMAL); a[5] = b[5] = 1; CHECK(huge(a) && !huge(b), "madvise mode %d %d", huge(a), huge(b));
  a = area(128ul << 20, MADV_NORMAL); a[5] = 1; b = area(128ul << 20, MADV_NOHUGEPAGE); b[5] = 1; CHECK(huge(a) && !huge(b), "large heap %d %d", huge(a), huge(b)); munmap(a, 128ul << 20); munmap(b, 128ul << 20);
  CHECK(put(DIR_ "enabled", "never\n") > 0, "write never"); CHECK(strstr(get(DIR_ "enabled"), "[never]"), "never"); a = area(M2, MADV_HUGEPAGE); a[5] = 1; CHECK(!huge(a), "huge page in never mode");
  CHECK(put(DIR_ "enabled", "always") > 0, "write always"); CHECK(strstr(get(DIR_ "enabled"), "[always]"), "always"); b = area(M2, MADV_NORMAL); b[5] = 1; CHECK(huge(b), "no huge page in always mode");
  CHECK(put(DIR_ "enabled", "junk") < 0, "junk accepted"); put(DIR_ "enabled", "madvise");
}
static int all(uint8_t *p, size_t n, int v) { for (size_t i = 0; i < n; i += 512) if (p[i] != v) return 0; return 1; }
static void forks(void) {
  for (int k = 0; k < 24; k++) {
    int go[2], back[2]; pipe(go); pipe(back); uint8_t *p = area(M2, MADV_HUGEPAGE); memset(p, 'a', M2); CHECK(huge(p), "not huge"); char c;
    pid_t pid = fork();
    if (!pid) { int ok = 1; /* release or replace some parts, keep the others */
      if (k % 3 == 0) munmap(p, M2 / 2); else if (k % 3 == 1) madvise(p, 4096, MADV_DONTNEED); else p[0] = 'c';
      write(back[1], "r", 1); read(go[0], &c, 1); ok = all(p + M2 / 2, M2 / 2, 'a'); _exit(!ok); }
    read(back[0], &c, 1); if (k & 1) p[M2 - 1] = 'a'; memset(p, 'p', M2); write(go[1], "g", 1); int st; waitpid(pid, &st, 0); CHECK(!st, "round %d: the child saw the parent's writes", k); CHECK(all(p, M2, 'p'), "round %d: parent data", k);
    munmap(p, M2); close(go[0]); close(go[1]); close(back[0]); close(back[1]);
  }
}
static void release(void) {
  uint8_t *p = area(4 * M2, MADV_HUGEPAGE); memset(p, 'x', 4 * M2); CHECK(!madvise(p + M2, M2, MADV_DONTNEED), "release"); CHECK(all(p, M2, 'x') && all(p + 2 * M2, 2 * M2, 'x'), "neighbours"); CHECK(p[M2 + 9] == 0, "not zero"); p[M2 + 9] = 1; CHECK(huge(p + M2), "2 MB page did not come back");
  CHECK(!madvise(p + 2 * M2 + 8192, 4096, MADV_DONTNEED), "part"); CHECK(p[2 * M2 + 8192] == 0 && p[2 * M2 + 8191] == 'x' && p[2 * M2 + 12288] == 'x', "part contents"); munmap(p, 4 * M2);
}
static double chase(uint8_t *p, size_t n) { uint32_t x = 7; uint64_t s = 0; double t = now(); for (int i = 0; i < 20000000; i++) { x = x * 1664525 + 1013904223 + (s & 1); s += p[((uint64_t)x * n) >> 32]; } t = now() - t; return s ? 20e3 / t : 0; }
static void speed(void) { size_t n = 256ul << 20; for (int k = 0; k < 2; k++) { double r[2], f[2]; for (int h = 0; h < 2; h++) { uint8_t *p = area(n, h ? MADV_HUGEPAGE : MADV_NOHUGEPAGE); double t = now(); memset(p, 1, n); f[h] = now() - t; r[h] = chase(p, n); munmap(p, n); } printf("random reads %.0f -> %.0f M/s, filling 256 MB %.0f -> %.0f ms\n", r[0], r[1], f[0], f[1]); } }
static void swap(void) {
  long total = info("MemTotal:"), sw = info("SwapTotal:"); size_t n = ((size_t)total * 1024 / 100 * 115) & ~(M2 - 1); printf("memory %ld MB, swap %ld MB, using %zu MB\n", total >> 10, sw >> 10, n >> 20); if (sw <= 0) { CHECK(0, "no swap"); return; }
  uint8_t *p = area(n, MADV_HUGEPAGE); double t = now(); for (size_t i = 0; i < n; i += 4096) { uint64_t *q = (void *)(p + i); q[0] = i; q[100] = ~i; }
  printf("filled in %.0f ms, swap used %ld MB, free %ld MB\n", now() - t, (sw - info("SwapFree:")) >> 10, info("MemFree:") >> 10); size_t wrong = 0; for (int k = 0; k < 2; k++) for (size_t i = 0; i < n; i += 4096) { uint64_t *q = (void *)(p + i); wrong += q[0] != i || q[100] != ~i; } CHECK(!wrong, "%zu pages wrong", wrong); printf("checked at %.0f ms\n", now() - t); munmap(p, n);
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0); mount("s", "/sys", "sysfs", 0, 0); puts("HUGE_PAGES_BOOT: START"); long before = info("MemFree:");
  growing(); printf("growing bad=%d\n", bad); policy(); printf("policy bad=%d\n", bad); forks(); printf("forks bad=%d\n", bad); release(); printf("release bad=%d\n", bad); speed(); long after = info("MemFree:"); swap(); printf("swap bad=%d, free %ld -> %ld -> %ld MB\n", bad, before >> 10, after >> 10, info("MemFree:") >> 10);
  puts(bad ? "HUGE_PAGES_BOOT: FAIL" : "HUGE_PAGES_BOOT: PASS"); sleep(1); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('huge-pages-boot', INIT, 'HUGE_PAGES_BOOT: PASS', timeout=120)
    print('PASS')
