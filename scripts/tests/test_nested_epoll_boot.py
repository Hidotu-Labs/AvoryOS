#!/usr/bin/env python3
"""Boot check for epoll sets inside epoll sets and for futex broadcasts.

An inner set announces every event to the sets that watch it, so an
edge-triggered outer watch must report an event that arrives while an earlier
one is still queued inside. Loops of watches are refused with ELOOP. The futex
part wakes many waiters at once while the word changes under them; a lost
wake-up leaves a waiter asleep. `--host` runs the checks on Linux.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int add(int ep, int fd, unsigned ev) { struct epoll_event e = {.events = ev}; return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) ? errno : 0; }
static int wait1(int ep, int t) { struct epoll_event e; return epoll_wait(ep, &e, 1, t); }
static double fired;
static void *later(void *fd) { usleep(400000); fired = ms(); if (write((int)(intptr_t)fd, "x", 1) != 1) bad++; return 0; }
static void nested(void) {
  int p[6][2], in = epoll_create1(0), mid = epoll_create1(0), out = epoll_create1(0);
  for (int i = 0; i < 6; i++) CHECK(!pipe(p[i]) && !add(in, p[i][0], EPOLLIN), "pipe %d", i);
  CHECK(!add(mid, in, EPOLLIN | EPOLLET) && !add(out, mid, EPOLLIN), "nested add");
  CHECK(add(in, in, EPOLLIN) == EINVAL, "self watch"); CHECK(add(in, out, EPOLLIN) == ELOOP, "loop of three"); CHECK(add(in, mid, EPOLLIN) == ELOOP, "loop of two");
  int late = 0; double worst = 0;
  for (int i = 0; i < 6; i++) { /* nothing is read: the earlier events stay queued inside */
    pthread_t t; int fd = p[i][1];
    pthread_create(&t, 0, later, (void *)(intptr_t)fd);
    int n = wait1(mid, 3000); double d = ms() - fired; pthread_join(t, 0);
    CHECK(n == 1, "event %d not seen outside", i); if (d > 15) late++; if (d > worst) worst = d;
    CHECK(wait1(mid, 0) == 0, "event %d seen twice", i);
  }
  CHECK(late <= 2, "%d of 6 events late, worst %.1f ms", late, worst); printf("nested: worst %.2f ms\n", worst);
}
enum { WAITERS = 48, ROUNDS = 1500 };
static uint32_t gate, arrived; static long early, idle_wakes;
static long fut(uint32_t *u, int op, uint32_t v, void *t) { long r = syscall(SYS_futex, u, op, v, t, 0, 0); return r < 0 ? -errno : r; }
static void *waiter(void *x) {
  (void)x;
  for (uint32_t r = 0; r < ROUNDS; r++) {
    if (__atomic_add_fetch(&arrived, 1, __ATOMIC_SEQ_CST) % WAITERS == 0) fut(&arrived, 129, 1, 0);
    while (__atomic_load_n(&gate, __ATOMIC_SEQ_CST) == r) {
      struct timespec t = {5, 0}; long e = fut(&gate, 128, r, &t);
      if (e == -EAGAIN) __atomic_add_fetch(&early, 1, __ATOMIC_RELAXED);
      if (e == -ETIMEDOUT) { __atomic_add_fetch(&bad, 1, __ATOMIC_RELAXED); printf("FAILED lost wake-up in round %u\n", r); }
      if (e == 0 && __atomic_load_n(&gate, __ATOMIC_SEQ_CST) == r) __atomic_add_fetch(&idle_wakes, 1, __ATOMIC_RELAXED);
    }
  }
  return 0;
}
static void broadcast(void) {
  pthread_t t[WAITERS]; for (int i = 0; i < WAITERS; i++) CHECK(!pthread_create(&t[i], 0, waiter, 0), "create");
  double t0 = ms();
  for (uint32_t r = 0; r < ROUNDS; r++) {
    uint32_t a; while ((a = __atomic_load_n(&arrived, __ATOMIC_SEQ_CST)) < (r + 1) * WAITERS) { struct timespec s = {5, 0}; if (fut(&arrived, 128, a, &s) == -ETIMEDOUT) { __atomic_add_fetch(&bad, 1, __ATOMIC_RELAXED); printf("FAILED main waited 5 s in round %u\n", r); } }
    __atomic_store_n(&gate, r + 1, __ATOMIC_SEQ_CST); fut(&gate, 129, 0x7fffffff, 0);
    if (r % 250 == 249) printf("round %u at %.0f ms, %ld woken for nothing\n", r + 1, ms() - t0, idle_wakes);
  }
  for (int i = 0; i < WAITERS; i++) pthread_join(t[i], 0);
  printf("broadcast: %d rounds of %d in %.0f ms, %ld value already changed\n", ROUNDS, WAITERS, ms() - t0, early);
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("NESTED_EPOLL: START"); nested(); broadcast();
  printf("NESTED_EPOLL: %s\n", bad ? "FAIL" : "PASS"); if (getpid() == 1) { sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
  return bad != 0;
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-pthread', '-Wall', '-Wno-misleading-indentation', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)], timeout=120).returncode)
    from boot_probe import run_probe
    run_probe('nested-epoll-boot', INIT, 'NESTED_EPOLL: PASS', timeout=120)
    print('PASS')
