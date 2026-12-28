#!/usr/bin/env python3
"""Sockets opened by the first program, before the network card is ready.

Starting the network used to clear the TCP and UDP tables while programs were
running, and without a network card even 127.0.0.1 never worked. The first
program opens its sockets at once and keeps using them while the card starts.

Boots once with a network card and once without. --host only compiles the
program and runs it on this machine.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static double worst;
static int bad;
static void check(const char *what, int family, double start, int ok) {
    double took = now() - start;
    if (took > worst) worst = took;
    if (ok && took < 0.5) return;
    if (bad++ < 6)
        printf("EARLY_NET: %s v%d %s after %.0f ms\n", what, family == AF_INET ? 4 : 6,
               ok ? "slow" : strerror(errno), took * 1000);
}
static int open_socket(int family, int type) {
    int s = socket(family, type, 0);
    struct timeval tv = {2, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return s;
}
static int pass(int from, int to) { /* one message */
    char b[8];
    return write(from, "ping", 4) == 4 && read(to, b, sizeof b) == 4 && !memcmp(b, "ping", 4);
}
struct set { int family, listener, client, server, udp_a, udp_b; struct sockaddr_storage a; socklen_t len; };
static void connect_new(struct set *s, const char *what, int *client, int *server) {
    double start = now();
    *client = open_socket(s->family, SOCK_STREAM);
    int ok = !connect(*client, (void *)&s->a, s->len);
    *server = ok ? accept(s->listener, NULL, NULL) : -1;
    check(what, s->family, start, ok && *server >= 0 && pass(*client, *server) && pass(*server, *client));
}
static void begin(struct set *s, int family) {
    s->family = family;
    s->a.ss_family = family;
    if (family == AF_INET) {
        s->len = sizeof(struct sockaddr_in);
        ((struct sockaddr_in *)&s->a)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else {
        s->len = sizeof(struct sockaddr_in6);
        ((struct sockaddr_in6 *)&s->a)->sin6_addr = in6addr_loopback;
    }
    struct sockaddr_storage u = s->a;
    s->udp_a = open_socket(family, SOCK_DGRAM);
    s->udp_b = open_socket(family, SOCK_DGRAM);
    socklen_t n = s->len;
    double start = now();
    check("udp setup", family, start, !bind(s->udp_a, (void *)&u, s->len) &&
          !getsockname(s->udp_a, (void *)&u, &n) && !connect(s->udp_b, (void *)&u, s->len));
    ((struct sockaddr_in *)&s->a)->sin_port = htons(8124); /* same place in both */
    s->listener = open_socket(family, SOCK_STREAM);
    int one = 1;
    setsockopt(s->listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (family == AF_INET6) setsockopt(s->listener, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    check("listen", family, start, !bind(s->listener, (void *)&s->a, s->len) && !listen(s->listener, 8));
    connect_new(s, "first connect", &s->client, &s->server);
}
int main(void) {
    static struct set set[2];
    int first = getpid() == 1, rounds = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct ifreq r = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    if (first) ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &r);
    printf("EARLY_NET: start\n");
    begin(&set[0], AF_INET);
    begin(&set[1], AF_INET6);
    printf("EARLY_NET: opened\n");
    for (double end = now() + (first ? 6 : 1); now() < end && bad < 6; rounds++) {
        for (int i = 0; i < 2; i++) {
            struct set *s = &set[i];
            double start = now();
            check("old tcp", s->family, start, pass(s->client, s->server) && pass(s->server, s->client));
            start = now();
            check("old udp", s->family, start, pass(s->udp_b, s->udp_a));
            int c, a;
            connect_new(s, "new connect", &c, &a);
            close(c);
            if (a >= 0) close(a);
        }
        usleep(5000);
    }
    printf("EARLY_NET: rounds=%d bad=%d worst=%.0fms\n", rounds, bad, worst * 1000);
    printf("EARLY_NET: %s\n", bad ? "FAIL" : "PASS");
    fflush(stdout);
    if (first) reboot(RB_POWER_OFF);
    return bad != 0;
}
"""

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-Wall', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    from boot_probe import run_probe
    failed = False
    for name, card in (('card', ('-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0')),
                       ('no-card', ())):
        try:
            run_probe('early-network-boot-' + name, INIT, 'EARLY_NET: PASS', timeout=45,
                      kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0', qemu_args=card)
            print(name + ': PASS')
        except (RuntimeError, subprocess.TimeoutExpired) as error:
            failed = True
            print(f'{name}: FAIL {str(error)[:120]}')
    sys.exit(failed)
