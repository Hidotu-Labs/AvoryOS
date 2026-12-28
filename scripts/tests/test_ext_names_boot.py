#!/usr/bin/env python3
"""Several names of one ext2/ext4 file must show one set of data.

Each name has its own node and page cache in the kernel. Writes, mappings,
truncates and appends through one name are checked through the other, also
while both are in use, and once more after a remount reads the disk."""

import subprocess
import sys

from boot_probe import ROOT, run_probe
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
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PG 4096
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static uint8_t b[1 << 18], r[1 << 18];
static int two(int f[2]) { unlink("/n1"); unlink("/n2"); f[0] = open("/n1", O_RDWR | O_CREAT | O_TRUNC, 0644); int e = link("/n1", "/n2"); f[1] = open("/n2", O_RDWR); return !e && f[0] >= 0 && f[1] >= 0; }
static int at(int f, off_t o) { uint8_t c; return pread(f, &c, 1, o) == 1 ? c : -1; }
static void put(int f, int c, size_t n, off_t o) { memset(b, c, n); CHECK(pwrite(f, b, n, o) == (ssize_t)n, "pwrite %d", errno); }
static void basics(void) {
  int f[2]; CHECK(two(f), "setup"); put(f[0], 'A', 2 * PG, 0);
  CHECK(at(f[1], 0) == 'A' && at(f[1], PG) == 'A', "first read"); put(f[1], 'B', PG, 0); CHECK(at(f[0], 0) == 'B' && at(f[0], PG) == 'A', "overwrite");
  put(f[0], 'C', 10, 100); CHECK(at(f[1], 99) == 'B' && at(f[1], 100) == 'C' && at(f[1], 110) == 'B', "small write");
  put(f[1], 'D', 100, 2 * PG); CHECK(at(f[0], 2 * PG + 99) == 'D' && at(f[0], 2 * PG + 100) == -1, "growth");
  put(f[0], 'E', 50, 2 * PG + 100); CHECK(at(f[1], 2 * PG + 149) == 'E' && at(f[1], 2 * PG + 150) == -1, "growth in the last page");
  CHECK(!ftruncate(f[1], 100), "truncate"); CHECK(at(f[0], 99) == 'B' && at(f[0], 100) == -1, "shrink");
  CHECK(!ftruncate(f[0], 3 * PG), "grow"); CHECK(at(f[1], 100) == 0 && at(f[1], PG) == 0 && at(f[1], 3 * PG - 1) == 0, "old data after shrink and grow");
  /* Mapped through one name, written through the other, both directions. */
  uint8_t *m = mmap(0, 3 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, f[0], 0); CHECK(m[0] == 'B', "map"); (void)*(volatile uint8_t *)&m[PG];
  put(f[1], 'F', PG, 0); CHECK(m[0] == 'F' && m[PG - 1] == 'F', "mapping sees the write"); m[1] = 'G'; put(f[1], 'H', 1, 0); CHECK(m[0] == 'H' && m[1] == 'G', "both changes");
  CHECK(!msync(m, 3 * PG, MS_SYNC), "msync"); CHECK(at(f[1], 0) == 'H' && at(f[1], 1) == 'G' && at(f[1], 2) == 'F', "after msync %c%c%c", at(f[1], 0), at(f[1], 1), at(f[1], 2));
  munmap(m, 3 * PG); close(f[0]); close(f[1]); int g = open("/n1", O_RDONLY); CHECK(at(g, 0) == 'H' && at(g, 1) == 'G' && at(g, 2) == 'F', "after close"); close(g);
}
static uint8_t model[600000];
static void random_ops(unsigned seed) {
  int f[2]; CHECK(two(f), "setup"); size_t len = 0; memset(model, 0, sizeof model); srand(seed); double n = 0;
  for (int k = 0; k < 2500 && bad < 20; k++, n++) {
    int w = rand() & 1, op = rand() % 10; size_t o = rand() % 400000, l = 1 + rand() % (rand() % 4 ? 9000 : 150000); if (rand() & 1) o &= ~4095u; if (rand() % 3 == 0) l = (l + 4095) & ~4095u;
    if (op < 4) { if (o > len) o = len; for (size_t i = 0; i < l; i++) b[i] = rand() >> 7; CHECK(pwrite(f[w], b, l, o) == (ssize_t)l, "write"); memcpy(model + o, b, l); if (o + l > len) len = o + l; }
    else if (op == 4) { CHECK(!ftruncate(f[w], o), "truncate"); if (o < len) memset(model + o, 0, len - o); len = o; }
    else { ssize_t want = o >= len ? 0 : len - o < l ? len - o : l; ssize_t got = pread(f[w], r, l, o); CHECK(got == want && !memcmp(r, model + o, want), "seed %u op %d name %d read %zu+%zu got %zd want %zd", seed, k, w, o, l, got, want); }
  }
  char name[32]; snprintf(name, 32, "/model%u", seed); int g = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(write(g, model, len) == (ssize_t)len, "model"); close(g); snprintf(name, 32, "/file%u", seed); rename("/n1", name); close(f[0]); close(f[1]);
}
/* Writers use both names at once, each on its own stripe, readers check that a
 * stripe never goes back to an older value. */
