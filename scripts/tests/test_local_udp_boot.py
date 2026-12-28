#!/usr/bin/env python3
"""UDP over 127.0.0.0/8, as a local DNS service or a game uses it.

Boots without a network card: local UDP must not need one. --host only
compiles the program and runs it on this machine.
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
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EXPECT(c) do { if (!(c)) { \
    printf("LOCAL_UDP: line %d: %s (%s)\n", __LINE__, #c, strerror(errno)); return 1; } } while (0)
typedef struct sockaddr_in addr;
static socklen_t len = sizeof(addr);
static addr at(const char *ip, int port) {
    addr a = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}
static int is(addr a, const char *ip, int port) {
    addr b = at(ip, port);
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}
static int udp(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval tv = {1, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return s;
}
static int bound(const char *ip, int port) {
    int s = udp();
    addr a = at(ip, port);
    if (bind(s, (void *)&a, len)) { perror("bind"); _exit(9); }
    return s;
}
static int port_of(int s) {
    addr a;
    socklen_t n = len;
    getsockname(s, (void *)&a, &n);
    return ntohs(a.sin_port);
}
static int join(int s, const char *ip, int port) {
    addr a = at(ip, port);
    return connect(s, (void *)&a, len);
}

/* A question to a server on its own address, as with 127.0.0.53. */
static int question(const char *server, const char *target, const char *from) {
    int s = bound(server, 15300), c = udp();
    char b[2000], big[1472];
    addr a;
    socklen_t n = len;
    EXPECT(!join(c, target, 15300));
    EXPECT(!getsockname(c, (void *)&a, &n) && is(a, "127.0.0.1", port_of(c)));
    for (int i = 0; i < 3; i++) {
        memset(big, 'a' + i, sizeof big);
        EXPECT(write(c, big, sizeof big) == sizeof big);
        n = len;
        EXPECT(recvfrom(s, b, sizeof b, 0, (void *)&a, &n) == sizeof big && !memcmp(b, big, sizeof big));
        EXPECT(is(a, "127.0.0.1", port_of(c)));
        EXPECT(sendto(s, "answer", 6, 0, (void *)&a, len) == 6);
        n = len;
        EXPECT(recvfrom(c, b, sizeof b, 0, (void *)&a, &n) == 6 && is(a, from, 15300));
    }
    close(s); close(c);
    return 0;
}
static int own(void) { return question("127.0.0.53", "127.0.0.53", "127.0.0.53"); }
static int wild(void) { return question("0.0.0.0", "127.0.0.1", "127.0.0.1"); }
static int zero(void) { return question("127.0.0.1", "0.0.0.0", "127.0.0.1"); }

/* Only the socket on the right address gets the datagram. */
static int address(void) {
    int one = bound("127.0.0.1", 15301), two = bound("127.0.0.2", 15301), c = udp();
    addr a = at("127.0.0.2", 15301);
    char b[8];
    EXPECT(sendto(c, "two", 3, 0, (void *)&a, len) == 3);
    EXPECT(recv(two, b, sizeof b, 0) == 3);
    EXPECT(recv(one, b, sizeof b, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    /* A connected socket ignores everybody else. */
    int other = bound("127.0.0.1", 15302);
    EXPECT(!join(one, "127.0.0.1", 15302));
    a = at("127.0.0.1", 15301);
    EXPECT(sendto(c, "no", 2, 0, (void *)&a, len) == 2);
    EXPECT(recv(one, b, sizeof b, MSG_DONTWAIT) == -1);
    EXPECT(sendto(other, "yes", 3, 0, (void *)&a, len) == 3 && recv(one, b, sizeof b, 0) == 3);
    close(one); close(two); close(c); close(other);
    return 0;
}

/* Nobody listens: a connected sender learns it at once. */
static int refused(void) {
    int c = udp(), e = 0;
    char b[8];
    socklen_t n = sizeof e;
    EXPECT(!join(c, "127.0.0.1", 15999));
    EXPECT(write(c, "x", 1) == 1);
    EXPECT(read(c, b, sizeof b) == -1 && errno == ECONNREFUSED);
    EXPECT(write(c, "x", 1) == 1);
    struct pollfd p = {c, POLLIN, 0};
    EXPECT(poll(&p, 1, 1000) == 1 && (p.revents & POLLERR));
    EXPECT(!getsockopt(c, SOL_SOCKET, SO_ERROR, &e, &n) && e == ECONNREFUSED);
    EXPECT(recv(c, b, sizeof b, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    addr a = at("127.0.0.1", 15999);
    int free_one = udp(); /* not connected: no error */
    for (int i = 0; i < 2; i++) EXPECT(sendto(free_one, "x", 1, 0, (void *)&a, len) == 1);
    /* AF_UNSPEC undoes connect(). */
    struct sockaddr none = {.sa_family = AF_UNSPEC};
    EXPECT(!connect(c, &none, sizeof none));
    EXPECT(write(c, "x", 1) == -1 && errno == EDESTADDRREQ);
    close(c); close(free_one);
    return 0;
}

static int peek(void) {
    int s = bound("127.0.0.1", 15303), c = udp();
    char b[16] = "";
    addr a = at("127.0.0.1", 15303);
    EXPECT(sendto(c, "0123456789", 10, 0, (void *)&a, len) == 10);
    EXPECT(recv(s, b, 4, MSG_PEEK) == 4 && !memcmp(b, "0123", 4));
    EXPECT(recv(s, b, 4, MSG_PEEK | MSG_TRUNC) == 10);
    EXPECT(recv(s, NULL, 0, MSG_PEEK | MSG_TRUNC) == 10); /* how systemd asks for the size */
    EXPECT(recv(s, b, sizeof b, 0) == 10 && !memcmp(b, "0123456789", 10));
    EXPECT(recv(s, b, sizeof b, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    struct iovec out[2] = {{"left", 4}, {"right", 5}}, in[2] = {{b, 6}, {b + 8, 8}};
    struct msghdr m = {.msg_name = &a, .msg_namelen = len, .msg_iov = out, .msg_iovlen = 2};
    EXPECT(sendmsg(c, &m, 0) == 9);
    m.msg_iov = in;
    EXPECT(recvmsg(s, &m, 0) == 9 && !memcmp(b, "leftri", 6) && !memcmp(b + 8, "ght", 3));
    EXPECT(is(a, "127.0.0.1", port_of(c)));
    close(s); close(c);
    return 0;
}

/* Sleeping readers wake up, and nothing arrives out of order. */
#define COUNT 40000
static void *sender(void *arg) {
    int c = *(int *)arg;
    char b[8];
    for (int i = 0; i < COUNT; i++) {
        if (write(c, &i, sizeof i) != sizeof i) return arg;
        if (i % 64 == 63 && read(c, b, sizeof b) != 2) return arg;
    }
    return NULL;
}
static int order(void) {
    int s = bound("127.0.0.1", 15304), c = udp(), ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN};
    pthread_t t;
    void *failed;
    EXPECT(!join(c, "127.0.0.1", 15304) && !epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev));
    EXPECT(!join(s, "127.0.0.1", port_of(c)));
    pthread_create(&t, NULL, sender, &c);
    for (int i = 0, got; i < COUNT; i++) {
        if (i % 128 < 64) EXPECT(epoll_wait(ep, &ev, 1, 1000) == 1);
        EXPECT(read(s, &got, sizeof got) == sizeof got);
        EXPECT(got == i);
        if (i % 64 == 63) EXPECT(write(s, "ok", 2) == 2);
    }
    pthread_join(t, &failed);
    EXPECT(!failed);
    close(s); close(c); close(ep);
    return 0;
}

/* An IPv6 socket also serves IPv4 clients. */
static int dual(void) {
    int s = socket(AF_INET6, SOCK_DGRAM, 0), c = udp(), off = 0;
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(15305)};
    struct timeval tv = {1, 0};
    char b[8], text[64];
    socklen_t n = sizeof a;
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    EXPECT(!bind(s, (void *)&a, n) && !join(c, "127.0.0.1", 15305));
    EXPECT(write(c, "four", 4) == 4);
    EXPECT(recvfrom(s, b, sizeof b, 0, (void *)&a, &n) == 4);
    inet_ntop(AF_INET6, &a.sin6_addr, text, sizeof text);
    EXPECT(!strcmp(text, "::ffff:127.0.0.1"));
    EXPECT(sendto(s, "six", 3, 0, (void *)&a, n) == 3 && read(c, b, sizeof b) == 3);
    close(s); close(c);
    return 0;
}

/* Up to the largest datagram, over IPv4, IPv6 and from IPv4 to IPv6. */
static char out[70000], in[70000];
static int large_on(int s, int c, int max) {
    int sizes[] = {1472, 1473, 2049, 4097, 9000, 32768, max};
    for (unsigned i = 0; i < sizeof out; i++) out[i] = i * 31 + i / 251;
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        int n = sizes[i];
        memset(in, 0, sizeof in);
        EXPECT(write(c, out, n) == n && read(s, in, sizeof in) == n && !memcmp(in, out, n));
        memset(in, 0, sizeof in);
        struct iovec o[3] = {{out, 100}, {out + 100, n / 2}, {out + 100 + n / 2, n - n / 2 - 100}};
        struct iovec p[2] = {{in, 1000}, {in + 1000, sizeof in - 1000}};
        struct msghdr m = {.msg_iov = o, .msg_iovlen = 3};
        EXPECT(sendmsg(c, &m, 0) == n);
        m.msg_iov = p; m.msg_iovlen = 2;
        EXPECT(recvmsg(s, &m, 0) == n && !memcmp(in, out, n) && !(m.msg_flags & MSG_TRUNC));
        /* A short buffer gets the start and learns that the rest is gone. */
        EXPECT(send(c, out, n, 0) == n);
        m = (struct msghdr){.msg_iov = p, .msg_iovlen = 1};
        EXPECT(recvmsg(s, &m, 0) == 1000 && (m.msg_flags & MSG_TRUNC));
    }
    EXPECT(send(c, out, max + 1, 0) == -1 && errno == EMSGSIZE);
    /* Two of them wait in the queue. */
    EXPECT(send(c, out, max, 0) == max && send(c, out + 1, max, 0) == max);
    EXPECT(recv(s, in, sizeof in, 0) == max && !memcmp(in, out, max));
    EXPECT(recv(s, in, sizeof in, 0) == max && !memcmp(in, out + 1, max));
    EXPECT(recv(s, in, sizeof in, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(s); close(c);
    return 0;
}
static int large(void) {
    int s = bound("127.0.0.1", 15306), c = udp();
    EXPECT(!join(c, "127.0.0.1", 15306));
    if (large_on(s, c, 65507)) return 1;
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(15307)};
    struct timeval tv = {1, 0};
    int off = 0;
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    c = udp();
    EXPECT(!bind(s, (void *)&a, sizeof a) && !join(c, "127.0.0.1", 15307));
    if (large_on(s, c, 65507)) return 1;
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    c = socket(AF_INET6, SOCK_DGRAM, 0);
    a.sin6_port = htons(15308);
    a.sin6_addr = in6addr_loopback;
    EXPECT(!bind(s, (void *)&a, sizeof a) && !connect(c, (void *)&a, sizeof a));
    return large_on(s, c, 65527);
}

int main(void) {
    struct { const char *name; int (*f)(void); } t[] = {
        {"own", own}, {"wild", wild}, {"zero", zero}, {"address", address},
        {"refused", refused}, {"peek", peek}, {"order", order}, {"dual", dual},
        {"large", large}};
    int failed = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct ifreq r = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    if (getpid() == 1) ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &r);
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        int st = 0;
        pid_t p = fork();
        if (!p) { alarm(10); int bad = t[i].f(); fflush(stdout); _exit(bad); }
        waitpid(p, &st, 0);
        printf("LOCAL_UDP: %s %s (status %#x)\n", t[i].name, st ? "BAD" : "ok", st);
        failed |= st;
    }
    printf("LOCAL_UDP: %s\n", failed ? "FAIL" : "PASS");
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return failed != 0;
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
    run_probe('local-udp-boot', INIT, 'LOCAL_UDP: PASS', timeout=60,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0')
    print('PASS')
