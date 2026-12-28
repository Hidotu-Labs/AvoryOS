#!/usr/bin/env python3
"""Boot check for VMIN/VTIME on a pty slave.

btop clears ICANON, sets VMIN=0 VTIME=0 and reads until it gets 0. A read that
blocks there freezes it until the next key press. `--host` runs the same checks
on the host kernel instead of booting a guest.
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
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
static int bad, master, slave;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void mode(int min, int tenths) {
  struct termios t; CHECK(!tcgetattr(slave, &t), "tcgetattr");
  t.c_lflag &= ~(ICANON | ECHO); t.c_cc[VMIN] = min; t.c_cc[VTIME] = tenths;
  CHECK(!tcsetattr(slave, TCSANOW, &t), "tcsetattr"); }
/* Write to the master from a child after delay ms, so a blocked read ends. */
static pid_t later(int delay) { pid_t c = fork();
  if (!c) { usleep(delay * 1000); _exit(write(master, "x", 1) != 1); } return c; }
static void timed_read(const char *what, int want, long low, long high) {
  char b[1024]; long a = ms(); int r = read(slave, b, sizeof b); a = ms() - a;
  printf("%s: read=%d after %ld ms\n", what, r, a);
  CHECK(r == want && a >= low && a < high, "%s: want %d in [%ld,%ld)", what, want, low, high); }
int main(void) {
  char b[64]; int n, zero = 0; struct termios t;
  setvbuf(stdout, 0, _IOLBF, 0); puts("PTY_VMIN_BOOT: START");
  if (getpid() == 1) { mkdir("/dev/pts", 0755); mount("devpts", "/dev/pts", "devpts", 0, 0); }
  master = open("/dev/ptmx", O_RDWR | O_NOCTTY); CHECK(master >= 0, "ptmx errno=%d", errno);
  CHECK(!ioctl(master, TIOCSPTLCK, &zero) && !ioctl(master, TIOCGPTN, &n), "pty setup");
  snprintf(b, sizeof b, "/dev/pts/%d", n); slave = open(b, O_RDWR | O_NOCTTY); CHECK(slave >= 0, "%s errno=%d", b, errno);

  CHECK(!tcgetattr(slave, &t) && t.c_cc[VMIN] == 1 && t.c_cc[VTIME] == 0, "default VMIN=%d VTIME=%d", t.c_cc[VMIN], t.c_cc[VTIME]);

  pid_t c;
  mode(0, 0); c = later(1500);
  timed_read("VMIN=0 VTIME=0 empty", 0, 0, 300);
  waitpid(c, 0, 0); timed_read("VMIN=0 VTIME=0 data", 1, 0, 300); timed_read("VMIN=0 VTIME=0 drained", 0, 0, 300);
  fcntl(slave, F_SETFL, O_NONBLOCK); timed_read("VMIN=0 VTIME=0 nonblock", 0, 0, 300); fcntl(slave, F_SETFL, 0);

  mode(0, 5); c = later(2000);
  timed_read("VMIN=0 VTIME=5 empty", 0, 400, 1200);
  waitpid(c, 0, 0); timed_read("VMIN=0 VTIME=5 data", 1, 0, 300);
  c = later(200); timed_read("VMIN=0 VTIME=5 late data", 1, 100, 450); waitpid(c, 0, 0);

  mode(1, 0); c = later(700); timed_read("VMIN=1 blocks", 1, 600, 2000); waitpid(c, 0, 0);
  fcntl(slave, F_SETFL, O_NONBLOCK); errno = 0; CHECK(read(slave, b, 1) == -1 && errno == EAGAIN, "VMIN=1 nonblock errno=%d", errno);

  puts(bad ? "PTY_VMIN_BOOT: FAIL" : "PTY_VMIN_BOOT: PASS");
  if (getpid() != 1) return !!bad;
  sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''.replace('#include <sys/mount.h>', '#include <sys/mount.h>\n#include <sys/stat.h>')

if __name__ == '__main__':
    if '--host' in sys.argv:
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / 'probe.c', Path(tmp) / 'probe'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', str(src), '-o', str(exe)], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    run_probe('pty-vmin-boot', INIT, 'PTY_VMIN_BOOT: PASS', timeout=60)
    print('PASS')
