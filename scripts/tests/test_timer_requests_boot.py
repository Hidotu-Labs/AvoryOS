#!/usr/bin/env python3
"""Boot check for timers that share one CPU's one-shot timer.

An interval timer or POSIX timer must fire on time even if other ticks came
first and nothing runs until it is due. A timerfd must not be delayed when the
scheduler moves its own deadline back, and hundreds of them must all fire.
"""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MS 1000000ll
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("\nFAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 * MS + t.tv_nsec; }
static void nap(int64_t ns) { struct timespec t = {ns / (1000 * MS), ns % (1000 * MS)}; while (nanosleep(&t, &t)); }
static volatile sig_atomic_t fired; static volatile int64_t at;
static void on_alarm(int s) { (void)s; at = now(); fired++; }
/* A child sleeps once on the same CPU: its tick comes before the timer's. */
static void one(const char *name, int posix) {
  int64_t worst = 0, early = 0;
  for (int i = 0; i < 12; i++) {
    int64_t due_ms = 80 + i * 7; fired = 0;
    sigset_t block, old; sigemptyset(&block); sigaddset(&block, SIGALRM); sigprocmask(SIG_BLOCK, &block, &old);
    pid_t p = fork(); if (!p) { nap(20 * MS); _exit(0); }
    int64_t t0 = now(); timer_t id;
    if (posix) { struct sigevent e = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM}; struct itimerspec v = {.it_value = {0, due_ms * MS}};
      CHECK(!timer_create(CLOCK_MONOTONIC, &e, &id), "timer_create"); CHECK(!timer_settime(id, 0, &v, 0), "timer_settime"); }
    else { struct itimerval v = {.it_value = {0, due_ms * 1000}}; CHECK(!setitimer(ITIMER_REAL, &v, 0), "setitimer"); }
    while (!fired) sigsuspend(&old);
    sigprocmask(SIG_SETMASK, &old, 0);
    int64_t late = at - t0 - due_ms * MS; if (late > worst) worst = late; if (late < early) early = late;
    if (posix) timer_delete(id); waitpid(p, 0, 0);
  }
  printf("\n%s: worst delay %lld us, earliest %lld us\n", name, (long long)worst / 1000, (long long)early / 1000);
  CHECK(worst < 10 * MS, "%s came %lld ms late", name, (long long)(worst / MS)); CHECK(early > -2 * MS, "%s came early", name); }
/* Short naps move the scheduler's deadline all the time. */
static void fd_timer(void) {
  pid_t p = fork(); if (!p) for (;;) nap(700000);
  int fd = timerfd_create(CLOCK_MONOTONIC, 0); int64_t worst = 0;
  for (int i = 0; i < 100; i++) { struct itimerspec v = {.it_value = {0, 9 * MS}}; int64_t t0 = now(); timerfd_settime(fd, 0, &v, 0);
    struct pollfd f = {fd, POLLIN, 0}; int n = poll(&f, 1, 3000); int64_t late = now() - t0 - 9 * MS; CHECK(n == 1, "timerfd never fired"); if (late > worst) worst = late; }
  kill(p, SIGKILL); waitpid(p, 0, 0); printf("\ntimerfd: worst delay %lld us\n", (long long)worst / 1000); CHECK(worst < 10 * MS, "timerfd came late"); }
/* Far more timers than one program needs, but not more than a desktop has. */
static void many(void) {
  enum { N = 300 }; int fd[N]; int64_t due[N], worst = 0; int got = 0;
  for (int i = 0; i < N; i++) { fd[i] = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK); CHECK(fd[i] >= 0, "timerfd %d not created", i);
    struct itimerspec v = {.it_value = {0, (200 + i % 90) * MS}}; due[i] = now() + v.it_value.tv_nsec; CHECK(!timerfd_settime(fd[i], 0, &v, 0), "timerfd_settime"); }
  for (int i = 0; i < N; i++) { struct pollfd f = {fd[i], POLLIN, 0}; uint64_t c = 0; CHECK(poll(&f, 1, 2000) == 1 && read(fd[i], &c, 8) == 8 && c == 1, "timerfd %d of %d never fired", i, N);
    got += c == 1; if (i % 90 == 89 && now() - due[i] > worst) worst = now() - due[i]; close(fd[i]); }
  printf("\nmany timerfds: %d of %d fired, worst delay %lld us\n", got, N, (long long)worst / 1000); }
/* CPU 0 delivers these signals. It is halted here, because only this program
 * runs, and has to hear about a timer that was set on another CPU. */
static void other_cpu(int cpu, int posix) {
  cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); if (sched_setaffinity(0, sizeof s, &s)) return;
  sigset_t block, old; sigemptyset(&block); sigaddset(&block, SIGALRM); sigprocmask(SIG_BLOCK, &block, &old);
  int64_t worst = 0; struct sigevent e = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM}; timer_t id; if (posix) CHECK(!timer_create(CLOCK_MONOTONIC, &e, &id), "timer_create");
  for (int i = 0; i < 8; i++) {
    int64_t due = (i % 2 ? 330 + i : 40) * MS, t0 = now(); fired = 0;
    if (i % 4 == 3) alarm(100), alarm(0); /* a cancelled timer must not hide the next one */
    if (posix) { struct itimerspec v = {.it_value = {0, due}}; timer_settime(id, 0, &v, 0); } else { struct itimerval v = {.it_value = {0, due / 1000}}; setitimer(ITIMER_REAL, &v, 0); }
    while (!fired) sigsuspend(&old);
    if (at - t0 - due > worst) worst = at - t0 - due; }
  if (posix) timer_delete(id); sigprocmask(SIG_SETMASK, &old, 0);
  printf("\n%s on CPU %d: worst delay %lld us\n", posix ? "timer_settime" : "setitimer", cpu, (long long)worst / 1000);
  CHECK(worst < 10 * MS, "%s set on CPU %d came %lld ms late", posix ? "timer_settime" : "setitimer", cpu, (long long)(worst / MS)); }
int main(void) {
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); sleep(6);
  puts("TIMER_REQUESTS_BOOT: START");
  struct sigaction sa = {.sa_handler = on_alarm}; sigaction(SIGALRM, &sa, 0);
  for (int c = 1; c < 4; c++) { other_cpu(c, 0); other_cpu(c, 1); }
  cpu_set_t s; CPU_ZERO(&s); CPU_SET(0, &s); sched_setaffinity(0, sizeof s, &s);
  one("setitimer", 0); one("timer_settime", 1); fd_timer(); many();
  puts(bad ? "\nTIMER_REQUESTS_BOOT: FAIL" : "\nTIMER_REQUESTS_BOOT: PASS"); fflush(stdout); sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
'''

if __name__ == '__main__':
    run_probe('timer-requests-boot', INIT, 'TIMER_REQUESTS_BOOT: PASS', timeout=60)
    print('PASS')
