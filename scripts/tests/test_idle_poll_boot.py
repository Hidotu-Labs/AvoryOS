#!/usr/bin/env python3
"""Boot check that polling idle CPUs never lose a wakeup and still halt.

Every hand-off is timed: a lost wakeup shows up as a hang or as a round trip
that only a later timer tick rescued. The host then measures how much CPU the
quiet guest burns.
"""
import os
import threading
import time
from pathlib import Path

from boot_probe import ROOT, run_probe
from test_file_fault_cluster_boot import prepare_disk

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int fails;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); if (sched_setaffinity(0, sizeof s, &s)) perror("affinity"); }
static void spin_us(int us) { double e = now() + us / 1e3; while (now() < e); }
struct shared { int turn; unsigned long trips; double worst; int late; };
#define LATE_MS 100
static void note(struct shared *s, double ms) { if (ms > s->worst) s->worst = ms; if (ms > LATE_MS) s->late++; s->trips++; }
/* mode 0 pipe, 1 futex, 2 pipe with affinity moves, 3 pipe with varying gaps
 * around the polling window, so wakeups race with its end. */
static void pair(int mode, int a, int b, struct shared *s, double ms) {
  int p[2], q[2]; pipe(p); pipe(q); pid_t c = fork(); char x = 0;
  if (!c) { close(p[1]); close(q[0]); pin(b); for (unsigned i = 0;; i++) {
      if (mode == 1) { while (__atomic_load_n(&s->turn, 5) != 1) syscall(SYS_futex, &s->turn, FUTEX_WAIT, 0, 0, 0, 0); __atomic_store_n(&s->turn, 0, 5); syscall(SYS_futex, &s->turn, FUTEX_WAKE, 1, 0, 0, 0); if (s->late < 0) _exit(0); continue; }
      if (read(p[0], &x, 1) != 1) _exit(0); if (mode == 2 && i % 64 == 0) pin((b + i / 64) % 4); if (mode == 3) spin_us(i % 24); if (write(q[1], &x, 1) != 1) _exit(0); } }
  close(p[0]); close(q[1]); pin(a); double end = now() + ms; unsigned i = 0;
  while (now() < end) { if (mode == 3) spin_us((i * 7) % 40); double t = now();
    if (mode == 1) { __atomic_store_n(&s->turn, 1, 5); syscall(SYS_futex, &s->turn, FUTEX_WAKE, 1, 0, 0, 0); while (__atomic_load_n(&s->turn, 5) != 0) syscall(SYS_futex, &s->turn, FUTEX_WAIT, 1, 0, 0, 0); }
    else { write(p[1], &x, 1); if (read(q[0], &x, 1) != 1) break; }
    note(s, now() - t); if (mode == 2 && ++i % 96 == 0) pin((a + i / 96) % 4); else if (mode != 2) i++; }
  close(p[1]); kill(c, SIGKILL); waitpid(c, 0, 0); }
static volatile sig_atomic_t got; static void onsig(int s) { (void)s; got++; }
/* Short sleeps and signals that land while the CPU polls. */
static void timers(int cpu, struct shared *s, double ms) { pin(cpu); double end = now() + ms; unsigned r = cpu + 1;
  while (now() < end) { r = r * 1103515245 + 12345; long us = 1 + (r >> 16) % 60; struct timespec t = {0, us * 1000}; double a = now(); nanosleep(&t, 0); double d = now() - a; if (d * 1e3 < us) { s->late++; } note(s, d); } }
static void signals(int a, int b, struct shared *s, double ms) { sigset_t m, o; sigemptyset(&m); sigaddset(&m, SIGUSR1); sigprocmask(SIG_BLOCK, &m, &o); struct sigaction sa = {.sa_handler = onsig}; sigaction(SIGUSR1, &sa, 0); pid_t parent = getpid(), c = fork();
  if (!c) { pin(b); for (;;) { got = 0; while (!got) sigsuspend(&o); kill(parent, SIGUSR1); } }
  pin(a); double end = now() + ms; while (now() < end) { double t = now(); got = 0; kill(c, SIGUSR1); while (!got) sigsuspend(&o); note(s, now() - t); } kill(c, SIGKILL); waitpid(c, 0, 0); }