static volatile int stop; static int sf[2];
static volatile uint32_t done[4];
static void *stripe_writer(void *x) { int id = (long)x; static __thread uint32_t p[PG / 4]; for (uint32_t v = 1; !stop; v++) { for (int i = 0; i < PG / 4; i++) p[i] = v; if (pwrite(sf[id & 1], p, PG, (off_t)id * PG) != PG) { CHECK(0, "stripe write"); break; } done[id] = v; } return 0; }
static void *stripe_reader(void *x) { int me = (long)x; static __thread uint32_t p[PG / 4]; for (unsigned k = 0; !stop; k++) { int id = k & 3; uint32_t before = done[id]; if (pread(sf[me], p, PG, (off_t)id * PG) != PG) { CHECK(0, "stripe read"); break; } if (p[0] < before || p[PG / 4 - 1] < before) { CHECK(0, "name %d stripe %d went back: %u %u < %u", me, id, p[0], p[PG / 4 - 1], before); break; } } return 0; }
static void stripes(void) {
  CHECK(two(sf), "setup"); put(sf[0], 0, 4 * PG, 0); pthread_t t[6]; for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, stripe_writer, (void *)i); for (long i = 0; i < 2; i++) pthread_create(&t[4 + i], 0, stripe_reader, (void *)i);
  sleep(6); stop = 1; for (int i = 0; i < 6; i++) pthread_join(t[i], 0); for (int n = 0; n < 2; n++) for (int id = 0; id < 4; id++) { uint32_t v; pread(sf[n], &v, 4, (off_t)id * PG); CHECK(v == done[id], "final stripe %d", id); }
  printf("stripe writes %u %u %u %u\n", done[0], done[1], done[2], done[3]); close(sf[0]); close(sf[1]);
}
/* Names come and go while the file is written: the list of nodes must follow. */
static void churn(void) {
  int f[2]; CHECK(two(f), "setup"); pid_t c = fork(); if (!c) { for (;;) { int g = open("/n2", O_RDONLY); if (g >= 0) { (void)at(g, 0); close(g); } unlink("/n3"); link("/n1", "/n3"); g = open("/n3", O_RDONLY); if (g >= 0) { (void)at(g, 0); close(g); } } }
  time_t end = time(0) + 5; unsigned k = 0; for (; time(0) < end; k++) { put(f[0], 'a' + k % 26, 300, (k * 300) % 60000); int g = open("/n2", O_RDONLY); int v = at(g, (k * 300) % 60000); CHECK(v == (int)('a' + k % 26), "churn %u: %d", k, v); close(g); } kill(c, 9); waitpid(c, 0, 0); printf("churn rounds %u\n", k); close(f[0]); close(f[1]);
}
/* Both names extend the file at once: neither may keep a size that is too small. */
static pthread_barrier_t gate; static int rounds_left;
static void *grower(void *x) { long me = (long)x; static __thread uint8_t p[PG]; memset(p, 1 + me, PG); for (int k = 0; k < rounds_left; k++) { pthread_barrier_wait(&gate); for (int i = 0; i < 2; i++) if (pwrite(sf[me], p, PG, (off_t)(i * 2 + me) * PG) != PG) CHECK(0, "grow write"); pthread_barrier_wait(&gate); pthread_barrier_wait(&gate); } return 0; }
static void growth(void) {
  CHECK(two(sf), "setup"); rounds_left = 1500; pthread_barrier_init(&gate, 0, 3); pthread_t t[2]; for (long i = 0; i < 2; i++) pthread_create(&t[i], 0, grower, (void *)i);
  for (int k = 0; k < rounds_left; k++) { pthread_barrier_wait(&gate); pthread_barrier_wait(&gate); for (int n = 0; n < 2; n++) for (int i = 0; i < 4; i++) { int v = at(sf[n], (off_t)i * PG + 5); CHECK(v == 1 + i % 2, "growth round %d name %d block %d: %d", k, n, i, v); } CHECK(!ftruncate(sf[k & 1], 0), "empty"); CHECK(at(sf[~k & 1], 0) == -1, "not empty"); pthread_barrier_wait(&gate); }
  for (int i = 0; i < 2; i++) pthread_join(t[i], 0); close(sf[0]); close(sf[1]); unlink("/n1"); unlink("/n2");
}
/* Cut a sparse-ish file at every kind of block boundary; all space comes back. */
static void cuts(void) {
  static const off_t at_[] = {70000000, 67383296, 67383297, 5000001, 274432, 274433, 268 * 1024, 12289, 12288, 12287, 4096, 1000, 1, 0}; struct statfs s0, s1; int f = open("/cuts", O_RDWR | O_CREAT | O_TRUNC, 0644); sync(); statfs("/", &s0);
  for (int k = 0; k < (int)(sizeof at_ / sizeof *at_); k++) { off_t top = 70500000, cut = at_[k]; for (off_t o = 0; o < top; o += o < 400000 ? 8000 : 1700000) put(f, 'z', 8000, o); put(f, 'z', 8000, cut > 4000 ? cut - 4000 : 0); struct stat a_, z_; fstat(f, &a_);
    CHECK(!ftruncate(f, cut), "cut at %ld", (long)cut); fstat(f, &z_); CHECK(z_.st_size == cut && z_.st_blocks <= a_.st_blocks, "stat after cut %ld", (long)cut); if (cut) CHECK(at(f, cut - 1) == 'z', "kept byte at %ld", (long)cut); CHECK(at(f, cut) == -1, "end at %ld", (long)cut); CHECK(!ftruncate(f, top + 9000), "grow");
    for (off_t o = cut; o < top + 9000; o += o < cut + 300000 ? 911 : 340000) { int v = at(f, o); if (v) { CHECK(0, "cut %ld shows %d at %ld", (long)cut, v, (long)o); break; } } CHECK(!ftruncate(f, 0), "empty"); fstat(f, &z_); CHECK(z_.st_blocks == 0, "blocks left %ld", (long)z_.st_blocks); }
  sync(); statfs("/", &s1); CHECK(s0.f_bfree == s1.f_bfree, "free blocks %ld -> %ld", (long)s0.f_bfree, (long)s1.f_bfree); close(f); unlink("/cuts");
}
static void on_disk(void) { /* cached and stored data must be the same */
  sync(); int d = open("/proc/sys/vm/drop_caches", O_WRONLY); if (d >= 0) { write(d, "3", 1); close(d); }
  for (int s = 1; s <= 3; s++) { char x[32], y[32]; snprintf(x, 32, "/file%d", s); snprintf(y, 32, "/model%d", s); int p = open(x, O_RDONLY), q = open(y, O_RDONLY); struct stat u, v; fstat(p, &u); fstat(q, &v); CHECK(u.st_size == v.st_size, "size %ld %ld", (long)u.st_size, (long)v.st_size);
    for (off_t o = 0; o < v.st_size; o += sizeof b) { ssize_t n = pread(p, b, sizeof b, o), k = pread(q, r, sizeof r, o); if (n != k || memcmp(b, r, n)) { CHECK(0, "stored data %d at %ld", s, (long)o); break; } } close(p); close(q); }
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("EXT_NAMES_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0);
  basics(); printf("basics bad=%d\n", bad); cuts(); printf("cuts bad=%d\n", bad); for (int s = 1; s <= 3; s++) random_ops(s); printf("random bad=%d\n", bad); stripes(); printf("stripes bad=%d\n", bad); churn(); printf("churn bad=%d\n", bad); growth(); printf("growth bad=%d\n", bad); on_disk();
  sleep(1); printf("%s bad=%d\n", bad ? "EXT_NAMES_BOOT: FAIL" : "EXT_NAMES_BOOT: PASS", bad); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    for fs in sys.argv[1:] or ('ext4', 'ext3', 'ext2'):
        run_probe(f'ext-names-{fs}', INIT, 'EXT_NAMES_BOOT: PASS', filesystem=fs,
                  timeout=80, disk_mib=256,
                  prepare_disk=prepare_disk if fs == 'ext4' else None)
        disk = ROOT / f'build/ext-names-{fs}/root.img'
        fsck = subprocess.run(['e2fsck', '-fn', disk], capture_output=True, text=True)
        if fsck.returncode:
            raise SystemExit(f'{fs}: e2fsck rc={fsck.returncode}\n{fsck.stdout[-1500:]}')
    print('PASS')
