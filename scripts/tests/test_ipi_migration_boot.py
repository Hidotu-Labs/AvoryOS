#!/usr/bin/env python3
"""Boot check for IPI waits whose thread changes CPU just before the wait.

The deferred-free worker and smp_call_single() must not wait for their own CPU
with interrupts off. Threads read /dev/cpu/N/cpuid and churn files while their
affinities, and those of the kernel threads, change; a kernel with the bug stops, and the run times out.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#define N 4
#define READERS 4
#define CHURN 4
#define SECS 15
static volatile int stop, bad;
static int tids[READERS + CHURN], kthreads[32], nk;
static unsigned long calls, files, moves, kmoves;
static void *reader(void *a) {
  long id = (long)a; int fd[N]; tids[id] = syscall(SYS_gettid);
  for (int i = 0; i < N; i++) { char p[40]; snprintf(p, sizeof p, "/dev/cpu/%d/cpuid", i); fd[i] = open(p, O_RDONLY); if (fd[i] < 0) { printf("FAIL: open %s errno=%d\n", p, errno); bad = 1; return 0; } }
  for (unsigned k = id; !stop; k++) {
    /* Leaf 1 EBX[31:24] is the APIC ID of the CPU that ran the instruction. */
    uint32_t r[4]; if (pread(fd[k % N], r, 16, 1) != 16 || r[1] >> 24 != k % N) { printf("FAIL: cpu %u answered as %u\n", k % N, r[1] >> 24); bad = 1; return 0; }
    __atomic_add_fetch(&calls, 1, 0);
  } return 0; }
static void *churn(void *a) {
  long id = (long)a; char p[40]; tids[id] = syscall(SYS_gettid);
  for (unsigned k = 0; !stop; k++) {
    snprintf(p, sizeof p, "%s/c%ld.%u", id & 1 ? "/tmp" : "/root", id, k % 64); int fd = open(p, O_CREAT | O_RDWR, 0600);
    if (fd < 0) { printf("FAIL: create errno=%d\n", errno); bad = 1; return 0; }
    if (write(fd, p, sizeof p) != sizeof p) bad = 1; close(fd); unlink(p); __atomic_add_fetch(&files, 1, 0);
  } return 0; }
/* The deferred-free worker is one of the kernel threads named "kthread". */
static void find_kthreads(void) {
  for (int t = 2; t < 128 && nk < 32; t++) { char p[40], c[32] = ""; snprintf(p, sizeof p, "/proc/%d/comm", t); FILE *f = fopen(p, "r"); if (!f) continue;
    if (fgets(c, sizeof c, f) && !strcmp(c, "kthread\n")) kthreads[nk++] = t; fclose(f); }
}
int main(void) {
  setvbuf(stdout, 0, _IONBF, 0);
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); mount("devtmpfs", "/dev", "devtmpfs", 0, 0); mount("tmpfs", "/tmp", "tmpfs", 0, 0); sleep(3);
  puts("IPI_MIGRATION_BOOT: START");
  find_kthreads(); printf("kernel threads to move: %d\n", nk); if (!nk) { puts("FAIL: no kernel threads found"); bad = 1; }
  pthread_t th[READERS + CHURN];
  for (long i = 0; i < READERS + CHURN; i++) pthread_create(&th[i], 0, i < READERS ? reader : churn, (void *)i);
  time_t end = time(0) + SECS; unsigned r = 1;
  while (time(0) < end && !bad) {
    r = r * 1103515245 + 12345; unsigned x = r >> 16; int t = nk && x & 256 ? kthreads[x % nk] : tids[x % (READERS + CHURN)]; if (!t) continue;
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(x >> 9 & 3, &s); if (!sched_setaffinity(t, sizeof s, &s)) { moves++; if (x & 256) kmoves++; }
    for (volatile int k = 0; k < 2000; k++);
  }
  stop = 1; for (int i = 0; i < READERS + CHURN; i++) pthread_join(th[i], 0);
  printf("\ncalls=%lu files=%lu moves=%lu kernel-moves=%lu\n", calls, files, moves, kmoves);
  if (calls < 10000 || files < 1000 || moves < 1000 || kmoves < 1000) { puts("FAIL: too little work done"); bad = 1; }
  puts(bad ? "IPI_MIGRATION_BOOT: FAIL" : "IPI_MIGRATION_BOOT: PASS");
  sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('ipi-migration-boot', INIT, 'IPI_MIGRATION_BOOT: PASS', timeout=45)
    print('PASS')
