#!/usr/bin/env python3
"""Numbers btop shows: memory in /proc/<pid>/stat and the load averages.

--host runs the same checks on this machine's Linux instead of a VM.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
/* Fields 22.. of stat: start time, vsize in bytes, rss in pages. */
static void usage(int pid, long *virt, long *rss) {
  char p[64], b[1024]; snprintf(p, 64, "/proc/%d/stat", pid); *virt = *rss = -1;
  FILE *f = fopen(p, "r"); if (!f) return; b[fread(b, 1, 1023, f)] = 0; fclose(f);
  char *s = strrchr(b, ')'); if (!s) return; s++;
  int field = 2, count; for (char *t = strtok(s, " \n"); t; t = strtok(0, " \n")) { field++; if (field == 23) *virt = atol(t); if (field == 24) *rss = atol(t); }
  count = field; CHECK(count == 52, "%d fields in stat", count);
}
static void loads(double *file, double *call) {
  FILE *f = fopen("/proc/loadavg", "r"); if (!f || fscanf(f, "%lf %lf %lf", file, file + 1, file + 2) != 3) CHECK(0, "loadavg"); if (f) fclose(f);
  CHECK(getloadavg(call, 3) == 3, "getloadavg");
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); int guest = getpid() == 1;
  if (guest) { mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0); }
  puts("PROC_READINGS_BOOT: START");
  long v0, r0, v1, r1, n = 64l << 20; usage(getpid(), &v0, &r0); CHECK(r0 > 0 && v0 >= r0 * 4096, "sizes %ld %ld", v0, r0);
  char *p = mmap(0, n, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); memset(p, 1, n); usleep(1200000); /* a reading may be 1 s old */
  usage(getpid(), &v1, &r1); printf("rss %ld -> %ld pages\n", r0, r1);
  CHECK(r1 - r0 >= 16000 && r1 - r0 < 17500, "64 MB show as %ld pages", r1 - r0); CHECK(v1 - v0 >= n && v1 - v0 < n + (8 << 20), "vsize grew %ld", v1 - v0);
  double f0[3], c0[3], f[3], c[3]; loads(f0, c0); int kid[6]; for (int i = 0; i < 6; i++) if (!(kid[i] = fork())) for (;;) ;
  sleep(31); loads(f, c); for (int i = 0; i < 6; i++) { kill(kid[i], SIGKILL); waitpid(kid[i], 0, 0); }
  printf("load %.2f %.2f %.2f -> %.2f %.2f %.2f, sysinfo %.2f %.2f %.2f\n", f0[0], f0[1], f0[2], f[0], f[1], f[2], c[0], c[1], c[2]);
  /* 6 runnable threads for 30 s: 6 * (1 - e^-0.5) = 2.36 in the first average. */
  double e = f0[0] * 0.607; CHECK(f[0] - e > 1.8 && f[0] - e < (guest ? 3.0 : 9.0), "1 minute load"); for (int i = 0; i < 3; i++) CHECK(c[i] - f[i] < 0.02 && f[i] - c[i] < 0.02, "sources differ");
  if (guest) CHECK(f[0] > f[1] && f[1] > f[2], "averages do not differ");
  puts(bad ? "PROC_READINGS_BOOT: FAIL" : "PROC_READINGS_BOOT: PASS"); if (!guest) return bad != 0; sleep(1); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv:
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 't.c').write_text(INIT)
            subprocess.run(['cc', '-O1', '-w', '-o', f'{tmp}/t', f'{tmp}/t.c'], check=True)
            sys.exit(subprocess.run([f'{tmp}/t']).returncode)
    run_probe('proc-readings-boot', INIT, 'PROC_READINGS_BOOT: PASS', timeout=90)
    print('PASS')
