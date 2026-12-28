#!/usr/bin/env python3
"""A signal sent to a thread that is just going to sleep must interrupt it.

FUTEX_WAIT, FUTEX_LOCK_PI and pipe reads marked the thread BLOCKED without
looking for a signal that had arrived a moment earlier; the sender saw a
running thread and woke nobody, so the thread slept on the signal. glibc's
setuid() family signals every thread and waits for each to answer: Xwayland
hung there at login and Plasma stayed on its splash screen.

The main thread sends the next signal as soon as the handler has run, which
lands around the moment the target goes back to sleep.

--host only compiles the program and runs it on this machine.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SECONDS 6
enum { FUTEX, FUTEX_PI, PIPE, KINDS };
static const char *name[KINDS] = {"futex_wait", "futex_lock_pi", "pipe_read"};
static uint32_t word, pi;
static int fds[2];
static volatile unsigned long handled;
static volatile int target, stop;

static void on_signal(int s) { (void)s; __sync_fetch_and_add(&handled, 1); }
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void *sleeper(void *arg) {
    int kind = (int)(intptr_t)arg;
    char c;
    target = syscall(SYS_gettid);
    while (!stop) {
        if (kind == FUTEX) syscall(SYS_futex, &word, 128 /* WAIT|PRIVATE */, 0, NULL, NULL, 0);
        else if (kind == FUTEX_PI) syscall(SYS_futex, &pi, 134 /* LOCK_PI|PRIVATE */, 0, NULL, NULL, 0);
        else if (read(fds[0], &c, 1) == 1) break;
    }
    return NULL;
}
int main(void) {
    int failed = 0;
    struct sigaction sa = {.sa_handler = on_signal};
    setvbuf(stdout, NULL, _IOLBF, 0);
    sigaction(SIGUSR1, &sa, NULL);
    if (pipe(fds)) return 1;
    pi = syscall(SYS_gettid); /* this thread owns the PI lock throughout */
    for (int kind = 0; kind < KINDS; kind++) {
        pthread_t t;
        unsigned long sent = 0, lost = 0;
        unsigned seed = 1;
        handled = 0; target = 0; stop = 0;
        pthread_create(&t, NULL, sleeper, (void *)(intptr_t)kind);
        while (!target) sched_yield();
        double end = now() + SECONDS;
        while (now() < end && lost < 3) {
            seed = seed * 1103515245 + 12345;
            for (volatile unsigned i = (seed >> 16) % 2000; i; i--) ;
            unsigned long before = handled;
            syscall(SYS_tgkill, getpid(), target, SIGUSR1);
            sent++;
            double limit = now() + 1;
            while (handled == before && now() < limit) ;
            if (handled == before) {
                lost++;
                printf("FUTEX_SIGNAL: %s slept on signal %lu\n", name[kind], sent);
                /* The next signal finds it blocked and wakes it. */
            }
        }
        stop = 1;
        /* Linux restarts LOCK_PI after a signal, so only the lock ends it. */
        if (kind == FUTEX_PI) syscall(SYS_futex, &pi, 135 /* UNLOCK_PI|PRIVATE */, 0, NULL, NULL, 0);
        for (int i = 0; i < 50; i++) { /* let the loop see `stop` */
            syscall(SYS_tgkill, getpid(), target, SIGUSR1);
            usleep(2000);
        }
        pthread_join(t, NULL);
        printf("FUTEX_SIGNAL: %s sent=%lu lost=%lu\n", name[kind], sent, lost);
        if (lost || sent < 100) failed = 1;
    }
    printf("FUTEX_SIGNAL: %s\n", failed ? "FAIL" : "PASS");
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return failed;
}
"""

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-Wall', '-pthread', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    from boot_probe import run_probe
    run_probe('futex-signal-boot', INIT, 'FUTEX_SIGNAL: PASS', timeout=90,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0')
    print('PASS')
