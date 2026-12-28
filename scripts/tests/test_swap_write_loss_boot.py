#!/usr/bin/env python3
"""Writes of several threads to pages that are being swapped out.

Swap-out made a page read-only, but told the other CPUs only after it had
dropped the lock. A write fault in between copied the page while another CPU
still wrote to the old one: those writes were lost. --host runs it on Linux.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <unistd.h>
enum { WRITERS = 4, PAGES = 2, SECONDS = 9 };
static volatile uint32_t *page; static volatile int stop, naps;
static volatile uint32_t published; /* not in a swapped page's neighbourhood */
static volatile long lost, stale, writes, swaps;
/* Every writer owns one word in each page and nobody else changes it. */
static void *writer(void *a) {
  long me = (long)a; uint32_t n = 0; long bad = 0;
  while (!stop) {
    /* CPUs that go idle and come back can still have old translations. */
    n++; if (naps && n % (16 + me * 7) == 0) usleep(1 + n % 90);
    for (int p = 0; p < PAGES; p++) page[p * 1024 + me * 16] = n;
    for (int p = 0; p < PAGES; p++) if (page[p * 1024 + me * 16] != n) { bad++; page[p * 1024 + me * 16] = n; }
    if (!me) __atomic_store_n(&published, n, __ATOMIC_RELEASE);
  }
  __sync_fetch_and_add(&lost, bad); __sync_fetch_and_add(&writes, n); return 0; }
/* Whoever sees the published number has to see the data written before it. */
static void *reader(void *a) { (void)a; long bad = 0;
  while (!stop) { if (naps) usleep(20); uint32_t n = __atomic_load_n(&published, __ATOMIC_ACQUIRE); if ((int32_t)(page[0] - n) < 0) bad++; }
  stale = bad; return 0; }
static void *pager(void *a) { (void)a; long n = 0;
  while (!stop) { madvise((void *)page, PAGES * 4096, 21 /* MADV_PAGEOUT */); n++; } swaps = n; return 0; }
static int run(void) {
  stop = 0; lost = stale = writes = swaps = 0; published = 0;
  page = mmap(0, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); memset((void *)page, 0, PAGES * 4096);
  pthread_t t[WRITERS + 2]; for (long i = 0; i < WRITERS; i++) pthread_create(&t[i], 0, writer, (void *)i);
  pthread_create(&t[WRITERS], 0, reader, 0); pthread_create(&t[WRITERS + 1], 0, pager, 0);
  sleep(SECONDS); stop = 1; for (int i = 0; i < WRITERS + 2; i++) pthread_join(t[i], 0);
  printf("SWAP_WRITE_LOSS: %s: %ld rounds, %ld swap-outs asked for: %ld writes lost, %ld old values read\n", naps ? "with naps" : "busy", writes, swaps, lost, stale);
  munmap((void *)page, PAGES * 4096); return lost || stale || !swaps || !writes; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("SWAP_WRITE_LOSS: START");
  int bad = run(); naps = 1; bad |= run(); printf("SWAP_WRITE_LOSS: %s\n", bad ? "FAIL" : "PASS"); fflush(stdout);
  if (getpid() == 1) reboot(RB_POWER_OFF);
  return bad;
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-pthread', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    from boot_probe import run_probe
    name = next((a for a in sys.argv[1:] if not a.startswith('-')), 'swap-write-loss-boot')
    run_probe(name, INIT, 'SWAP_WRITE_LOSS: PASS', cpus=6, timeout=60)
    print('PASS')
