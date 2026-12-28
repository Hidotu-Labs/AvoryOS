#!/usr/bin/env python3
"""Boot check that epoll sources announce their events.

Every source is watched by an epoll set that has been idle long enough for the
kernel to look at it only every 100 ms. An event that is announced arrives at
once; one found by that look is late. `--host` runs the checks on Linux.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

INIT = r'''
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
static int bad;
/* The guest compiler has no <linux/...> headers. */
struct link_request { unsigned len; unsigned short type, flags; unsigned seq, pid; unsigned char family; };
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
enum { TIMES = 6, IDLE_MS = 400, LATE_MS = 15 };
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double fired; static void (*act)(int); static int act_fd;
static void *later(void *x) { (void)x; usleep(IDLE_MS * 1000); fired = ms(); act(act_fd); return 0; }
/* Watch fd for `want` while act(arg) runs in another thread after a quiet time. */
static void expect(const char *what, int fd, unsigned want, void (*f)(int), int arg, int times) {
  for (int edge = 0; edge < 2; edge++) {
    int ep = epoll_create1(0); struct epoll_event e = {.events = want | (edge ? EPOLLET : 0)}, got;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e), "%s: add errno=%d", what, errno);
    while (epoll_wait(ep, &got, 1, 0) > 0 && edge) ;
    double best = 1e9, worst = 0; int late = 0;
    for (int i = 0; i < times; i++) {
      pthread_t t; act = f; act_fd = arg; pthread_create(&t, 0, later, 0);
      int n = epoll_wait(ep, &got, 1, 3000); double d = ms() - fired; pthread_join(t, 0);
      CHECK(n == 1 && (got.events & (want | EPOLLHUP | EPOLLERR)), "%s%s: got %d events %#x", what, edge ? " (edge)" : "", n, n > 0 ? got.events : 0);
      if (n != 1) break;
      if (d > worst) worst = d; if (d < best) best = d; if (d > LATE_MS) late++;
      if (!edge) { char b[65536]; fcntl(fd, F_SETFL, O_NONBLOCK); while (want & EPOLLIN && read(fd, b, sizeof b) > 0) ; }
    }
    printf("%-28s %s best %.2f worst %.2f ms\n", what, edge ? "edge " : "level", best, worst);
    /* One late wake-up can be the host's scheduler. */
    CHECK(late <= times / 3, "%s%s: %d of %d late, so nobody announced it", what, edge ? " (edge)" : "", late, times);
    close(ep); if (times == 1) break;
  }
}
static void put(int fd) { CHECK(write(fd, "x", 1) == 1, "write errno=%d", errno); }
static void line(int fd) { CHECK(write(fd, "x\n", 2) == 2, "write errno=%d", errno); }
static void shut(int fd) { shutdown(fd, SHUT_WR); }
static void do_close(int fd) { close(fd); }
static void fill(int fd) { static char b[65536]; fcntl(fd, F_SETFL, O_NONBLOCK); while (write(fd, b, sizeof b) > 0) ; }
static void drain(int fd) { static char b[65536]; fcntl(fd, F_SETFL, O_NONBLOCK); for (int i = 0; i < 40; i++) { while (read(fd, b, sizeof b) > 0) ; usleep(500); } }
static struct sockaddr_storage peer; static socklen_t peer_len;
static int dialed = -1;
static void dial(int fd) { (void)fd; dialed = socket(peer.ss_family, SOCK_STREAM, 0); CHECK(!connect(dialed, (void *)&peer, peer_len), "connect errno=%d", errno); }
static void inet(int family) {
  char n[40]; const char *v = family == AF_INET ? "IPv4" : "IPv6"; struct sockaddr_storage a = {.ss_family = family};
  if (family == AF_INET) ((struct sockaddr_in *)&a)->sin_addr.s_addr = htonl(INADDR_LOOPBACK); else ((struct sockaddr_in6 *)&a)->sin6_addr = in6addr_loopback;
  peer_len = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
  int l = socket(family, SOCK_STREAM, 0); CHECK(!bind(l, (void *)&a, peer_len) && !listen(l, 8), "listen"); peer = a; getsockname(l, (void *)&peer, &peer_len);
  snprintf(n, sizeof n, "TCP %s connection", v); expect(n, l, EPOLLIN, dial, 0, 1);
  int c = dialed, s = accept(l, 0, 0); CHECK(s >= 0, "accept");
  snprintf(n, sizeof n, "TCP %s data", v); expect(n, s, EPOLLIN, put, c, TIMES);
  fill(c); snprintf(n, sizeof n, "TCP %s room to send", v); expect(n, c, EPOLLOUT, drain, s, 1); drain(s);
  snprintf(n, sizeof n, "TCP %s peer closed", v); expect(n, s, EPOLLRDHUP, shut, c, 1); close(s); close(c); close(l);
  int r = socket(family, SOCK_DGRAM, 0), w = socket(family, SOCK_DGRAM, 0); CHECK(!bind(r, (void *)&a, peer_len), "udp bind"); getsockname(r, (void *)&a, &peer_len);
  CHECK(!connect(w, (void *)&a, peer_len), "udp connect"); snprintf(n, sizeof n, "UDP %s", v); expect(n, r, EPOLLIN, put, w, TIMES); close(r); close(w);
}
static void ask(int fd) { struct link_request q = {sizeof q, 18 /* RTM_GETLINK */, 0x301 /* REQUEST | DUMP */, 1, 0, AF_UNSPEC}; CHECK(send(fd, &q, sizeof q, 0) == sizeof q, "netlink send"); }
static int open_pty(int *slave, int raw) {
  int m = open("/dev/ptmx", O_RDWR | O_NOCTTY), zero = 0, n = -1; char b[40]; CHECK(m >= 0 && !ioctl(m, TIOCSPTLCK, &zero) && !ioctl(m, TIOCGPTN, &n), "ptmx errno=%d", errno);
  snprintf(b, sizeof b, "/dev/pts/%d", n); *slave = open(b, O_RDWR | O_NOCTTY); CHECK(*slave >= 0, "%s errno=%d", b, errno);
  struct termios t; tcgetattr(*slave, &t); if (raw) cfmakeraw(&t); else t.c_lflag &= ~ECHO; tcsetattr(*slave, TCSANOW, &t); return m;
}
static void terminal(void) {
  int s, m = open_pty(&s, 1);
  expect("terminal input", s, EPOLLIN, put, m, TIMES); drain(s); expect("terminal output", m, EPOLLIN, put, s, TIMES); drain(m);
  fill(s); expect("terminal room for output", s, EPOLLOUT, drain, m, 1); drain(m);
  expect("terminal program ended", m, EPOLLIN, do_close, s, 1); close(m);
  m = open_pty(&s, 0); expect("terminal line input", s, EPOLLIN, line, m, TIMES); expect("terminal closed", s, EPOLLIN, do_close, m, 1); close(s);
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); signal(SIGPIPE, SIG_IGN); signal(SIGHUP, SIG_IGN); puts("EPOLL_SOURCES: START");
  if (getpid() == 1) { mkdir("/dev/pts", 0755); mount("devpts", "/dev/pts", "devpts", 0, 0); struct ifreq r = {.ifr_name = "lo", .ifr_flags = IFF_UP}; ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &r); }
  int p[2]; CHECK(!pipe(p), "pipe"); expect("pipe", p[0], EPOLLIN, put, p[1], TIMES);
  CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, p), "socketpair"); expect("Unix socket", p[0], EPOLLIN, put, p[1], TIMES);
  inet(AF_INET); inet(AF_INET6);
  CHECK(!mkfifo("/fifo.test", 0600) || !mkfifo("/tmp/fifo.test", 0600) || errno == EEXIST, "mkfifo errno=%d", errno); const char *ff = access("/fifo.test", F_OK) ? "/tmp/fifo.test" : "/fifo.test";
  int fr = open(ff, O_RDONLY | O_NONBLOCK), fw = open(ff, O_WRONLY); CHECK(fr >= 0 && fw >= 0, "fifo errno=%d", errno); expect("FIFO", fr, EPOLLIN, put, fw, TIMES); drain(fr); expect("FIFO writer closed", fr, EPOLLIN, do_close, fw, 1); close(fr); unlink(ff);
  int n = socket(AF_NETLINK, SOCK_RAW, 0 /* NETLINK_ROUTE */); expect("netlink", n, EPOLLIN, ask, n, TIMES);
  terminal();
  printf("EPOLL_SOURCES: %s\n", bad ? "FAIL" : "PASS"); fflush(stdout); if (getpid() == 1) { sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
  return bad != 0;
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-pthread', '-Wall', '-Wno-misleading-indentation', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)], timeout=120).returncode)
    from boot_probe import ROOT, run_probe
    run_probe('epoll-sources-boot', INIT, 'EPOLL_SOURCES: PASS', timeout=120)
    log = (ROOT / 'build/epoll-sources-boot/serial.log').read_text(errors='replace')
    missed = [x for x in log.splitlines() if '[EPOLL] missed wake' in x]
    if missed:
        raise SystemExit('FAIL: events nobody announced:\n' + '\n'.join(missed))
    print('PASS')
