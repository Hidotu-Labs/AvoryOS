#!/usr/bin/env python3
"""Boot check for PID 1 child reaping, pipe semantics and the scoped IBPB.

Children PID 1 creates must stay waitable however late it waits, orphans must
not pile up, pipes must keep their data and errno rules, and the branch
predictor barrier must still separate users and tasks that ask for it.
"""
from boot_probe import run_probe
from test_file_fault_cluster_boot import prepare_disk

INIT = r'''
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 30) { printf("FAILED " __VA_ARGS__); puts(""); } } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }
static void ms(int n) { usleep(n * 1000); }
static int zombies(void) { int n = 0; DIR *d = opendir("/proc"); struct dirent *e; char p[300], b[512];
  while (d && (e = readdir(d))) { if (e->d_name[0] < '0' || e->d_name[0] > '9') continue; snprintf(p, sizeof p, "/proc/%s/stat", e->d_name);
    int f = open(p, O_RDONLY); if (f < 0) continue; int k = read(f, b, 511); close(f); b[k > 0 ? k : 0] = 0; char *q = strrchr(b, ')'); if (q && q[2] == 'Z') n++; } if (d) closedir(d); return n; }
static volatile int chld; static void onsig(int s) { (void)s; chld++; }
static void waits(void) {
  int st; pid_t c[8];
  for (int r = 0; r < 100; r++) { for (int k = 0; k < 8; k++) if (!(c[k] = fork())) _exit(k + 1);
    if (r % 10 == 0) ms(150); /* longer than the orphan scan interval */
    for (int k = 7; k >= 0; k--) { st = -1; pid_t p = waitpid(c[k], &st, 0); CHECK(p == c[k] && WIFEXITED(st) && WEXITSTATUS(st) == k + 1, "round %d child %d: %d %x errno %d", r, k, p, st, errno); } }
  pid_t k = fork(); if (!k) for (;;) pause(); kill(k, SIGKILL); ms(150); st = 0; CHECK(waitpid(k, &st, 0) == k && WIFSIGNALED(st) && WTERMSIG(st) == 9, "killed child %x", st);
  k = fork(); if (!k) _exit(3); ms(150); siginfo_t si = {0}; CHECK(!waitid(P_PID, k, &si, WEXITED | WNOWAIT) && si.si_status == 3, "waitid peek"); CHECK(waitpid(k, &st, WNOHANG) == k, "wnohang after exit");
  CHECK(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD, "no children left");
  /* Orphans handed to PID 1 are not its problem: they must disappear. */
  for (int i = 0; i < 50; i++) { k = fork(); if (!k) { if (!fork()) { ms(30); _exit(0); } _exit(0); } CHECK(waitpid(k, &st, 0) == k, "orphan parent"); }
  ms(600); int z = zombies(); CHECK(z == 0, "%d orphan zombies left", z);
  signal(SIGCHLD, onsig); k = fork(); if (!k) _exit(4); while (!chld) ms(1); CHECK(waitpid(k, &st, 0) == k && WEXITSTATUS(st) == 4, "wait after SIGCHLD");
  signal(SIGCHLD, SIG_IGN); k = fork(); if (!k) _exit(0); ms(150); CHECK(waitpid(k, &st, 0) == -1 && errno == ECHILD, "ignored SIGCHLD keeps no status"); signal(SIGCHLD, SIG_DFL);
}
static void pipes(void) {
  int p[2], st; char b[70000]; CHECK(!pipe(p), "pipe");
  fcntl(p[0], F_SETFL, O_NONBLOCK); struct iovec v = {b, 64}; struct pollfd pf = {p[0], POLLIN, 0};
  CHECK(read(p[0], b, 1) == -1 && errno == EAGAIN, "read empty"); CHECK(readv(p[0], &v, 1) == -1 && errno == EAGAIN, "readv empty"); CHECK(poll(&pf, 1, 0) == 0, "poll empty");
  fcntl(p[1], F_SETFL, O_NONBLOCK); long full = 0, w; while ((w = write(p[1], b, 4096)) > 0) full += w; CHECK(errno == EAGAIN && full == 65536, "full pipe %ld", full);
  CHECK(poll(&pf, 1, 0) == 1, "poll full"); long got = 0; while ((w = read(p[0], b, sizeof b)) > 0) got += w; CHECK(got == full, "drained %ld", got);
  /* Clearing O_NONBLOCK must make the same descriptor block again. */
  fcntl(p[0], F_SETFL, 0); pid_t k = fork(); if (!k) { ms(30); write(p[1], "x", 1); _exit(0); } double s = now(); CHECK(read(p[0], b, 8) == 1 && now() - s > 2e7, "blocking read"); waitpid(k, &st, 0);
  close(p[1]); CHECK(read(p[0], b, 8) == 0, "eof"); close(p[0]);
  pipe(p); close(p[0]); signal(SIGPIPE, SIG_IGN); CHECK(write(p[1], "x", 1) == -1 && errno == EPIPE, "epipe"); close(p[1]);
  pipe(p); struct sigaction sa = {.sa_handler = onsig}; sigaction(SIGUSR1, &sa, 0); pid_t me = getpid(); k = fork(); if (!k) { ms(50); kill(me, SIGUSR1); _exit(0); }
  CHECK(read(p[0], b, 1) == -1 && errno == EINTR, "eintr"); waitpid(k, &st, 0); close(p[0]); close(p[1]);
  /* Nearly full: a small write fits whole or not at all, and poll agrees. */
  pipe(p); fcntl(p[1], F_SETFL, O_NONBLOCK); for (int i = 0; i < 15; i++) write(p[1], b, 4096); CHECK(write(p[1], b, 3000) == 3000, "fill"); struct pollfd po = {p[1], POLLOUT, 0};
  CHECK(write(p[1], b, 4096) == -1 && errno == EAGAIN, "split small write"); CHECK(poll(&po, 1, 0) == 0, "pollout without room"); CHECK(write(p[1], b, 1096) == 1096, "exact fit");
  read(p[0], b, 4096); CHECK(poll(&po, 1, 0) == 1 && write(p[1], b, 4096) == 4096, "pollout with room"); read(p[0], b, 4096); CHECK(write(p[1], b, 9000) == 4096, "long nonblocking write is partial"); close(p[0]); close(p[1]);
  /* One blocking write far larger than the pipe arrives whole. */
  pipe(p); k = fork(); if (!k) { close(p[0]); size_t n = 3000000; uint8_t *m = malloc(n); for (size_t i = 0; i < n; i++) m[i] = i * 7 + (i >> 9); _exit(write(p[1], m, n) != (ssize_t)n); }
  close(p[1]); size_t at = 0; while ((w = read(p[0], b, sizeof b)) > 0) { for (long i = 0; i < w && !bad; i++, at++) CHECK((uint8_t)b[i] == (uint8_t)(at * 7 + (at >> 9)), "long write byte %zu", at); } CHECK(at == 3000000, "long write %zu", at); waitpid(k, &st, 0); CHECK(!st, "long writer %x", st); close(p[0]);
  /* Four writers of tagged records up to PIPE_BUF: atomic and in order. */
  pipe(p); pid_t c[4]; for (int i = 0; i < 4; i++) if (!(c[i] = fork())) { close(p[0]); unsigned r = i + 1; uint32_t m[1024];
      for (uint32_t q = 0; q < 20000; q++) { uint32_t n = 3 + rand_r(&r) % 1000; m[0] = i; m[1] = q; m[2] = n; for (uint32_t j = 3; j < n; j++) m[j] = i * 1000003 + q * 7 + j; if (write(p[1], m, n * 4) != (long)n * 4) _exit(1); } _exit(0); }
  close(p[1]); uint32_t next[4] = {0}, m[1024]; long recs = 0; FILE *f = fdopen(p[0], "r");
  while (!bad && fread(m, 4, 3, f) == 3) { if (m[0] > 3 || m[2] > 1024 || m[1] != next[m[0]]++) { CHECK(0, "record header"); break; }
    if (fread(m + 3, 4, m[2] - 3, f) != m[2] - 3) { CHECK(0, "short record"); break; } for (uint32_t j = 3; j < m[2]; j++) if (m[j] != m[0] * 1000003 + m[1] * 7 + j) { CHECK(0, "record body"); break; } recs++; }
  fclose(f); CHECK(recs == 80000, "records %ld", recs); for (int i = 0; i < 4; i++) { waitpid(c[i], &st, 0); CHECK(!st, "writer %x", st); }
}
static double trip(int uid, int strict) { /* median same-CPU round trip, ns */
  int a[2], b[2], st; static double v[4001]; pipe(a); pipe(b); pid_t k = fork(); char x[64] = {0};
  if (!k) { if (uid && setuid(uid)) _exit(1); if (strict == 1 && prctl(53, 1, 4, 0, 0)) _exit(1); if (strict == 2) prctl(PR_SET_DUMPABLE, 0); for (int i = 0; i < 4001; i++) { if (read(a[0], x, 64) != 64) _exit(2); write(b[1], x, 64); } _exit(0); }
  for (int i = 0; i < 4001; i++) { double s = now(); write(a[1], x, 64); read(b[0], x, 64); v[i] = now() - s; }
  waitpid(k, &st, 0); CHECK(!st, "echo child %x", st); close(a[0]); close(a[1]); close(b[0]); close(b[1]);
  for (int i = 1; i < 4001; i++) { double t = v[i]; int j = i; for (; j && v[j - 1] > t; j--) v[j] = v[j - 1]; v[j] = t; } return v[2000]; }
static void barrier(void) {
  int g = prctl(52, 1, 0, 0, 0), st; if (!g) { puts("no IBPB on this CPU"); return; } CHECK(g == 3, "default speculation state %d", g);
  pid_t k = fork(); if (!k) { int e = 0; e |= prctl(53, 1, 4, 0, 0) != 0; e |= (prctl(52, 1, 0, 0, 0) != 5) << 1; e |= (prctl(53, 1, 2, 0, 0) != 0) << 2; e |= (prctl(53, 1, 8, 0, 0) != 0) << 3;
    pid_t c = fork(); if (!c) _exit(prctl(52, 1, 0, 0, 0) != 9 || prctl(53, 1, 2, 0, 0) != -1); int s; waitpid(c, &s, 0); e |= (s != 0) << 4; e |= (prctl(53, 1, 3, 0, 0) != -1) << 5; _exit(e); }
  waitpid(k, &st, 0); CHECK(!st, "speculation prctl %x", st);
  cpu_set_t s; CPU_ZERO(&s); CPU_SET(1, &s); sched_setaffinity(0, sizeof s, &s);
  double same = trip(0, 0), user = trip(1000, 0), ask = trip(0, 1), hide = trip(0, 2);
  printf("roundtrip ns: same user %.0f, other user %.0f, prctl %.0f, non-dumpable %.0f\n", same, user, ask, hide);
  CHECK(user > same * 1.5 && ask > same * 1.5 && hide > same * 1.5, "barrier missing across a boundary");
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("INIT_WAIT_PIPE_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0);
  waits(); pipes(); barrier(); printf("bad=%d\n", bad);
  puts(bad ? "INIT_WAIT_PIPE_BOOT: FAIL" : "INIT_WAIT_PIPE_BOOT: PASS"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('init-wait-pipe-boot', INIT, 'INIT_WAIT_PIPE_BOOT: PASS',
              filesystem='ext4', timeout=60, prepare_disk=prepare_disk)
    print('PASS')
