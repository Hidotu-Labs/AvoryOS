#!/usr/bin/env python3
"""Boot check for getsockopt(SO_PEERPIDFD) on AF_UNIX sockets.

The socket-activated polkit-agent-helper-1 exits with "pidfd not supported on
this platform" without it, so no password prompt can succeed. `--host` runs
the same checks on the host kernel instead of booting a guest.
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
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static int peer(int s) { int fd = -1; socklen_t n = sizeof fd;
  if (getsockopt(s, SOL_SOCKET, SO_PEERPIDFD, &fd, &n)) return -errno;
  CHECK(n == sizeof fd, "optlen=%u", n); return fd; }
static int fdinfo_pid(int fd) { char p[64], l[128]; int pid = -1;
  snprintf(p, sizeof p, "/proc/self/fdinfo/%d", fd); FILE *f = fopen(p, "r");
  if (!f) return -1;
  while (fgets(l, sizeof l, f)) if (sscanf(l, "Pid: %d", &pid) == 1) break;
  fclose(f); return pid; }
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("PEERPIDFD_BOOT: START");
  if (getpid() == 1) mount("proc", "/proc", "proc", 0, 0);
  int r, fd, sv[2], go[2]; char c;

  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  r = peer(s); CHECK(r == -ENODATA, "unconnected: %d", r); close(s);

  CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv), "socketpair");
  fd = peer(sv[0]); CHECK(fd >= 0 && fdinfo_pid(fd) == getpid(), "socketpair: %d", fd);
  close(fd); close(sv[0]); close(sv[1]);

  /* What the polkit helper does: ask who connected to an accepted socket. */
  struct sockaddr_un a = { .sun_family = AF_UNIX };
  int alen = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "peerpidfd-%d", getpid());
  alen += offsetof(struct sockaddr_un, sun_path) + 1;
  int l = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(!bind(l, (void *)&a, alen) && !listen(l, 4) && !pipe(go), "listen errno=%d", errno);
  pid_t child = fork();
  if (!child) { close(go[1]); int q = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(q, (void *)&a, alen)) _exit(1);
    read(go[0], &c, 1); _exit(0); }
  close(go[0]);
  s = accept(l, 0, 0); CHECK(s >= 0, "accept errno=%d", errno);
  fd = peer(s); CHECK(fd >= 0, "accepted: %d", fd);
  CHECK(fdinfo_pid(fd) == child, "fdinfo pid %d, want %d", fdinfo_pid(fd), child);
  CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC, "not close-on-exec");
  int x;
  errno = 0; r = getsockopt(s, SOL_SOCKET, SO_PEERPIDFD, (void *)8, &(socklen_t){ 4 });
  CHECK(r == -1 && errno == EFAULT, "bad pointer: %d errno=%d", r, errno);
  x = peer(s); CHECK(x >= 0 && x == fd + 1, "descriptor leaked by EFAULT: %d after %d", x, fd); close(x);

  struct pollfd p = { .fd = fd, .events = POLLIN };
  CHECK(poll(&p, 1, 0) == 0, "live peer polls readable");
  close(go[1]);
  CHECK(poll(&p, 1, 5000) == 1, "peer exit does not wake poll");
  waitpid(child, 0, 0);
  /* Linux 6.16+ hands out a stale pidfd here; older kernels say EINVAL. */
  r = peer(s); CHECK(r == -EINVAL || (getpid() != 1 && (r >= 0 || r == -ESRCH)), "reaped peer: %d", r);

  puts(bad ? "PEERPIDFD_BOOT: FAIL" : "PEERPIDFD_BOOT: PASS");
  if (getpid() != 1) return !!bad;
  sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv:
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / 'probe.c', Path(tmp) / 'probe'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', str(src), '-o', str(exe)], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    run_probe('peerpidfd-boot', INIT, 'PEERPIDFD_BOOT: PASS', timeout=60)
    print('PASS')