static void run(const char *name, int n, void (*f)(int, struct shared *)) {
  int fd = memfd_create("s", 0); ftruncate(fd, 4096 * n); struct shared *s = mmap(0, 4096 * n, 3, MAP_SHARED, fd, 0); close(fd); pid_t p[16]; for (int i = 0; i < n; i++) if (!(p[i] = fork())) { setpgid(0, 0); f(i, (void *)((char *)s + 4096 * i)); _exit(0); }
  int left = n, st; double end = now() + 9000; while (left && now() < end) { pid_t q; while ((q = waitpid(-1, &st, WNOHANG)) > 0) for (int i = 0; i < n; i++) if (p[i] == q) { p[i] = 0; left--; if (st) { fails++; printf("FAILED %s %d status %x\n", name, i, st); } } usleep(5000); }
  unsigned long trips = 0; double w = 0; int late = 0; for (int i = 0; i < n; i++) { struct shared *k = (void *)((char *)s + 4096 * i); trips += k->trips; if (k->worst > w) w = k->worst; late += k->late; if (p[i]) { printf("FAILED %s %d stuck after %lu\n", name, i, k->trips); kill(-p[i], SIGKILL); fails++; } else if (!k->trips) { fails++; printf("FAILED %s %d made no progress\n", name, i); } }
  if (late) { fails++; printf("FAILED %s late=%d\n", name, late); } printf("%-22s trips %lu worst %.2f ms\n", name, trips, w); }
#define T 2500
static void f_one(int i, struct shared *s) { (void)i; pair(0, 0, 1, s, T); }
static void f_gaps(int i, struct shared *s) { pair(3, i * 2, i * 2 + 1, s, T); }
static void f_many(int i, struct shared *s) { pair(i & 1, i % 4, (i / 4 + 1 + i) % 4, s, T); }
static void f_futex(int i, struct shared *s) { pair(1, i * 2, i * 2 + 1, s, T); }
static void f_move(int i, struct shared *s) { pair(2, i, i + 1, s, T); }
static void f_timer(int i, struct shared *s) { if (i < 4) timers(i, s, T); else pair(0, 0, i - 3, s, T); }
static void f_sig(int i, struct shared *s) { signals(i, i + 2, s, T); }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("IDLE_POLL_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0);
  run("one pair", 1, f_one); run("gaps near the window", 2, f_gaps); run("futex pairs", 2, f_futex); run("12 mixed pairs", 12, f_many); run("moving pairs", 3, f_move); run("timers and pipes", 7, f_timer); run("signals", 2, f_sig);
  puts("QUIET BEGIN"); sleep(6); puts("QUIET END");
  printf("fails=%d\n", fails); puts(fails ? "IDLE_POLL_BOOT: FAIL" : "IDLE_POLL_BOOT: PASS"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

NAME = 'idle-poll-boot'
usage = {}


def qemu_ticks():
    """CPU ticks of the QEMU started by this process (any depth below it)."""
    stats = {}
    for d in Path('/proc').iterdir():
        if d.name.isdigit():
            try:
                raw = (d / 'stat').read_text()
            except OSError:
                continue
            f = raw.rsplit(')', 1)[1].split()
            stats[int(d.name)] = (raw.split('(', 1)[1], int(f[1]), int(f[11]) + int(f[12]))
    for pid, (comm, parent, ticks) in stats.items():
        if comm.startswith('qemu'):
            while parent in stats and parent != os.getpid():
                parent = stats[parent][1]
            if parent == os.getpid():
                return ticks
    return None


def watch():
    log = ROOT / 'build' / NAME / 'serial.log'
    start = time.time()
    while time.time() - start < 100:
        if log.exists() and log.stat().st_mtime >= start and b'QUIET BEGIN' in log.read_bytes():
            time.sleep(1)
            a = qemu_ticks()
            time.sleep(4)
            b = qemu_ticks()
            if a is not None and b is not None:
                usage['percent'] = (b - a) / os.sysconf('SC_CLK_TCK') / 4 * 100
            return
        time.sleep(0.05)


if __name__ == '__main__':
    t = threading.Thread(target=watch, daemon=True)
    t.start()
    run_probe(NAME, INIT, 'IDLE_POLL_BOOT: PASS', filesystem='ext4', timeout=75,
              prepare_disk=prepare_disk)
    t.join(5)
    if 'percent' not in usage:
        raise SystemExit('FAIL: could not measure the quiet guest')
    print(f"quiet guest used {usage['percent']:.1f}% of one host CPU")
    if usage['percent'] > 20:
        raise SystemExit('FAIL: idle CPUs do not halt')
    print('PASS')
