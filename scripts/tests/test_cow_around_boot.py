#!/usr/bin/env python3
"""One write fault may make neighbouring pages writable, but only pages that
nobody shares and that the program may write. --host runs it on Linux."""
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
enum { P = 64 };
static int bad; static sigjmp_buf env;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("COW_AROUND: FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static void segv(int s) { (void)s; siglongjmp(env, 1); }
static int writable(volatile unsigned *p) { if (sigsetjmp(env, 1)) return 0; *p = *p; return 1; }
static unsigned *map(void) { return mmap(0, P * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); }
#define AT(m, i) (m)[(i) * 1024]
/* Pages are unshared in random order while a child still uses the rest. */
static void sharing(int seed) {
  srand(seed); unsigned *m = map(); int go[2], back[2]; char c; pipe(go); pipe(back);
  unsigned char mine[P]; for (int i = 0; i < P; i++) { AT(m, i) = i + 1; mine[i] = rand() % 3; }
  pid_t p = fork();
  if (!p) { int wrong = 0; close(go[1]);
    for (int i = 0; i < P; i++) if (mine[i]) AT(m, i) = 1000 + i;
    write(back[1], "x", 1); read(go[0], &c, 1);
    for (int i = 0; i < P; i++) wrong += AT(m, i) != (mine[i] ? 1000u + i : i + 1u);
    _exit(wrong != 0); }
  read(back[0], &c, 1); int gone = 0;
  for (int n = 0; n < P * 2; n++) { int i = rand() % P; AT(m, i) = 5000 + i; gone++; }
  for (int i = 0; i < P; i++) AT(m, i) = 7000 + i;
  write(go[1], "x", 1); int st = -1; waitpid(p, &st, 0); CHECK(st == 0, "seed %d: the child saw writes of its parent", seed);
  for (int i = 0; i < P; i++) CHECK(AT(m, i) == 7000u + i, "seed %d: page %d is %u", seed, i, AT(m, i));
  munmap(m, P * 4096); for (int i = 0; i < 2; i++) close(go[i]), close(back[i]); }
static void rights(void) {
  unsigned *m = map(); for (int i = 0; i < P; i++) AT(m, i) = i;
  mprotect(&AT(m, 5), 4096, PROT_READ); mprotect(&AT(m, 20), 3 * 4096, PROT_NONE);
  pid_t p = fork(); if (!p) _exit(0); waitpid(p, 0, 0);
  for (int i = 0; i < P; i++) if (i != 5 && (i < 20 || i > 22)) AT(m, i) = 100 + i;
  for (int i = 0; i < P; i++) CHECK(writable(&AT(m, i)) == (i != 5 && (i < 20 || i > 22)), "page %d has wrong rights", i);
  /* rights taken away and given back between fork and write */
  p = fork(); if (!p) _exit(0); waitpid(p, 0, 0); mprotect(&AT(m, 32), 8 * 4096, PROT_READ); AT(m, 31) = 1; AT(m, 40) = 1;
  for (int i = 32; i < 40; i++) CHECK(!writable(&AT(m, i)), "page %d is writable", i);
  mprotect(&AT(m, 32), 8 * 4096, PROT_READ | PROT_WRITE); for (int i = 32; i < 40; i++) CHECK(writable(&AT(m, i)) && AT(m, i) == 100u + i, "page %d lost", i);
  munmap(m, P * 4096); }
/* Threads write all the time while others fork, swap and look. */
static unsigned *shared; static volatile int stop;
static void *writer(void *a) { long me = (long)a; unsigned n = 0;
  while (!stop) { n++; for (int i = 0; i < P; i++) shared[i * 1024 + me * 16] = n; for (int i = 0; i < P; i++) CHECK(shared[i * 1024 + me * 16] == n, "thread %ld lost a write", me); }
  return 0; }
static void *pager(void *a) { while (!stop) { madvise(shared, P * 4096, 21); usleep(700); } return a; }
static void threads(void) {
  shared = map(); pthread_t t[4]; for (long i = 0; i < 3; i++) pthread_create(&t[i], 0, writer, (void *)i); pthread_create(&t[3], 0, pager, 0);
  time_t end = time(0) + 12; int forks = 0;
  while (time(0) < end) { pid_t p = fork();
    if (!p) { unsigned sum = 0, again = 0; for (int i = 0; i < P * 1024; i++) sum = sum * 31 + shared[i]; for (int k = 0; k < 20; k++) usleep(50); for (int i = 0; i < P * 1024; i++) again = again * 31 + shared[i]; _exit(sum != again); }
    int st; waitpid(p, &st, 0); CHECK(st == 0, "a child's memory changed"); forks++; }
  stop = 1; for (int i = 0; i < 4; i++) pthread_join(t[i], 0); printf("COW_AROUND: %d forks beside 3 writers\n", forks); }
/* While one thread copies page A, a write to its unshared neighbour B must not
 * make A writable before the old translations of A are gone: the reader would
 * see the flag, but still the old A. */
enum { PAIRS = P / 2 };
static unsigned *nb, *flags; static volatile int turn, ready; static volatile long old_seen, looked;
static void *reads(void *a) { int r = 0; (void)a; unsigned sink = 0;
  for (;;) { while (turn == r) ; r = turn; if (r < 0) return 0;
    for (int i = 0; i < P; i++) sink += AT(nb, i);
    __sync_fetch_and_add(&ready, 1);
    for (int i = 0; i < PAIRS; i++) { unsigned long n = 0; volatile unsigned *f = &flags[i * 16], *x = &AT(nb, i * 2);
      while (*f != (unsigned)r) if (++n > 200000000ul) break;
      if (*x != (unsigned)r) old_seen++; looked++; }
    __sync_fetch_and_add(&ready, 1); } }
static void *copies(void *a) { int r = 0; (void)a;
  for (;;) { while (turn == r) ; r = turn; if (r < 0) return 0;
    __sync_fetch_and_add(&ready, 1); while (ready < 3) ;
    for (int i = 0; i < PAIRS; i++) { ((volatile unsigned *)nb)[i * 2048 + 64] = r; while (flags[i * 16] != (unsigned)r) __asm__ volatile("" ::: "memory"); }
    __sync_fetch_and_add(&ready, 1); } }
static void neighbours(void) {
  nb = map(); flags = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  pthread_t t[2]; pthread_create(&t[0], 0, reads, 0); pthread_create(&t[1], 0, copies, 0);
  time_t end = time(0) + 10; int r = 0;
  while (time(0) < end) { r++; int go[2], back[2]; char c; pipe(go); pipe(back);
    for (int i = 0; i < P; i++) AT(nb, i) = 0;
    pid_t p = fork();
    if (!p) { close(go[1]); for (int i = 1; i < P; i += 2) AT(nb, i) = 9; write(back[1], "x", 1); read(go[0], &c, 1); _exit(0); }
    read(back[0], &c, 1); ready = 0; turn = r; while (ready < 2) ; __sync_fetch_and_add(&ready, 1);
    for (int i = 0; i < PAIRS; i++) { for (volatile int d = (r * 7 + i * 13) % 400; d > 0; d--) ;
      ((volatile unsigned *)nb)[i * 2048 + 1024] = r; ((volatile unsigned *)nb)[i * 2048] = r;
      __atomic_store_n(&flags[i * 16], r, __ATOMIC_RELEASE); }
    while (ready < 5) ; write(go[1], "x", 1); waitpid(p, 0, 0); for (int i = 0; i < 2; i++) close(go[i]), close(back[i]); }
  turn = -1; pthread_join(t[0], 0); pthread_join(t[1], 0);
  printf("COW_AROUND: %ld looks at a page beside a new one, %ld old values\n", looked, old_seen);
  CHECK(!old_seen && looked, "old values read"); }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("COW_AROUND: START"); signal(SIGSEGV, segv);
  if (getpid() == 1) { pid_t p = fork(); if (p) { int st = 1; while (waitpid(p, &st, 0) != p) ; printf("COW_AROUND: %s\n", st ? "FAIL" : "PASS"); fflush(stdout); reboot(RB_POWER_OFF); } }
  for (int s = 0; s < 400; s++) sharing(s);
  rights(); neighbours(); threads();
  if (getppid() != 1) printf("COW_AROUND: %s\n", bad ? "FAIL" : "PASS");
  return bad != 0; }
'''

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-w', '-pthread', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    from boot_probe import run_probe
    run_probe('cow-around-boot', INIT, 'COW_AROUND: PASS', timeout=80)
    print('PASS')
