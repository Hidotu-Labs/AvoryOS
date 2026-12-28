#!/usr/bin/env python3
"""Writes to tmpfs while memory is short.

A write failed with "no space" as soon as no page was free, although cold pages
could be swapped out. Firefox then lost its bookmarks database at startup. A
write may fail only when the filesystem is full or nothing can be freed, and it
must never get another program killed. A page of a mapping has no error to
return, so a program that touches one has to wait instead of crashing.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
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
#define MB (1024L * 1024)
static int bad; static long failed, wrote; static char *cold; static long cold_size;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("TMPFS_LOW_MEMORY: FAILED: " __VA_ARGS__); puts(""); } } while (0)
static long meminfo_kb(const char *key) { char line[128]; long v = -1; FILE *f = fopen("/proc/meminfo", "r"); while (f && fgets(line, sizeof line, f)) if (!strncmp(line, key, strlen(key))) sscanf(line + strlen(key), ": %ld", &v); if (f) fclose(f); return v; }
static long meminfo(const char *key) { return meminfo_kb(key) / 1024; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
/* A small file that is written, checked and removed again and again. */
static void *writer(void *a) { long me = (long)a; static __thread unsigned b[8192], r[8192]; char name[32]; double end = now() + 14;
  for (int n = 1; now() < end; n++) { sprintf(name, "/t/f%ld", me); int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600); if (fd < 0) { __sync_fetch_and_add(&failed, 1); continue; }
    for (int i = 0; i < 960; i++) { for (int k = 0; k < 8192; k += 64) b[k] = n * 1000 + i + k; ssize_t got = pwrite(fd, b, sizeof b, (off_t)i * sizeof b); __sync_fetch_and_add(got == sizeof b ? &wrote : &failed, 1); }
    for (int i = 0; i < 960; i += 7) { pread(fd, r, sizeof r, (off_t)i * sizeof r); for (int k = 0; k < 8192; k += 64) if (r[k] != (unsigned)(n * 1000 + i + k)) { __sync_fetch_and_add(&failed, 1); break; } }
    close(fd); unlink(name); }
  return 0; }
/* The same through a mapping, as Wayland buffers and Firefox do. A page that
 * cannot be had at once must be waited for: an error is a crash there. */
static long mapped, buses; static __thread sigjmp_buf env;
static void on_bus(int s) { (void)s; __sync_fetch_and_add(&buses, 1); siglongjmp(env, 1); }
static void *mapper(void *a) { double end = now() + 14; long size = 12 * MB;
  while (now() < end) { int fd = open("/t/m", O_RDWR | O_CREAT | O_TRUNC, 0600); unlink("/t/m"); ftruncate(fd, size); if (fallocate(fd, 0, 0, size / 2)) __sync_fetch_and_add(&failed, 1); /* as Firefox does */ char *p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (!sigsetjmp(env, 1)) for (long i = 0; i < size; i += 4096) { p[i] = 1; __sync_fetch_and_add(&mapped, 1); }
    munmap(p, size); close(fd); }
  return a; }
/* Fresh memory all the time, so that free pages run out again and again. */
static void *eater(void *a) { double end = now() + 14; while (now() < end) { char *p = mmap(0, 48 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); for (long i = 0; i < 48 * MB; i += 4096) p[i] = 1; munmap(p, 48 * MB); } return a; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("TMPFS_LOW_MEMORY: START");
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); mkdir("/t", 0755);
  CHECK(!mount("tmpfs", "/t", "tmpfs", 0, 0), "mount");
  static char block[65536]; memset(block, 7, sizeof block);
  /* a full filesystem still says so at once */
  int fd = open("/t/full", O_RDWR | O_CREAT, 0600); long sum = 0; ssize_t got; double t = now(); while ((got = write(fd, block, sizeof block)) > 0) sum += got;
  CHECK(got < 0 && errno == ENOSPC && sum > 300 * MB && now() - t < 3, "full tmpfs took %ld bytes, errno %d, %.1f s", sum, errno, now() - t); close(fd); unlink("/t/full");
  /* cold memory that compresses well fills the RAM */
  cold_size = (meminfo("MemAvailable") - 40) * MB; cold = mmap(0, cold_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (long i = 0; i < cold_size; i += 4096) *(long *)(cold + i) = i + 1;
  printf("TMPFS_LOW_MEMORY: %ld MB cold, %ld MB free, %ld MB swap free\n", cold_size / MB, meminfo("MemFree"), meminfo("SwapFree"));
  signal(SIGBUS, on_bus); signal(SIGSEGV, on_bus); pthread_t th[6]; pthread_create(&th[5], 0, mapper, 0); for (long i = 0; i < 3; i++) pthread_create(&th[i], 0, writer, (void *)i); for (int i = 3; i < 5; i++) pthread_create(&th[i], 0, eater, 0);
  for (int i = 0; i < 6; i++) pthread_join(th[i], 0);
  printf("TMPFS_LOW_MEMORY: %ld writes of 32 KB, %ld failed\n", wrote, failed); CHECK(!failed && wrote, "writes failed");
  printf("TMPFS_LOW_MEMORY: %ld mapped pages, %ld crashes\n", mapped, buses); CHECK(!buses && mapped, "a mapped page was refused");
  long wrong = 0; for (long i = 0; i < cold_size; i += 4096) wrong += *(long *)(cold + i) != i + 1; CHECK(!wrong, "%ld cold pages changed", wrong); munmap(cold, cold_size);
  /* locked memory cannot be freed: the write ends with an error, nobody dies */
  int ready[2]; char c; pipe(ready); long lock = (meminfo("MemFree") - 70) * MB;
  pid_t p = fork(); if (!p) { char *m = mmap(0, lock, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); int rc = mlock(m, lock); for (long i = 0; i < lock; i += 4096) m[i] = 1; write(ready[1], rc ? "n" : "y", 1); pause(); }
  close(ready[1]); if (read(ready[0], &c, 1) != 1) c = '?'; CHECK(c == 'y', "locking %ld MB: %c", lock / MB, c);
  fd = open("/t/big", O_RDWR | O_CREAT, 0600); sum = 0; t = now(); while ((got = write(fd, block, sizeof block)) > 0) sum += got; int e = errno; double took = now() - t;
  /* nothing can be freed now, but mapped pages may still use what writes leave */
  { int m = open("/t/m", O_RDWR | O_CREAT | O_TRUNC, 0600); ftruncate(m, 400 * 4096); char *q = mmap(0, 400 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0); long touched = 0, before = meminfo_kb("MemFree"); buses = 0;
    if (!sigsetjmp(env, 1)) for (; touched < 400; touched++) ((volatile char *)q)[touched * 4096] = 1;
    printf("TMPFS_LOW_MEMORY: %ld pages touched, %ld to %ld KB free\n", touched, before, meminfo_kb("MemFree")); CHECK(!buses && touched == 400, "crash at mapped page %ld with memory left", touched); munmap(q, 400 * 4096); close(m); unlink("/t/m"); }
  close(fd); unlink("/t/big");
  printf("TMPFS_LOW_MEMORY: %ld MB written beside %ld MB locked, then errno %d after %.1f s\n", sum / MB, lock / MB, e, took);
  CHECK(e == ENOSPC && took > 0.5 && took < 20, "wrong end"); CHECK(waitpid(p, 0, WNOHANG) == 0, "the other program was killed"); kill(p, SIGKILL); waitpid(p, 0, 0);
  printf("TMPFS_LOW_MEMORY: %s\n", bad ? "FAIL" : "PASS"); fflush(stdout); reboot(RB_POWER_OFF); for (;;) pause(); }
'''

if __name__ == '__main__':
    run_probe('tmpfs-low-memory-boot', INIT, 'TMPFS_LOW_MEMORY: PASS', timeout=80, memory='768M')
    print('PASS')
