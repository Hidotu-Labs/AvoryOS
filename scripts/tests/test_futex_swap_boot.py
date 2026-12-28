#!/usr/bin/env python3
"""Futex calls on a word that keeps being swapped out.

The kernel used to read the futex word with a plain access while it held the
hash bucket spinlock. If the page was in zram, the fault opened interrupts and
the thread could be switched out with the bucket locked: every waker then spun
with interrupts masked (LOCKDIAG "cpu N stopped taking timer ticks", waiting in
futex_wake_key). One thread pages the word out in a loop, the others wait,
wake, requeue and lock on it.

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
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SECONDS 20
#define WORKERS 12
enum { WAIT = 128, WAKE = 129, CMP_REQUEUE = 132, LOCK_PI = 134, UNLOCK_PI = 135 };

static uint32_t *words; /* [0] wait, [1] requeue target, [2] PI lock */
static volatile int stop;
static volatile long ops[4], errors, held;

static long fut(uint32_t *u, int op, uint32_t v, const void *t, uint32_t *u2, uint32_t v3) {
    long r = syscall(SYS_futex, u, op, v, t, u2, v3);
    return r < 0 ? -errno : r;
}
static void bad(const char *what, long r) {
    if (__sync_fetch_and_add(&errors, 1) < 10)
        printf("FUTEX_SWAP: %s returned %ld\n", what, r);
}
static void *pager(void *a) {
    (void)a;
    while (!stop) {
        madvise(words, 4096, 21 /* MADV_PAGEOUT */);
        sched_yield();
    }
    return NULL;
}
static void *worker(void *arg) {
    int kind = (int)(intptr_t)arg % 4;
    struct timespec ms = {0, 1000000};
    while (!stop) {
        long r;
        if (kind == 0) {
            r = fut(words, WAIT, 0, &ms, NULL, 0);
            if (r && r != -ETIMEDOUT && r != -EINTR) bad("wait", r);
        } else if (kind == 1) {
            r = fut(words, WAKE, 1, NULL, NULL, 0);
            if (r < 0) bad("wake", r);
            r = fut(words, CMP_REQUEUE, 1, (void *)1, words + 1, 0);
            if (r < 0) bad("cmp_requeue", r);
            fut(words + 1, WAKE, 8, NULL, NULL, 0);
        } else if (kind == 2) {
            struct { uint64_t val, uaddr; uint32_t flags, reserved; } w[2] = {
                {0, (uintptr_t)words, 2 | 128, 0}, {0, (uintptr_t)(words + 1), 2 | 128, 0}};
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            t.tv_nsec += 1000000;
            if (t.tv_nsec >= 1000000000) t.tv_nsec -= 1000000000, t.tv_sec++;
            r = syscall(449, w, 2, 0, &t, CLOCK_MONOTONIC);
            if (r < 0 && errno != ETIMEDOUT && errno != EINTR) bad("waitv", -errno);
        } else {
            r = fut(words + 2, LOCK_PI, 0, NULL, NULL, 0);
            if (r == -EINTR || r == -EAGAIN) continue;
            if (r) { bad("lock_pi", r); continue; }
            if (__sync_add_and_fetch(&held, 1) != 1) bad("lock_pi: two owners", held);
            __sync_sub_and_fetch(&held, 1);
            r = fut(words + 2, UNLOCK_PI, 0, NULL, NULL, 0);
            if (r) bad("unlock_pi", r);
        }
        __sync_add_and_fetch(&ops[kind], 1);
    }
    return NULL;
}
int main(void) {
    pthread_t t[WORKERS + 1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    words = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(words + 16, 0x5a, 1024);

    /* A bad word must give EFAULT, not a kernel panic. */
    uint32_t *none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    long r;
    if ((r = fut(none, WAIT, 0, NULL, NULL, 0)) != -EFAULT) bad("wait on PROT_NONE", r);
    if ((r = fut(none, LOCK_PI, 0, NULL, NULL, 0)) != -EFAULT) bad("lock_pi on PROT_NONE", r);
    if ((r = fut(none, CMP_REQUEUE, 1, (void *)1, words, 0)) != -EFAULT) bad("requeue on PROT_NONE", r);

    pthread_create(&t[WORKERS], NULL, pager, NULL);
    for (long i = 0; i < WORKERS; i++) pthread_create(&t[i], NULL, worker, (void *)i);
    for (int s = 0; s < SECONDS; s++) {
        sleep(1);
        printf("FUTEX_SWAP: %2d s wait=%ld wake=%ld waitv=%ld pi=%ld\n", s + 1,
               ops[0], ops[1], ops[2], ops[3]);
    }
    stop = 1;
    for (int i = 0; i <= WORKERS; i++) pthread_join(t[i], NULL);
    for (int i = 0; i < 4; i++) if (!ops[i]) bad("no progress in worker kind", i);
    printf("FUTEX_SWAP: %s\n", errors ? "FAIL" : "PASS");
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return errors != 0;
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
    run_probe('futex-swap-boot', INIT, 'FUTEX_SWAP: PASS', timeout=90,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0')
    print('PASS')
