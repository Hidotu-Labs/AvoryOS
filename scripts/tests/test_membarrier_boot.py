#!/usr/bin/env python3
"""membarrier() must make the other CPUs order their memory accesses.

It used to report success and do nothing. Programs then leave the barrier out
of their fast path for nothing in return: Wine's FlushProcessWriteBuffers()
does that.

Two threads each write their own word and read the other's. Both missing the
other's write is impossible if one of them calls membarrier() in between. The
same loop without the call shows that this machine does reorder.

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
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { QUERY = 0, GLOBAL = 1, GLOBAL_EXP = 2, REG_GLOBAL = 4, PRIVATE = 8, REG_PRIVATE = 16, NONE = -1 };
static struct { volatile int v; char pad[124]; } x, y, go, seen;
static volatile int stop;
static int failed;

static long barrier(int cmd) { return syscall(SYS_membarrier, cmd, 0, 0); }
static void check(const char *what, long got, long want) {
    if (got != want) { failed = 1; printf("MEMBARRIER: %s: got %ld, expected %ld\n", what, got, want); }
}
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void pin(int cpu) {
    cpu_set_t s;
    CPU_ZERO(&s); CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof s, &s);
}
/* The fast side has no barrier: result 1 means it missed the write to y. */
static void *fast(void *arg) {
    int round = 0;
    (void)arg;
    pin(1);
    for (;;) {
        while (go.v == round) if (stop) return NULL;
        round = go.v;
        x.v = 1;
        __asm__ volatile("" ::: "memory");
        int r = y.v;
        seen.v = round * 2 + !r;
    }
}
static unsigned long litmus(int cmd, const char *name) {
    pthread_t t;
    unsigned long both = 0, rounds = 0;
    double spent = 0;
    unsigned seed = 1;
    go.v = seen.v = stop = 0;
    pthread_create(&t, NULL, fast, NULL);
    double end = now() + 5;
    while (now() < end)
        for (int i = 0; i < 200; i++) {
            x.v = y.v = 0;
            __sync_synchronize();
            int round = (int)++rounds;
            seed = seed * 1103515245 + 12345;
            go.v = round;
            for (volatile unsigned d = (seed >> 16) % 60; d; d--) ;
            y.v = 1;
            __asm__ volatile("" ::: "memory");
            if (cmd != NONE && barrier(cmd)) { failed = 1; break; }
            int missed = !x.v;
            while (seen.v / 2 != round) ;
            both += missed && (seen.v & 1);
        }
    stop = 1;
    pthread_join(t, NULL);
    if (cmd != NONE) {
        double begin = now();
        for (int i = 0; i < 20000; i++) barrier(cmd);
        spent = (now() - begin) / 20000 * 1e9;
    }
    printf("MEMBARRIER: %s: %lu rounds, %lu reordered, idle call %.0f ns\n", name, rounds, both, spent);
    return both;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "after-exec"))
        return barrier(PRIVATE) == -1 && errno == EPERM ? 0 : 1;
    const char *self = getpid() == 1 ? "/bin/probe-init" : "/proc/self/exe"; /* the guest has no /proc */
    puts("MEMBARRIER: START");
    long all = GLOBAL | GLOBAL_EXP | REG_GLOBAL | PRIVATE | REG_PRIVATE;
    check("query", barrier(QUERY) & all, all);
    check("before registering", barrier(PRIVATE) == -1 ? errno : 0, EPERM);
    check("unknown command", barrier(1 << 20) == -1 ? errno : 0, EINVAL);
    check("flags", syscall(SYS_membarrier, PRIVATE, 4, 0) == -1 ? errno : 0, EINVAL);
    check("register", barrier(REG_PRIVATE), 0);
    check("register global", barrier(REG_GLOBAL), 0);
    check("private", barrier(PRIVATE), 0);
    for (int run_exec = 0; run_exec < 2; run_exec++) {
        int status = -1;
        pid_t pid = fork();
        if (!pid) {
            if (!run_exec) _exit(barrier(PRIVATE) ? 1 : 0);
            execl(self, "probe", "after-exec", (char *)NULL);
            _exit(2);
        }
        waitpid(pid, &status, 0);
        check(run_exec ? "exec forgets the registration" : "fork keeps the registration", status, 0);
    }
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) { failed = 1; puts("MEMBARRIER: needs two CPUs"); }
    else {
        pin(0);
        if (!litmus(NONE, "no barrier")) { failed = 1; puts("MEMBARRIER: nothing reordered, the test proves nothing"); }
        check("private reordered", litmus(PRIVATE, "private"), 0);
        check("global reordered", litmus(GLOBAL_EXP, "global expedited"), 0);
    }
    printf("MEMBARRIER: %s\n", failed ? "FAIL" : "PASS");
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
    run_probe('membarrier-boot', INIT, 'MEMBARRIER: PASS', timeout=90,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0')
    print('PASS')
