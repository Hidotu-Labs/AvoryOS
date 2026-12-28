#!/usr/bin/env python3
"""Boot check for direct tmpfs read/write and the growing file-fault window.

Data must survive holes, bad buffers, concurrent truncation, appends and
self-overlapping copies, and a large fault window must stay inside its mapping.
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
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (__atomic_fetch_add(&bad, 1, 0) < 30) { printf("FAILED " __VA_ARGS__); puts(""); } } } while (0)
#define PG 4096ul
static uint8_t pat(size_t i, unsigned g) { return (uint8_t)(i * 31 + (i >> 8) * 7 + (i >> 16) + g * 101 + 1); }
static uint8_t a[2 << 20], b[2 << 20], ref[2 << 20];
static unsigned rnd(unsigned *s) { *s = *s * 1664525u + 1013904223u; return *s >> 4; }
static int file(const char *p) { int f = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600); CHECK(f >= 0, "open %s", p); return f; }
/* Random reads, writes and truncates against an in-memory copy. */
static void model(const char *path) {
  int f = file(path); size_t len = 0, cap = 1 << 20; unsigned s = 5; memset(ref, 0, sizeof ref);
  uint8_t *priv = NULL;
  for (int k = 0; k < 6000 && !bad; k++) {
    size_t at = rnd(&s) % cap, n = rnd(&s) % (k % 7 ? 9000 : 200000), skew = rnd(&s) % 64; if (at + n > cap) n = cap - at;
    switch (rnd(&s) % 8) {
    case 0: case 1: case 2: for (size_t i = 0; i < n; i++) a[skew + i] = pat(at + i, k); CHECK(pwrite(f, a + skew, n, at) == (ssize_t)n, "write %d", k);
      if (n) { memcpy(ref + at, a + skew, n); if (at + n > len) len = at + n; } break;
    case 3: at = rnd(&s) % cap; CHECK(!ftruncate(f, at), "truncate"); if (at < len) memset(ref + at, 0, len - at); len = at; break;
    case 4: if (priv) { munmap(priv, cap); priv = NULL; } else { priv = mmap(0, cap, PROT_READ, MAP_PRIVATE, f, 0); CHECK(priv != MAP_FAILED, "map"); for (size_t i = 0; i < len; i += PG) CHECK(priv[i] == ref[i], "private map %d at %zu", k, i); } break;
    default: { size_t want = at >= len ? 0 : at + n > len ? len - at : n; memset(b, 0xee, skew + n + 1); ssize_t r = pread(f, b + skew, n, at); CHECK(r == (ssize_t)want, "read %d: %zd not %zu", k, r, want); CHECK(!memcmp(b + skew, ref + at, want) && b[skew + want] == 0xee, "read data %d", k); } }
    struct stat st; fstat(f, &st); CHECK((size_t)st.st_size == len, "size %d", k); }
  if (priv) munmap(priv, cap); close(f); unlink(path);
}
static void edges(const char *path) {
  int f = file(path); for (size_t i = 0; i < sizeof a; i++) a[i] = pat(i, 1); CHECK(write(f, a, sizeof a) == sizeof a, "fill");
  uint8_t *m = mmap(0, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); munmap(m + 2 * PG, 2 * PG);
  /* A buffer that runs into unmapped memory: short count or EFAULT, right data. */
  ssize_t r = pread(f, m + PG + 100, 3 * PG, 50); CHECK((r == -1 && errno == EFAULT) || (r >= 0 && r <= (ssize_t)PG - 100 && !memcmp(m + PG + 100, a + 50, r)), "read into hole %zd", r);
  CHECK(pread(f, m + 2 * PG, 100, 0) == -1 && errno == EFAULT, "read bad buffer"); CHECK(pwrite(f, m + 2 * PG, 100, 0) == -1 && errno == EFAULT, "write bad buffer");
  memset(m, 9, 2 * PG); r = pwrite(f, m + PG, 2 * PG, 8 * PG); CHECK((r == -1 && errno == EFAULT) || (r >= 0 && r <= (ssize_t)PG), "write from hole %zd", r);
  CHECK(pread(f, b, PG, 9 * PG) == PG && !memcmp(b, a + 9 * PG, PG), "bytes past a failed write changed"); CHECK(pread(f, b, 100, 0) == 100 && !memcmp(b, a, 100), "failed write changed data");
  uint8_t *ro = mmap(0, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CHECK(pread(f, ro, 64, 0) == -1 && errno == EFAULT, "read into read-only page");
  /* The buffer is a shared map of the very same file. */
  pwrite(f, a, sizeof a, 0); uint8_t *s = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0); CHECK(s != MAP_FAILED, "shared map");
  CHECK(pwrite(f, s, 512 << 10, 1 << 20) == 512 << 10, "write from own map"); CHECK(pread(f, b, 512 << 10, 1 << 20) == 512 << 10 && !memcmp(b, a, 512 << 10), "own map data"); CHECK(pread(f, s, 64 << 10, 256 << 10) == 64 << 10 && !memcmp(s, a + (256 << 10), 64 << 10), "read into own map");
  munmap(s, 1 << 20); struct iovec v[3] = {{b, 5}, {b + 100, 9000}, {b + 10000, 3}}; lseek(f, 1 << 20, 0); CHECK(readv(f, v, 3) == 9008 && b[100] == a[5] && b[10000] == a[9005], "readv");
  CHECK(lseek(f, 0, SEEK_CUR) == (1 << 20) + 9008, "offset"); CHECK(!ftruncate(f, 0) && pwrite(f, "z", 1, 100000) == 1 && pread(f, b, 100001, 0) == 100001, "sparse"); for (int i = 0; i < 100000; i++) if (b[i]) { CHECK(0, "hole byte %d", i); break; }
  close(f); unlink(path);
}
static const char *tp; static volatile int stop;
static void *trunc_thread(void *x) { (void)x; int f = open(tp, O_RDWR); unsigned s = 3; while (!stop) { ftruncate(f, rnd(&s) % 400000); ftruncate(f, 400000); } close(f); return 0; }
static void *io_thread(void *x) { unsigned s = (uintptr_t)x; int f = open(tp, O_RDWR); uint8_t *q = malloc(100000); while (!stop) { size_t at = rnd(&s) % 300000, n = rnd(&s) % 100000; if (rnd(&s) & 1) { memset(q, 0x5a, n); pwrite(f, q, n, at); } else { ssize_t r = pread(f, q, n, at); for (ssize_t i = 0; i < r; i++) if (q[i] && q[i] != 0x5a) { CHECK(0, "foreign byte %02x", q[i]); break; } } } free(q); close(f); return 0; }
static void *churn(void *x) { (void)x; while (!stop) { uint8_t *m = mmap(0, 2 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); memset(m, 0xc3, 2 << 20); for (size_t i = 0; i < 2 << 20; i += 512) if (m[i] != 0xc3) { CHECK(0, "write reached a freed page: %02x", m[i]); break; } munmap(m, 2 << 20); } return 0; }
static void races(const char *path) {
  tp = path; close(file(path)); pthread_t t[4]; stop = 0; pthread_create(&t[0], 0, trunc_thread, 0); pthread_create(&t[1], 0, io_thread, (void *)7); pthread_create(&t[2], 0, io_thread, (void *)9); pthread_create(&t[3], 0, churn, 0);
  sleep(6); stop = 1; for (int i = 0; i < 4; i++) pthread_join(t[i], 0); unlink(path);
  int f = file(path); pid_t c[4]; for (int i = 0; i < 4; i++) if (!(c[i] = fork())) { int g = open(path, O_WRONLY | O_APPEND); uint32_t r[300]; for (int j = 0; j < 300; j++) r[j] = i; for (int k = 0; k < 2000; k++) if (write(g, r, sizeof r) != sizeof r) _exit(1); _exit(0); }
  int st; for (int i = 0; i < 4; i++) { waitpid(c[i], &st, 0); CHECK(!st, "appender"); } uint32_t r[300]; int seen[4] = {0}; while (read(f, r, sizeof r) == sizeof r) { CHECK(r[0] < 4, "append tag"); if (r[0] < 4) seen[r[0]]++; for (int j = 1; j < 300; j++) if (r[j] != r[0]) { CHECK(0, "append mixed"); break; } } for (int i = 0; i < 4; i++) CHECK(seen[i] == 2000, "appends %d", seen[i]); close(f); unlink(path);
}
/* Sequential faults reach the 1 MB window; it must stop at every boundary. */
static void windows(const char *path) {
  int f = file(path); size_t n = 6u << 20; uint8_t *d = malloc(n); for (size_t i = 0; i < n; i++) d[i] = pat(i, 3); CHECK(write(f, d, n) == (ssize_t)n, "window file"); CHECK(write(f, d, 100) == 100, "tail"); fsync(f);
  for (int prot = 0; prot < 2; prot++) for (int r = 0; r < 20; r++) {
    uint8_t *m = mmap(0, n + PG, PROT_READ | (prot ? PROT_WRITE : 0), MAP_PRIVATE, f, 0); size_t h = (2 + r % 3) * (1u << 20) + r * PG;
    uint8_t *z = mmap(m + h, 40 * PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); mmap(m + h + 60 * PG, 30 * PG, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, PG);
    for (size_t i = 0; i < n; i += PG) { size_t src = i; int zero = i >= h && i < h + 40 * PG; if (i >= h + 60 * PG && i < h + 90 * PG) src = i - h - 60 * PG + PG; if (m[i + 77] != (zero ? 0 : d[src + 77])) { CHECK(0, "window prot %d round %d page %zu", prot, r, i / PG); break; }
      if (prot && !zero && i % (5 * PG) == 0 && !(i >= h + 60 * PG && i < h + 90 * PG)) m[i + 77] ^= 0xff; }
    CHECK(m[n + 99] == d[99] && m[n + 100] == 0, "tail page"); (void)z; munmap(m, n + PG); }
  CHECK(pread(f, a, 1 << 20, 0) == 1 << 20 && !memcmp(a, d, 1 << 20), "private writes reached the file"); free(d); close(f); unlink(path);
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("CACHED_IO_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/tmp", 0755); mount("t", "/tmp", "tmpfs", 0, 0);
  pid_t k = fork(); if (!k) { model("/tmp/m"); printf("tmpfs model bad=%d\n", bad); model("/m"); printf("ext4 model bad=%d\n", bad); edges("/tmp/e"); printf("edges bad=%d\n", bad); races("/tmp/r"); printf("races bad=%d\n", bad); windows("/w"); windows("/tmp/w"); printf("windows bad=%d\n", bad); _exit(bad != 0); }
  int st = 1; waitpid(k, &st, 0); if (st) printf("status %x\n", st);
  puts(st ? "CACHED_IO_BOOT: FAIL" : "CACHED_IO_BOOT: PASS"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('cached-io-boot', INIT, 'CACHED_IO_BOOT: PASS',
              filesystem='ext4', timeout=80, prepare_disk=prepare_disk)
    print('PASS')
