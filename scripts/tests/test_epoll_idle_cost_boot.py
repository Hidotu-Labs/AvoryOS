#!/usr/bin/env python3
"""CPU time that waiting epoll sets cost, like those of systemd and PipeWire.

A set of 60 quiet sockets is the reference. Adding /proc/swaps (systemd) or a
FIFO (systemd-logind) must not make waiting dearer. The cost of a thread that a
timer wakes every 21 ms (one audio period) is printed for comparison.
--host runs the checks on Linux.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static double cpu_us(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
struct job { int extra, period_ms; unsigned events; double us; int wakes; };
/* Wait for 4 s, as one call when there is no timer. */
static void *waiter(void *arg) {
  struct job *j = arg; int ep = epoll_create1(0), s[60]; struct epoll_event e = {.events = EPOLLIN}, got[8];
  for (int i = 0; i < 60; i += 2) { CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s + i), "socketpair"); for (int k = 0; k < 2; k++) CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, s[i + k], &e), "add"); }
  if (j->extra >= 0) { e.events = j->events; CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, j->extra, &e), "add extra errno=%d", errno); }
  int t = -1; if (j->period_ms) { t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK); long ns = j->period_ms * 1000000l; struct itimerspec it = {{0, ns}, {0, ns}}; timerfd_settime(t, 0, &it, 0); e.events = EPOLLIN; e.data.fd = t; epoll_ctl(ep, EPOLL_CTL_ADD, t, &e); }
  epoll_wait(ep, got, 8, 300); double c = cpu_us();
  if (t < 0) CHECK(epoll_wait(ep, got, 8, 4000) == 0, "a quiet set had an event");
  else for (int i = 0; i < 4000 / j->period_ms; i++) { unsigned long n; CHECK(epoll_wait(ep, got, 8, 1000) == 1, "timer"); read(t, &n, 8); j->wakes++; }
  j->us = cpu_us() - c; for (int i = 0; i < 60; i++) close(s[i]); if (t >= 0) close(t); close(ep); return 0;
}
static double run(const char *what, int extra, unsigned events, int period) {
  struct job j = {extra, period, events}; pthread_t t; pthread_create(&t, 0, waiter, &j); pthread_join(t, 0); printf("%-24s %8.0f us of CPU in 4 s\n", what, j.us); return j.us;
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); int guest = getpid() == 1; if (guest) { mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0); } puts("EPOLL_IDLE_COST: START");
  double base = run("60 sockets", -1, 0, 0);
  int s = open("/proc/swaps", O_RDONLY | O_CLOEXEC); CHECK(s >= 0, "swaps"); double swaps = run("... and /proc/swaps", s, EPOLLPRI, 0);
  char d[] = "/fifoXXXXXX", d2[] = "/tmp/fifoXXXXXX"; char *dir = mkdtemp(d) ? d : mkdtemp(d2), f[64]; CHECK(dir, "mkdtemp"); snprintf(f, 64, "%s/f", dir); CHECK(!mkfifo(f, 0600), "mkfifo");
  int r = open(f, O_RDONLY | O_NONBLOCK), w = open(f, O_WRONLY); CHECK(r >= 0 && w >= 0, "fifo"); double fifo = run("... and a FIFO", r, EPOLLIN, 0); unlink(f); rmdir(dir);
  double audio = run("... and a 21 ms timer", -1, 0, 21);
  /* 10 ms rescans cost about ten times the reference; allow for noise. */
  CHECK(swaps < base * 3 + 300, "/proc/swaps makes waiting dearer"); CHECK(fifo < base * 3 + 300, "a FIFO makes waiting dearer"); printf("timer wake-up: %.1f us\n", audio / 190);
  puts(bad ? "EPOLL_IDLE_COST: FAIL" : "EPOLL_IDLE_COST: PASS"); if (!guest) return bad != 0; sleep(1); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-pthread', '-w', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)], timeout=60).returncode)
    from boot_probe import run_probe
    run_probe('epoll-idle-cost-boot', INIT, 'EPOLL_IDLE_COST: PASS', timeout=60)
    print('PASS')
