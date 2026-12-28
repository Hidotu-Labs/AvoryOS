#!/usr/bin/env python3
"""Boot check for clustered file-mapping faults.

Every mapped page must show the right file page, with holes, splits, permission
changes, partial tails, private writes and racing munmap/mprotect in the 128 KB
window that one fault fills.
"""
import subprocess

from boot_probe import run_probe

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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define P 4096ul
#define N 600ul
#define TAIL 1234ul
static int bad, fd;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED " __VA_ARGS__); puts(""); } } } while (0)
static uint64_t tag(uint64_t page) { return page * 0x9e3779b97f4a7c15ull + 7; }
/* Expected faults run in a child: a second SIGSEGV after a siglongjmp out of
 * the first handler still kills the process on this kernel. */
static int faults(volatile char *p, int wr) { pid_t c = fork(); if (!c) { if (wr) *p = 1; else (void)*p; _exit(0); }
  int st = 0; waitpid(c, &st, 0); return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV; }
static void verify(char *m, uint64_t first, uint64_t n, const char *what) {
  for (uint64_t i = 0; i < n; i++) { uint64_t v = *(uint64_t *)(m + i * P + 8);
    CHECK(v == tag(first + i), "%s page %lu", what, (unsigned long)(first + i)); } }
static volatile int stop;
static void *racer(void *arg) { char *m = arg; unsigned s = 5;
  while (!stop) { size_t p = rand_r(&s) % 32; madvise(m + p * P, P, MADV_DONTNEED);
    mprotect(m + (p & ~3) * P, 4 * P, PROT_READ | PROT_WRITE); mprotect(m + (p & ~3) * P, 4 * P, PROT_READ); } return 0; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("FILE_FAULT_CLUSTER_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0);
  fd = open("/root/data", O_CREAT | O_TRUNC | O_RDWR, 0644); static uint64_t b[P / 8];
  for (uint64_t i = 0; i < N; i++) { for (unsigned j = 0; j < P / 8; j++) b[j] = tag(i); CHECK(write(fd, b, P) == P, "write"); }
  memset(b, 0xee, sizeof b); CHECK(write(fd, b, TAIL) == TAIL, "tail"); fsync(fd);
  for (int cold = 0; cold < 2; cold++) for (int prot = 0; prot < 2; prot++) {
    if (cold) { int d = open("/proc/sys/vm/drop_caches", O_WRONLY); if (d >= 0) { write(d, "3", 1); close(d); } }
    int pr = PROT_READ | (prot ? PROT_WRITE : 0);
    char *m = mmap(0, (N + 1) * P, pr, MAP_PRIVATE, fd, 0); verify(m, 0, N, "plain");
    CHECK((unsigned char)m[N * P + TAIL - 1] == 0xee && !m[N * P + TAIL] && !m[N * P + P - 1], "tail zeros"); munmap(m, (N + 1) * P);
    m = mmap(0, 100 * P, pr, MAP_PRIVATE, fd, 37 * P); (void)*(volatile char *)(m + 50 * P); verify(m, 37, 100, "offset"); munmap(m, 100 * P);
  }
  char *m = mmap(0, 64 * P, PROT_READ, MAP_PRIVATE, fd, 0);
  munmap(m + 10 * P, P); mprotect(m + 12 * P, P, PROT_NONE);
  CHECK(mmap(m + 14 * P, P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == m + 14 * P, "fixed");
  CHECK(mmap(m + 16 * P, P, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 300 * P) == m + 16 * P, "fixed file");
  for (int i = 0; i < 64; i++) { if (i == 10 || i == 12) { CHECK(faults(m + i * P, 0), "page %d must fault", i); continue; }
    uint64_t v = *(uint64_t *)(m + i * P + 8); CHECK(v == (i == 14 ? 0 : i == 16 ? tag(300) : tag(i)), "split page %d", i); }
  CHECK(faults(m + 5 * P, 1), "write to read-only mapping"); munmap(m, 64 * P);
  m = mmap(0, 64 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0); (void)*(volatile char *)m;
  for (int i = 0; i < 64; i++) *(uint64_t *)(m + i * P + 8) = 42 + i;
  char *o = mmap(0, 64 * P, PROT_READ, MAP_SHARED, fd, 0); verify(o, 0, 64, "cow leak");
  for (int i = 0; i < 64; i++) CHECK(*(uint64_t *)(m + i * P + 8) == 42u + i, "private data %d", i);
  pid_t c = fork(); if (!c) { verify(o, 0, 64, "child"); m[8] = 9; _exit(bad != 0); }
  int st; waitpid(c, &st, 0); CHECK(!st, "child"); CHECK(*(uint64_t *)(m + 8) == 42, "fork cow"); munmap(m, 64 * P);
  m = mmap(0, 32 * P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 500 * P); verify(m, 500, 32, "shared rw"); *(uint64_t *)(m + 3 * P + 8) = 77;
  CHECK(pread(fd, b, 16, 503 * P) == 16 && b[1] == 77, "shared write visible"); *(uint64_t *)(m + 3 * P + 8) = tag(503); munmap(m, 32 * P);
  /* Races: faulting while the same window is split and dropped. */
  m = mmap(0, 32 * P, PROT_READ, MAP_PRIVATE, fd, 100 * P); pthread_t t[2];
  for (int i = 0; i < 2; i++) pthread_create(&t[i], 0, racer, m);
  time_t end = time(0) + 6; unsigned long loops = 0;
  while (time(0) < end && !bad) { verify(m, 100, 32, "race"); loops++; }
  stop = 1; for (int i = 0; i < 2; i++) pthread_join(t[i], 0); munmap(m, 32 * P);
  end = time(0) + 6; pid_t k[4];
  for (int i = 0; i < 4; i++) if (!(k[i] = fork())) { unsigned s = i;
      while (time(0) < end) { size_t f = rand_r(&s) % 400; char *q = mmap(0, 150 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, f * P);
        verify(q, f, 150, "churn"); q[70 * P] = 1; munmap(q, 150 * P); } _exit(bad != 0); }
  for (int i = 0; i < 4; i++) { waitpid(k[i], &st, 0); CHECK(!st, "churn child st=%x", st); }
  for (uint64_t i = 0; i < N; i++) CHECK(pread(fd, b, P, i * P) == (long)P && b[1] == tag(i) && b[200] == tag(i), "file page %lu changed", (unsigned long)i);
  printf("race loops=%lu bad=%d\n", loops, bad);
  puts(bad ? "FILE_FAULT_CLUSTER_BOOT: FAIL" : "FILE_FAULT_CLUSTER_BOOT: PASS"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''


def prepare_disk(disk, out):
    subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext4', '-O',
                    'none,filetype,sparse_super,extent,has_journal',
                    '-d', str(out / 'root'), str(disk)], check=True)


if __name__ == '__main__':
    run_probe('file-fault-cluster-boot', INIT, 'FILE_FAULT_CLUSTER_BOOT: PASS',
              filesystem='ext4', timeout=45, prepare_disk=prepare_disk)
    print('PASS')
