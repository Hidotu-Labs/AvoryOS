#!/usr/bin/env python3
"""Boot check: programs still start when no two free pages are adjacent, and a
crash does not hang up the rest of an already orphaned process group. Also:
forking a threaded process neither copies it nor loses writes, and running out
of memory kills the largest process only.

Opening tabs in Firefox during a video used to end in clone() == ENOMEM with
hundreds of MiB free, and one failed tab then took the desktop session down.
`--host` runs the process-group half on the host kernel.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static int alive(pid_t p) { return waitpid(p, 0, WNOHANG) == 0; }
static volatile sig_atomic_t hups;
static void on_hup(int s) { (void)s; hups++; }

/* A session leader with a stopped member; another member exits. */
static void leader_group(void) {
  pid_t l = fork();
  if (!l) {
    setsid(); signal(SIGHUP, on_hup);
    pid_t stopped = fork(); if (!stopped) { signal(SIGHUP, SIG_DFL); for (;;) pause(); }
    pid_t peer = fork(); if (!peer) { signal(SIGHUP, SIG_DFL); for (;;) pause(); }
    kill(stopped, SIGSTOP); usleep(100000);
    pid_t c = fork(); if (!c) _exit(1);
    waitpid(c, 0, 0); usleep(200000);
    int ok = !hups && alive(stopped) && alive(peer);
    kill(stopped, SIGKILL); kill(peer, SIGKILL); _exit(!ok);
  }
  int st; waitpid(l, &st, 0);
  CHECK(!st, "an exit hung up the session leader's group");
}
/* A shell-like process whose exit orphans a job in its own group. */
static void orphaned_job(void) {
  int p[2]; char b = 0; pipe(p);
  pid_t l = fork();
  if (!l) {
    setsid();
    pid_t sh = fork();
    if (!sh) {
      pid_t job = fork();
      if (!job) { setpgid(0, 0); struct sigaction a = {.sa_handler = on_hup}; sigaction(SIGHUP, &a, 0);
        close(p[0]); for (int i = 0; i < 40 && !hups; i++) usleep(50000);
        write(p[1], hups ? "h" : "n", 1); _exit(0); }
      setpgid(job, job); usleep(100000); kill(job, SIGSTOP); usleep(100000); _exit(0);
    }
    waitpid(sh, 0, 0); close(p[1]); sleep(3); _exit(0);
  }
  close(p[1]); alarm(20); read(p[0], &b, 1); alarm(0); close(p[0]); kill(l, SIGKILL); waitpid(l, 0, 0);
  CHECK(b == 'h', "a newly orphaned stopped job got no SIGHUP (%d)", b);
}
/* Threads keep writing while the process forks. No write may be lost, and each
 * child must keep the values it was forked with. */
enum { WPAGES = 512, WRITERS = 3 };
static volatile unsigned long *grid; static volatile int writing;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static unsigned long locked_count;
static void *writer(void *arg) {
  long id = (long)arg, n = 0, lost = 0; unsigned long mine[WPAGES] = {0};
  while (writing) { int p = (n * 7 + id) % WPAGES;
    if (grid[p * 512 + id] != mine[p]) { lost++; mine[p] = grid[p * 512 + id]; }
    grid[p * 512 + id] = ++mine[p]; n++;
    pthread_mutex_lock(&lock); locked_count++; pthread_mutex_unlock(&lock); }
  for (int p = 0; p < WPAGES; p++) lost += grid[p * 512 + id] != mine[p];
  static unsigned long done[WRITERS]; done[id] = n;
  if (lost) printf("writer %ld lost %ld writes\n", id, lost);
  return (void *)(lost ? -1L : n); }
static void threaded_fork(int forks) {
  grid = mmap(0, WPAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  pthread_t t[WRITERS]; writing = 1; int unstable = 0; unsigned long sum = 0;
  for (long i = 0; i < WRITERS; i++) pthread_create(&t[i], 0, writer, (void *)i);
  for (int i = 0; i < forks; i++) {
    pid_t c = fork();
    if (!c) { unsigned long a = 0, b = 0; for (int p = 0; p < WPAGES; p++) a += grid[p * 512] + grid[p * 512 + 1] + grid[p * 512 + 2];
      usleep(1000); for (int p = 0; p < WPAGES; p++) b += grid[p * 512] + grid[p * 512 + 1] + grid[p * 512 + 2]; _exit(a != b); }
    int st = 1; if (c > 0) waitpid(c, &st, 0); unstable += st != 0; }
  writing = 0;
  for (int i = 0; i < WRITERS; i++) { void *v; pthread_join(t[i], &v); CHECK((long)v > 0, "writer %d saw lost writes", i); sum += (long)v; }
  CHECK(sum == locked_count, "mutex count %lu, expected %lu", locked_count, sum);
  CHECK(!unstable, "%d of %d children saw memory change", unstable, forks);
  printf("threaded fork: %d forks during %lu writes\n", forks, sum);
}
static long meminfo(const char *key) {
  char line[128]; long v = 0; FILE *f = fopen("/proc/meminfo", "r");
  while (f && fgets(line, sizeof line, f)) if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key) + 1);
  if (f) fclose(f); return v; }
static pthread_barrier_t gate;
static void *thread(void *p) { pthread_barrier_wait(&gate); return p; }
static void *quick(void *p) { return p; }
static void fragmented(void) {
  size_t max = 1UL << 30, used = 0;
  char *m = mmap(0, max, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  madvise(m, max, MADV_NOHUGEPAGE);
  while (meminfo("MemFree:") > 12000 && used < max) { memset(m + used, 1, 1 << 20); used += 1 << 20; }
  for (size_t o = 0; o < used; o += 8192) madvise(m + o, 4096, MADV_DONTNEED);
  printf("filled %zu MiB, free now %ld kB\n", used >> 20, meminfo("MemFree:"));
  struct rlimit r = {4096, 4096}; setrlimit(RLIMIT_NOFILE, &r);
  CHECK(dup2(1, 1500) == 1500, "dup2 to a high descriptor: %d", errno);
  enum { N = 120 }; pthread_t t[N]; int made = 0, forks = 0, spawned = 0, pipes = 0;
  pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 65536);
  pthread_barrier_init(&gate, 0, N + 1);
  for (; made < N; made++) { int e = pthread_create(&t[made], &a, thread, 0); if (e) { printf("thread %d: %s\n", made, strerror(e)); break; } }
  if (made == N) { pthread_barrier_wait(&gate); for (int i = 0; i < N; i++) pthread_join(t[i], 0); }
  for (int i = 0; i < 12; i++) { /* a process that starts a thread, as every tab does */
    pid_t c = fork(); if (c < 0) { printf("fork: %s\n", strerror(errno)); break; }
    if (!c) { pthread_t q; _exit(pthread_create(&q, &a, quick, 0) || pthread_join(q, 0)); }
    int st; waitpid(c, &st, 0); forks++; spawned += !st; }
  for (int i = 0; i < 40; i++) { int p[2]; if (pipe(p)) break; pipes += write(p[1], "x", 1) == 1; }
  printf("threads %d/%d forks %d/12 threaded children %d/12 pipes %d/40\n", made, N, forks, spawned, pipes);
  /* Forking a process larger than the free memory must not copy it. */
  pthread_barrier_init(&gate, 0, 2); pthread_t one; pthread_create(&one, &a, thread, 0);
  long before = meminfo("MemFree:"); pid_t big = fork(); if (!big) { for (;;) pause(); }
  usleep(200000); long after = meminfo("MemFree:"); if (big > 0) { kill(big, SIGKILL); waitpid(big, 0, 0); }
  printf("fork beside a thread took %ld kB\n", before - after);
  CHECK(big > 0 && before - after < 60000, "a threaded fork copied the process");
  pthread_barrier_wait(&gate); pthread_join(one, 0);
  CHECK(made == N && forks == 12 && spawned == 12 && pipes == 40, "fragmented memory stopped a program");
}
/* Fill memory from one large process while small ones keep faulting: the large
 * one has to be killed, and nothing else. */
static int put(const char *f, const char *v) { int d = open(f, O_WRONLY); int r = d < 0 ? -1 : write(d, v, strlen(v)) < 0 ? -1 : 0; if (d >= 0) close(d); return r; }
static void churn(void) { for (;;) {
  char *p = mmap(0, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p != MAP_FAILED) { for (int i = 0; i < 4 << 20; i += 4096) p[i] = 1; munmap(p, 4 << 20); } usleep(2000); } }
static void hog(size_t limit) {
  unsigned long x = getpid() * 2654435761u + 1; size_t n = 0;
  for (; n < limit; n += 1 << 20) {
    unsigned long *p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) _exit(3);
    for (int i = 0; i < 131072; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; p[i] = x; } }
  for (;;) pause(); }
/* A killed process's memory may still be on its way back: fork has to wait. */
static pid_t must_fork(void) { pid_t p = fork();
  if (p < 0) { bad++; printf("FAILED fork: %d\n", errno); do { usleep(100000); p = fork(); } while (p < 0); }
  return p; }
static void exhausted(void) {
  pid_t small[6]; int st = 0;
  for (int round = 0; round < 3; round++) { /* the hog itself hits the limit */
    pid_t alone = must_fork(); if (!alone) hog(1UL << 40);
    waitpid(alone, &st, 0); CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "lone hog status %#x", st); }
  for (int i = 0; i < 6; i++) if (!(small[i] = must_fork())) churn();
  for (int round = 0; round < 3; round++) {
    pid_t big = must_fork(); if (!big) hog(1UL << 40);
    long pid = waitpid(big, &st, 0);
    printf("round %d: hog status %#x\n", round, st);
    CHECK(pid == big && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "the hog was not killed (%#x)", st); }
  /* A protected large process survives a smaller, volunteering one. */
  pid_t keep = must_fork(); if (!keep) { put("/proc/self/oom_score_adj", "-1000"); hog(300UL << 20); }
  sleep(3);
  pid_t extra = must_fork(); if (!extra) { put("/proc/self/oom_score_adj", "500"); hog(1UL << 40); }
  waitpid(extra, &st, 0);
  CHECK(WIFSIGNALED(st) && alive(keep), "oom_score_adj was not honoured (%#x)", st);
  char b[16] = ""; char f[64]; sprintf(f, "/proc/%d/oom_score_adj", keep); int d = open(f, O_RDONLY); read(d, b, 15); close(d);
  CHECK(atoi(b) == -1000, "oom_score_adj reads back as %s", b);
  kill(keep, SIGKILL); waitpid(keep, 0, 0);
  for (int i = 0; i < 6; i++) { CHECK(alive(small[i]), "small process %d died", i); kill(small[i], SIGKILL); waitpid(small[i], 0, 0); }
}
int main(int argc, char **argv) {
  setvbuf(stdout, 0, _IONBF, 0);
  if (getpid() == 1) mount("proc", "/proc", "proc", 0, 0);
  leader_group(); orphaned_job(); threaded_fork(300);
  if (getpid() == 1) { fragmented(); exhausted(); }
  /* Kernel messages share the console and can split a line. */
  for (int i = 0; i < (getpid() == 1 ? 3 : 1); i++) {
    if (getpid() == 1) usleep(300000);
    puts(bad ? "FRAGMENTED_SPAWN: FAIL" : "FRAGMENTED_SPAWN: PASS"); }
  if (getpid() != 1) return !!bad;
  puts("FRAGMENTED_SPAWN: DONE"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv:
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / 'probe.c', Path(tmp) / 'probe'
            src.write_text(INIT)
            subprocess.run(['cc', '-O1', '-w', '-pthread', str(src), '-o', str(exe)], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    run_probe('fragmented-spawn-boot', INIT, 'FRAGMENTED_SPAWN: PASS', timeout=90, memory='768M',
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0 zram=0')
    print('PASS')
