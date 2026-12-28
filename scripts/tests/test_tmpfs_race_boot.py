#!/usr/bin/env python3
"""Boot check: tmpfs reads while other CPUs write, truncate and extend.

Every 8-byte word names its own offset, so every byte read must be the
right one or zero (a hole). Anything else means a page was freed or found wrongly.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#define PAGES 300
static int fd, bad; static volatile int stop; static unsigned long reads, writes, cuts;
/* A read may overlap a write at any byte, so each byte is new or still zero. */
static int wrong(uint64_t got, uint64_t want) { for (int k = 0; k < 64; k += 8) { unsigned g = got >> k & 255; if (g && g != (want >> k & 255)) return 1; } return 0; }
static void *reader(void *arg) {
  static __thread uint64_t b[4096]; unsigned r = (unsigned)(long)arg * 77 + 1; unsigned long n = 0;
  while (!stop) { r = r * 1103515245 + 12345; off_t at = (off_t)(r >> 8) % (PAGES * 512) * 8; size_t want = (r >> 4 & 1) ? 4096 : (r >> 5) % 4096 * 8 + 8;
    ssize_t got = pread(fd, b, want, at); if (got < 0) { bad = 1; break; }
    for (ssize_t i = 0; i < got / 8; i++) if (wrong(b[i], (uint64_t)at + i * 8 + 1)) { bad = 1; printf("\nFAIL: offset %llu read %llx\n", (unsigned long long)at + i * 8, (unsigned long long)b[i]); stop = 1; return 0; }
    n++; }
  __atomic_add_fetch(&reads, n, 0); return 0; }
static void *writer(void *arg) {
  static __thread uint64_t b[1024]; unsigned r = (unsigned)(long)arg * 991 + 5; unsigned long n = 0;
  while (!stop) { r = r * 1103515245 + 12345; off_t at = (off_t)(r >> 8) % (PAGES * 512) * 8; size_t len = (r >> 5) % 1024 * 8 + 8;
    for (size_t i = 0; i < len / 8; i++) b[i] = (uint64_t)at + i * 8 + 1;
    if (pwrite(fd, b, len, at) != (ssize_t)len) { bad = 1; printf("\nFAIL: write\n"); break; } n++; }
  __atomic_add_fetch(&writes, n, 0); return 0; }
static void *cutter(void *arg) {
  (void)arg; unsigned r = 3;
  while (!stop) { r = r * 1103515245 + 12345; if (ftruncate(fd, (off_t)(r >> 8) % PAGES * 4096)) { bad = 1; break; } cuts++; usleep(200); }
  return 0; }
int main(void) {
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); sleep(4);
  puts("TMPFS_RACE_BOOT: START"); fd = syscall(SYS_memfd_create, "race", 0);
  pthread_t t[7]; for (long i = 0; i < 4; i++) pthread_create(t + i, 0, reader, (void *)i); for (long i = 4; i < 6; i++) pthread_create(t + i, 0, writer, (void *)i); pthread_create(t + 6, 0, cutter, 0);
  sleep(10); stop = 1; for (int i = 0; i < 7; i++) pthread_join(t[i], 0);
  printf("\n%lu reads, %lu writes, %lu truncates\n", reads, writes, cuts); if (!reads || !writes || !cuts) bad = 1;
  puts(bad ? "\nTMPFS_RACE_BOOT: FAIL" : "\nTMPFS_RACE_BOOT: PASS"); fflush(stdout); sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
'''

if __name__ == '__main__':
    run_probe('tmpfs-race-boot', INIT, 'TMPFS_RACE_BOOT: PASS', timeout=60)
    print('PASS')
