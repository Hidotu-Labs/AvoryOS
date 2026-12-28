#!/usr/bin/env python3
"""Boot check for nanosecond sleeps and for fsync on tmpfs.

Sleeps must never return early, must wake well inside the old 1 ms tick, and
must report EINTR with the unslept time. fsync on /tmp must not wait for the
ext4 journal, while fsync on the ext4 root must still succeed.
"""
import subprocess

from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static uint64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec; }
static int cmp(const void *a, const void *b) { uint64_t x = *(uint64_t *)a, y = *(uint64_t *)b; return (x > y) - (x < y); }
static void nothing(int s) { (void)s; }
static uint64_t sleep_over(uint64_t want, int absolute, int *early) {
  uint64_t a = ns(), end = a + want; struct timespec t = {want / 1000000000, want % 1000000000};
  if (absolute) { t.tv_sec = end / 1000000000; t.tv_nsec = end % 1000000000; }
  int r = clock_nanosleep(CLOCK_MONOTONIC, absolute ? TIMER_ABSTIME : 0, &t, 0);
  uint64_t b = ns(); if (r) { printf("FAILED clock_nanosleep=%d\n", r); bad++; }
  if (b < end) { (*early)++; return 0; } return b - end; }
static void *sleeper(void *arg) {
  unsigned seed = (unsigned)(uintptr_t)arg; int early = 0; uint64_t worst = 0, stop = ns() + 4000000000ull;
  while (ns() < stop) { uint64_t o = sleep_over(20000 + rand_r(&seed) % 3000000, rand_r(&seed) & 1, &early); if (o > worst) worst = o; }
  CHECK(!early, "stress: %d early wakes", early); CHECK(worst < 500000000, "stress: worst late %llu us", (unsigned long long)worst / 1000);
  return 0; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("SLEEP_TIMER_BOOT: START"); sleep(1);
  static const uint64_t want[] = {1, 100000, 500000, 1000000, 1900000, 5000000, 20300000};
  for (unsigned w = 0; w < sizeof want / sizeof *want; w++) for (int abs = 0; abs < 2; abs++) {
    uint64_t over[60]; int early = 0;
    for (int i = 0; i < 60; i++) over[i] = sleep_over(want[w], abs, &early);
    qsort(over, 60, sizeof *over, cmp);
    printf("sleep %8llu ns abs=%d late p50=%llu us max=%llu us early=%d\n", (unsigned long long)want[w], abs,
           (unsigned long long)over[30] / 1000, (unsigned long long)over[59] / 1000, early);
    CHECK(!early, "early wake at %llu", (unsigned long long)want[w]);
    CHECK(over[30] < 300000, "median late at %llu", (unsigned long long)want[w]);
  }
  uint64_t a = ns(); sleep(3); a = ns() - a;
  CHECK(a >= 3000000000ull && a < 3050000000ull, "sleep(3) took %llu us", (unsigned long long)a / 1000);
  for (int i = 0; i < 20; i++) { a = ns(); poll(0, 0, 7); a = ns() - a; CHECK(a >= 6000000 && a < 60000000, "poll(7) took %llu us", (unsigned long long)a / 1000); }

  struct sigaction sa = {.sa_handler = nothing}; sigaction(SIGALRM, &sa, 0);
  struct timespec req = {1, 0}, rem = {9, 9};
  /* Signalled by a child: ITIMER_REAL can fire late when the BSP is idle. */
  pid_t c = fork(); if (!c) { usleep(100000); kill(getppid(), SIGALRM); usleep(1500000); _exit(0); }
  int r = nanosleep(&req, &rem);
  double left = rem.tv_sec + rem.tv_nsec / 1e9; printf("interrupted r=%d errno=%d left=%.4f\n", r, errno, left);
  CHECK(r == -1 && errno == EINTR && left > 0.8 && left < 0.92, "EINTR/rem"); waitpid(c, 0, 0);
  c = fork(); if (!c) { usleep(50000); _exit(0); }
  a = ns(); r = nanosleep(&(struct timespec){0, 300000000}, 0); a = ns() - a;
  CHECK(!r && a >= 300000000, "default SIGCHLD must not end a sleep r=%d", r); waitpid(c, 0, 0);
  c = fork(); if (!c) { for (;;) sleep(1000000); }
  usleep(50000); kill(c, SIGKILL); int st = 0; a = ns(); waitpid(c, &st, 0); a = ns() - a;
  CHECK(WIFSIGNALED(st) && a < 500000000, "kill a sleeper");
  c = fork(); if (!c) { nanosleep(&(struct timespec){INT64_MAX / 1000000000, 0}, 0); _exit(1); }
  usleep(200000); CHECK(waitpid(c, &st, WNOHANG) == 0, "huge sleep returned"); kill(c, SIGKILL); waitpid(c, 0, 0);

  pthread_t th[24]; for (uintptr_t i = 0; i < 24; i++) pthread_create(&th[i], 0, sleeper, (void *)(i + 1));
  for (int i = 0; i < 24; i++) pthread_join(th[i], 0);
  puts("stress done");

  CHECK(!mount(0, "/", 0, MS_REMOUNT, 0), "remount root rw errno=%d", errno);
  mkdir("/tmp", 0777); mount("tmpfs", "/tmp", "tmpfs", 0, 0);
  static char buf[1 << 20]; uint64_t t_tmp = 0, t_dir = 0, t_ext = 0;
  for (int i = 0; i < 10; i++) {
    int e = open("/root/f", O_CREAT | O_RDWR, 0644), f = open("/tmp/f", O_CREAT | O_RDWR, 0644), d = open("/tmp", O_RDONLY | O_DIRECTORY);
    CHECK(e >= 0 && f >= 0 && d >= 0, "open %d %d %d errno=%d", e, f, d, errno); write(e, buf, 4096); write(f, buf, sizeof buf);
    a = ns(); CHECK(!fdatasync(f), "tmpfs fdatasync"); t_tmp += ns() - a;
    a = ns(); CHECK(!fsync(d), "tmpfs dir fsync"); t_dir += ns() - a;
    a = ns(); CHECK(!fsync(e), "ext4 fsync"); t_ext += ns() - a;
    close(e); close(f); close(d); unlink("/root/f");
  }
  printf("fsync avg: tmpfs=%llu us dir=%llu us ext4=%llu us\n", (unsigned long long)t_tmp / 10000, (unsigned long long)t_dir / 10000, (unsigned long long)t_ext / 10000);
  CHECK(t_tmp / 10 < 200000 && t_dir / 10 < 200000, "tmpfs fsync slow");
  puts(bad ? "SLEEP_TIMER_BOOT: FAIL" : "SLEEP_TIMER_BOOT: PASS"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

def prepare_disk(disk, out):
    # The kernel mounts ext4 writable only without the newer default features.
    subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext4', '-O',
                    'none,filetype,sparse_super,extent,has_journal',
                    '-d', str(out / 'root'), str(disk)], check=True)


if __name__ == '__main__':
    run_probe('sleep-timer-boot', INIT.replace('#include <sys/mount.h>', '#include <sys/mount.h>\n#include <sys/stat.h>'),
              'SLEEP_TIMER_BOOT: PASS', filesystem='ext4', timeout=90,
              prepare_disk=prepare_disk)
    print('PASS')
