#!/usr/bin/env python3
"""Programs that handle SIGSEGV on purpose, as Java and Wine do.

A fault belongs to the thread that made it. Two threads faulting together used
to lose one of the signals, and the kernel then killed the program at its next
fault. Leaving a handler with siglongjmp() had the same result.

--host only compiles the program and runs it on this machine.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r"""
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGES 64
static char *volatile area; /* set before the fault that needs it */
static volatile int stop, count, ticks;
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void handle(int sig, void (*f)(int, siginfo_t *, void *), int flags) {
    struct sigaction sa = {.sa_sigaction = f, .sa_flags = SA_SIGINFO | flags};
    sigaction(sig, &sa, NULL);
}
static void touch(int page) { *(volatile char *)(area + page * 4096) = 1; }
static void map(int prot) {
    area = mmap(NULL, PAGES * 4096, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

/* Leave the handler with siglongjmp(), each time from another address. */
static sigjmp_buf env;
static void jump(int s, siginfo_t *i, void *u) {
    (void)s; (void)u;
    if (i->si_addr != area + (count % PAGES) * 4096) _exit(3);
    siglongjmp(env, 1);
}
static int longjump(void) {
    handle(SIGSEGV, jump, 0);
    map(PROT_NONE);
    for (count = 0; count < 1000; count++)
        if (!sigsetjmp(env, 1)) { touch(count % PAGES); return 1; }
    return 0;
}

/* The handler makes the page usable, as a garbage collector does. */
static void repair(int s, siginfo_t *i, void *u) {
    (void)s; (void)u;
    count++;
    mprotect((void *)((unsigned long)i->si_addr & ~4095ul), 4096, PROT_READ | PROT_WRITE);
}
static int fixed(void) {
    handle(SIGSEGV, repair, 0);
    map(PROT_NONE);
    for (int i = 0; i < PAGES; i++) touch(i);
    return count != PAGES;
}

/* Several threads fault on the same pages while access comes and goes. */
static void again(int s, siginfo_t *i, void *u) {
    (void)s; (void)u;
    char *a = i->si_addr;
    if (a < area || a >= area + PAGES * 4096) _exit(3);
}
static void *reader(void *arg) {
    (void)arg;
    while (!stop) for (int i = 0; i < PAGES; i++) (void)*(volatile char *)(area + i * 4096);
    return NULL;
}
static int threads(void) {
    pthread_t t[3];
    handle(SIGSEGV, again, 0);
    map(PROT_READ | PROT_WRITE);
    for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, reader, NULL);
    for (double end = now() + 8; now() < end;) {
        madvise(area, PAGES * 4096, MADV_DONTNEED);
        for (int i = 0; i < PAGES; i++) touch(i);
        mprotect(area, PAGES * 4096, PROT_NONE);
        for (volatile int i = 0; i < 2000; i++) ;
        mprotect(area, PAGES * 4096, PROT_READ | PROT_WRITE);
        for (volatile int i = 0; i < 2000; i++) ;
    }
    stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    return 0;
}

/* A fault inside the handler, allowed by SA_NODEFER. */
static void nested(int s, siginfo_t *i, void *u) {
    int depth = ++count;
    if (depth < 4) touch(depth);
    if (i->si_addr != area + (depth - 1) * 4096) _exit(3);
    repair(s, i, u);
}
static int nodefer(void) {
    handle(SIGSEGV, nested, SA_NODEFER);
    map(PROT_NONE);
    touch(0);
    return count != 8; /* four faults, counted once here and once in repair() */
}

/* A timer signal with a lower number arrives around the faults. */
static void tick(int s, siginfo_t *i, void *u) { (void)s; (void)i; (void)u; ticks++; }
static int timer(void) {
    struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGHUP};
    struct itimerspec it = {{0, 1000000}, {0, 1000000}};
    timer_t id;
    handle(SIGHUP, tick, SA_RESTART);
    handle(SIGSEGV, repair, 0);
    map(PROT_NONE);
    if (timer_create(CLOCK_MONOTONIC, &ev, &id) || timer_settime(id, 0, &it, NULL)) return 2;
    int want = 0;
    for (double end = now() + 3; now() < end;) {
        for (int i = 0; i < PAGES; i++) touch(i);
        want += PAGES;
        mprotect(area, PAGES * 4096, PROT_NONE);
    }
    return count != want || !ticks;
}

/* Linux ends the program with SIGSEGV when the signal cannot be handled. */
static int blocked(void) {
    sigset_t s;
    sigemptyset(&s); sigaddset(&s, SIGSEGV);
    handle(SIGSEGV, again, 0);
    sigprocmask(SIG_BLOCK, &s, NULL);
    map(PROT_NONE); touch(0);
    return 0;
}
static int ignored(void) { signal(SIGSEGV, SIG_IGN); map(PROT_NONE); touch(0); return 0; }
static int plain(void) { signal(SIGSEGV, SIG_DFL); map(PROT_NONE); touch(0); return 0; }

int main(void) {
    struct { const char *name; int (*f)(void); int sig; } t[] = {
        {"longjump", longjump, 0}, {"fixed", fixed, 0}, {"threads", threads, 0},
        {"nodefer", nodefer, 0}, {"timer", timer, 0}, {"blocked", blocked, SIGSEGV},
        {"ignored", ignored, SIGSEGV}, {"plain", plain, SIGSEGV}};
    int failed = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        int st = 0;
        pid_t p = fork();
        if (!p) { alarm(12); _exit(t[i].f()); }
        waitpid(p, &st, 0);
        int ok = t[i].sig ? WIFSIGNALED(st) && WTERMSIG(st) == t[i].sig
                          : WIFEXITED(st) && !WEXITSTATUS(st);
        printf("SEGV: %s %s (status %#x)\n", t[i].name, ok ? "ok" : "BAD", st);
        failed |= !ok;
    }
    printf("SEGV: %s\n", failed ? "FAIL" : "PASS");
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
    run_probe('segv-handler-boot', INIT, 'SEGV: PASS', timeout=60,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0')
    print('PASS')
