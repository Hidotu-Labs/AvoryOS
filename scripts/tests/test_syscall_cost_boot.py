#!/usr/bin/env python3
"""Clock reads of i386 programs, system call filters and memory-limited groups:
correct results, and no large cost per call or page fault."""
from pathlib import Path
import shutil
import subprocess

from boot_probe import ROOT, run_probe

# Runs as i386 and again as x86-64.
CHILD = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static long long ns(struct timespec t) { return t.tv_sec * 1000000000ll + t.tv_nsec; }
static long long mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return ns(t); }
static long long raw(int id) { struct timespec t = {0}; CHECK(!syscall(SYS_clock_gettime, id, &t), "clock %d: %d", id, errno); return ns(t); }
static void clocks(void) {
  CHECK(getauxval(AT_SYSINFO_EHDR), "no clock page");
  static const int ids[] = {0, 1, 4, 5, 6, 7};
  for (int k = 0; k < 6; k++) for (int i = 0; i < 2000; i++) {
    struct timespec t; long long a = raw(ids[k]); clock_gettime(ids[k], &t); long long b = raw(ids[k]);
    /* Coarse clocks may lag by a tick. */
    CHECK(ns(t) >= a - 20000000 && ns(t) <= b + 20000000, "clock %d: %lld %lld %lld", ids[k], a, ns(t), b);
  }
  struct timespec c; CHECK(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c), "cpu clock"); CHECK(clock_gettime(99, &c) < 0 && errno == EINVAL, "bad clock id");
  struct timeval tv; gettimeofday(&tv, 0); CHECK(llabs(tv.tv_sec - (long long)time(0)) <= 1, "time");
  for (int p = 0; p < 4; p++) if (!fork()) { long long last = 0; for (int i = 0; i < 2000000; i++) { long long n = mono(); if (n < last) _exit(1); last = n; } _exit(0); }
  for (int p = 0; p < 4; p++) { int st; wait(&st); CHECK(!st, "the clock went backwards"); }
  long long t = mono(); for (int i = 0; i < 1000000; i++) mono(); t = mono() - t;
  long long u = mono(); for (int i = 0; i < 100000; i++) raw(1); u = mono() - u;
  printf("clock read: page %lld ns, system call %lld ns\n", t / 1000000, u / 100000); CHECK(t / 1000000 * 2 < u / 100000, "the page is not faster");
}
static long long getppids(void) { long long t = mono(); for (int i = 0; i < 200000; i++) syscall(SYS_getppid); return (mono() - t) / 200000; }
static void filters(void) {
  /* getuid gives EPERM, dup(77) gives EXDEV, everything else is allowed. */
  struct sock_filter f[] = {
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getuid, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_dup, 0, 3), BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 77, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EXDEV),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
  struct sock_fprog p = { sizeof f / sizeof *f, f }; long long before = getppids();
  prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  for (int i = 0; i < 8; i++) CHECK(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p), "filter: %d", errno);
  for (int i = 0; i < 1000; i++) {
    CHECK(syscall(SYS_getuid) == -1 && errno == EPERM, "getuid allowed"); CHECK(syscall(SYS_dup, 77) == -1 && errno == EXDEV, "dup(77) allowed");
    CHECK(syscall(SYS_dup, 78) == -1 && errno == EBADF, "dup(78): %d", errno); CHECK(syscall(SYS_getppid) >= 0, "getppid");
  }
  pid_t c = fork(); if (!c) _exit(!(syscall(SYS_getuid) == -1 && errno == EPERM && syscall(SYS_getppid) > 0)); int st; waitpid(c, &st, 0); CHECK(!st, "filter in a child: %x", st);
  /* One more filter must take effect although getppid was already known. */
  f[1].k = SYS_getppid; prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p); CHECK(syscall(SYS_getppid) == -1 && errno == EPERM, "a later filter was ignored");
  f[1].k = SYS_getuid; long long t = mono(); for (int i = 0; i < 200000; i++) syscall(SYS_getpgrp); t = (mono() - t) / 200000;
  printf("system call: %lld ns, behind 9 filters %lld ns\n", before, t); CHECK(t < before * 3 + 100, "filters are slow");
}
int main(void) { setvbuf(stdout, 0, _IOLBF, 0); printf("%d-bit\n", (int)sizeof(long) * 8); clocks(); filters(); return bad != 0; }
'''

INIT = r'''
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define CG "/sys/fs/cgroup/"
static int put(const char *p, const char *s) { int f = open(p, O_WRONLY); if (f < 0) return -1; int n = write(f, s, strlen(s)); close(f); return n < 0; }
static int run(const char *p) { pid_t c = fork(); if (!c) { execl(p, p, (char *)0); _exit(99); } int st; waitpid(c, &st, 0); printf("%s: status %x\n", p, st); return st; }
/* Touch `mb` MB in group `g`; returns the wait status and the ns per page. */
static int touch(const char *g, int mb, long *ns) {
  int p[2]; pipe(p); pid_t c = fork();
  if (!c) {
    char path[128]; snprintf(path, sizeof path, CG "%s/cgroup.procs", g); if (put(path, "0\n")) _exit(98);
    size_t len = (size_t)mb << 20; char *m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); madvise(m, len, MADV_NOHUGEPAGE);
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a); for (size_t i = 0; i < len; i += 4096) m[i] = 1; clock_gettime(CLOCK_MONOTONIC, &b);
    long n = ((b.tv_sec - a.tv_sec) * 1000000000l + b.tv_nsec - a.tv_nsec) / (len / 4096); write(p[1], &n, sizeof n); _exit(0);
  }
  int st; waitpid(c, &st, 0); close(p[1]); *ns = -1; read(p[0], ns, sizeof *ns); close(p[0]); return st;
}
static int groups(void) {
  int bad = 0; long free_ns, high_ns, max_ns, x; mkdir(CG "free", 0755); mkdir(CG "high", 0755); mkdir(CG "max", 0755); mkdir(CG "small", 0755);
  put(CG "high/memory.high", "314572800\n"); put(CG "max/memory.max", "314572800\n"); put(CG "small/memory.max", "33554432\n");
  /* Best of several rounds: the host supplies memory on first use, which costs more than the fault. */
  free_ns = high_ns = max_ns = 1l << 40;
  for (int i = 0; i < 5; i++) {
    long f = 0, h = 0, m = 0; bad |= touch("free", 128, &f); bad |= touch("high", 128, &h); bad |= touch("max", 128, &m);
    printf("round %d: free %ld, high %ld, max %ld ns\n", i, f, h, m);
    if (f < free_ns) free_ns = f; if (h < high_ns) high_ns = h; if (m < max_ns) max_ns = m;
  }
  printf("page fault: %ld ns, memory.high %ld ns, memory.max %ld ns\n", free_ns, high_ns, max_ns);
  if (high_ns > free_ns * 3 + 1000 || max_ns > free_ns * 3 + 1000) { puts("FAILED: a limited group is slow"); bad = 1; }
  int st = touch("small", 64, &x); if (!WIFSIGNALED(st) || WTERMSIG(st) != 9) { printf("FAILED: memory.max was passed: %x\n", st); bad = 1; }
  st = touch("small", 16, &x); if (st) { printf("FAILED: 16 MB of 32 MB: %x\n", st); bad = 1; }
  return bad;
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0);
  mkdir("/sys", 0755); mkdir("/sys/fs", 0755); mkdir("/sys/fs/cgroup", 0755); puts("SYSCALL_COST_BOOT: START");
  int bad = 0; if (access(CG "cgroup.controllers", F_OK) && mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, 0)) { perror("cgroup2"); bad = 1; }
  put(CG "cgroup.subtree_control", "+memory\n");
  bad |= run("/bin/child32"); bad |= run("/bin/child64"); bad |= groups();
  puts(bad ? "SYSCALL_COST_BOOT: FAIL" : "SYSCALL_COST_BOOT: PASS"); sleep(1); reboot(RB_POWER_OFF); for (;;) pause();
}
'''


def build_children(directory):
    source = Path(directory) / 'child.c'
    source.write_text(CHILD)
    for bits in ('32', '64'):
        subprocess.run([shutil.which('gcc'), f'-m{bits}', '-O1', '-w', '-static',
                        str(source), '-o', str(Path(directory) / f'child{bits}')], check=True)


def setup(root):
    build_children(root.parent)
    for bits in ('32', '64'):
        shutil.copy2(root.parent / f'child{bits}', root / f'bin/child{bits}')


if __name__ == '__main__':
    run_probe('syscall-cost-boot', INIT, 'SYSCALL_COST_BOOT: PASS', setup=setup, timeout=120)
    print('PASS')
