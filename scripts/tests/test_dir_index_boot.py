#!/usr/bin/env python3
"""ext2/ext4 name lookups against a model, and what an absent name costs.

Usage: test_dir_index_boot.py [ext4|ext2 ...]   (default: both)"""
import subprocess
import sys

from boot_probe import ROOT, run_probe
from test_file_fault_cluster_boot import prepare_disk

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static int there(const char *p) { struct stat s; return !stat(p, &s); }
static void touch(const char *p) { int f = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644); CHECK(f >= 0, "create %s: %d", p, errno); close(f); }
static void drop(void) { sync(); int d = open("/proc/sys/vm/drop_caches", O_WRONLY); if (d >= 0) { write(d, "2", 1); close(d); } }
static void cost(int n) {
  char p[96]; snprintf(p, 96, "/big%d", n); mkdir(p, 0755);
  double t = now(); for (int i = 0; i < n; i++) { snprintf(p, 96, "/big%d/libsomething-%05d.so.1", n, i); touch(p); } double make = (now() - t) / n;
  t = now(); int seen = 0; for (int i = 0; i < 3000; i++) { snprintf(p, 96, "/big%d/libabsent-%05d.so.1", n, i); seen += there(p); } CHECK(!seen, "absent names exist"); printf("%d names: absent %.2f us, create %.2f us", n, (now() - t) / 3000, make);
  drop(); t = now(); for (int i = 0; i < 1000; i++) { int k = (unsigned)(i * 7919) % n; snprintf(p, 96, "/big%d/libsomething-%05d.so.1", n, k); CHECK(there(p), "%s missing", p); } printf(", present in random order %.2f us\n", (now() - t) / 1000);
}
/* Names move, vanish and return; every answer must match the model. */
#define N 1500
static uint8_t have[2][N];
static void name(char *p, int d, int i) { snprintf(p, 96, "/m%d/%s-%d", d, i % 3 ? "entry" : "a-rather-long-entry-name-to-fill-blocks", i); }
static void model(void) {
  char p[96], q[96]; mkdir("/m0", 0755); mkdir("/m1", 0755); srand(5);
  for (int k = 0; k < 60000 && bad < 20; k++) { int d = rand() & 1, i = rand() % N, op = rand() % 8; name(p, d, i);
    if (op < 3) { if (!have[d][i]) { touch(p); have[d][i] = 1; } }
    else if (op == 3) { CHECK(!unlink(p) == have[d][i], "unlink %s", p); have[d][i] = 0; }
    else if (op == 4) { int e = rand() & 1, j = rand() % N; name(q, e, j); int r = rename(p, q); CHECK(!r == have[d][i], "rename %s %s", p, q); if (!r && (d != e || i != j)) { have[d][i] = 0; have[e][j] = 1; } }
    else CHECK(there(p) == have[d][i], "op %d: %s should be %d", k, p, have[d][i]);
    if (k % 5000 == 0) drop(); }
  drop(); for (int d = 0; d < 2; d++) for (int i = 0; i < N; i++) { name(p, d, i); CHECK(there(p) == have[d][i], "end: %s should be %d", p, have[d][i]); }
}
/* A removed directory's inode number comes back with other contents. */
static void reuse(void) {
  char p[96]; for (int k = 0; k < 40; k++) { mkdir("/r", 0755); for (int i = 0; i < 120; i++) { snprintf(p, 96, "/r/%s-long-enough-to-need-blocks-%d", k & 1 ? "odd" : "even", i); touch(p); }
    drop(); for (int i = 0; i < 120; i++) { snprintf(p, 96, "/r/%s-long-enough-to-need-blocks-%d", k & 1 ? "odd" : "even", i); CHECK(there(p), "round %d: %s missing", k, p); snprintf(p, 96, "/r/%s-long-enough-to-need-blocks-%d", k & 1 ? "even" : "odd", i); CHECK(!there(p), "round %d: %s from before", k, p); }
    for (int i = 0; i < 120; i++) { snprintf(p, 96, "/r/%s-long-enough-to-need-blocks-%d", k & 1 ? "odd" : "even", i); unlink(p); } CHECK(!rmdir("/r"), "rmdir %d", errno); }
}
/* Creators and searchers together: a name is visible once create returned. */
static volatile int made[2], stop;
static void *creator(void *x) { long me = (long)x; char p[96]; for (int i = 0; i < 4000; i++) { snprintf(p, 96, "/c/w%ld-with-a-longer-name-%d", me, i); touch(p); __atomic_store_n(&made[me], i + 1, __ATOMIC_RELEASE); } return 0; }
static void *searcher(void *x) { unsigned s = (long)x; char p[96]; for (int k = 0; !stop; k++) { int w = rand_r(&s) & 1, top = __atomic_load_n(&made[w], __ATOMIC_ACQUIRE); snprintf(p, 96, "/c/absent%u-%d", s, k); CHECK(!there(p), "%s exists", p); if (top) { int i = rand_r(&s) & 1 ? top - 1 : rand_r(&s) % top; snprintf(p, 96, "/c/w%d-with-a-longer-name-%d", w, i); CHECK(there(p), "%s missing", p); } if (k % 512 == 0 && s & 1) drop(); } return 0; }
static void together(void) { mkdir("/c", 0755); pthread_t t[4]; for (long i = 0; i < 2; i++) { pthread_create(&t[i], 0, creator, (void *)i); pthread_create(&t[2 + i], 0, searcher, (void *)(i + 7)); } pthread_join(t[0], 0); pthread_join(t[1], 0); stop = 1; pthread_join(t[2], 0); pthread_join(t[3], 0); }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0); puts("DIR_INDEX_BOOT: START");
  cost(100); cost(3000); model(); printf("model bad=%d\n", bad); reuse(); printf("reuse bad=%d\n", bad); together(); printf("together bad=%d\n", bad);
  puts(bad ? "DIR_INDEX_BOOT: FAIL" : "DIR_INDEX_BOOT: PASS"); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    for fs in sys.argv[1:] or ('ext4', 'ext2'):
        out = run_probe('dir-index-boot', INIT, 'DIR_INDEX_BOOT: PASS',
                        filesystem=fs, timeout=150, disk_mib=256,
                        prepare_disk=prepare_disk if fs == 'ext4' else None)
        fsck = subprocess.run(['e2fsck', '-fn', out / 'root.img'],
                              capture_output=True, text=True)
        if fsck.returncode:
            raise SystemExit(f'{fs}: e2fsck rc={fsck.returncode}\n{fsck.stdout[-1500:]}')
        print(fs, 'PASS')
