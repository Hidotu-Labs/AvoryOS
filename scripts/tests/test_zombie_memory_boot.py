#!/usr/bin/env python3
"""An exited process gives its memory back before its parent waits for it.

It used to keep everything until wait(). After an out-of-memory kill nothing was
free then, and a parent that needed memory to get as far as wait() never did.
Also checks that the exit status and wait() still work afterwards."""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(const char *name, int ok) {
  printf("%s: %s\n", ok ? "ok" : "FAIL", name);
  failures += !ok;
}
static long free_mb(void) {
  char line[200]; long kb = 0;
  FILE *f = fopen("/proc/meminfo", "r");
  while (fgets(line, sizeof line, f)) if (sscanf(line, "MemFree: %ld", &kb) == 1) break;
  fclose(f);
  return kb / 1024;
}
static char state(int pid) {
  char path[64], line[200], s = '?';
  snprintf(path, sizeof path, "/proc/%d/status", pid);
  FILE *f = fopen(path, "r");
  while (f && fgets(line, sizeof line, f)) if (sscanf(line, "State: %c", &s) == 1) break;
  if (f) fclose(f);
  return s;
}
static char *shared(long size) {
  int fd = syscall(SYS_memfd_create, "s", 1);
  ftruncate(fd, size);
  char *p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  return p;
}
static void fill(char *p, long size) {
  static unsigned r = 1;
  for (unsigned *q = (unsigned *)p; (char *)q < p + size; q++) *q = r = r * 1103515245 + 12345;
}

int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0);
  mount("proc", "/proc", "proc", 0, 0);
  int st = 0;

  long before = free_mb();
  int p = fork();
  if (!p) {
    fill(shared(100L << 20), 100L << 20);
    long n = 300L << 20;
    fill(mmap(0, n, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), n);
    _exit(7);
  }
  while (state(p) != 'Z') usleep(20000);
  sleep(1);
  long held = before - free_mb();
  printf("uncollected process holds %ld MB\n", held);
  check("memory is free before wait()", held < 60);
  check("still a zombie", state(p) == 'Z');
  struct rusage *none = 0;
  check("wait() returns its status", wait4(p, &st, 0, none) == p && WIFEXITED(st) && WEXITSTATUS(st) == 7);

  /* Many short processes, collected while their memory is being freed. */
  int good = 0;
  for (int i = 0; i < 300; i++) {
    int c = fork();
    if (!c) { char *m = malloc(1 << 20); memset(m, 1, 1 << 20); _exit(i & 63); }
    if (i % 3 == 0) usleep(100000 / 3 + i * 40);
    good += waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == (i & 63);
  }
  check("300 children collected", good == 300);

  /* Uses everything, and the parent waits only later. */
  p = fork();
  if (!p) {
    fill(shared(260L << 20), 260L << 20);
    char *m = mmap(0, 4L << 30, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    for (long n = 0;; n++) fill(m + (n << 20), 1 << 20);
  }
  int seconds = 0;
  while (state(p) != 'Z' && seconds++ < 25) sleep(1);
  sleep(1);
  printf("after the kill: %ld MB free, %d s\n", free_mb(), seconds);
  check("killed for using all memory", state(p) == 'Z');
  check("its memory came back", before - free_mb() < 100);
  check("the kill is reported", waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

  printf("ZOMBIE_MEMORY: %s\n", failures ? "FAIL" : "PASS");
  reboot(RB_POWER_OFF);
  for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('zombie-memory', INIT, 'ZOMBIE_MEMORY: PASS', timeout=60, memory='1300M')
