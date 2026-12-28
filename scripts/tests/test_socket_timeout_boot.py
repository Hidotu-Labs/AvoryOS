#!/usr/bin/env python3
"""SO_RCVTIMEO and SO_SNDTIMEO on TCP (IPv4, IPv6), UDP and Unix sockets.

TCP ignored both, so a program could wait for ever on a silent connection.
Blocking stream sends must also send everything, not only what fits.
--host only compiles the program and runs it on this machine.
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
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("SOCKET_TIMEOUT: line %d: ", __LINE__); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static const char *what;
static void set(int fd, int opt, int ms) {
    struct timeval v = {ms / 1000, ms % 1000 * 1000}, r = {-1, -1}; socklen_t n = sizeof r;
    CHECK(!setsockopt(fd, SOL_SOCKET, opt, &v, sizeof v), "%s: set", what);
    CHECK(!getsockopt(fd, SOL_SOCKET, opt, &r, &n) && n == sizeof r, "%s: get", what);
    long got = r.tv_sec * 1000 + r.tv_usec / 1000;
    CHECK(got >= ms && got <= ms + 10, "%s: read back %ld, not %d ms", what, got, ms);
}
/* The call must fail with EAGAIN after about ms. */
#define EXPIRES(call, ms) do { double t = now(); alarm(5); errno = 0; long r = (call); int e = errno; t = now() - t; alarm(0); errno = e; \
    CHECK(r == -1 && e == EAGAIN && t >= (ms) - 1 && t < (ms) + 100, "%s: " #call " gave %ld after %.0f ms", what, r, t); } while (0)
static void on_alarm(int s) { (void)s; }
static void pair_test(int a, int b) {
    static char big[65536]; char c[8];
    struct msghdr m = {.msg_iov = &(struct iovec){c, 8}, .msg_iovlen = 1};
    set(a, SO_RCVTIMEO, 300);
    EXPIRES(recv(a, c, 8, 0), 300); EXPIRES(read(a, c, 8), 300); EXPIRES(recvmsg(a, &m, 0), 300);
    CHECK(write(b, "x", 1) == 1 && read(a, c, 8) == 1, "%s: data", what);
    set(a, SO_RCVTIMEO, 1200); EXPIRES(recv(a, c, 8, 0), 1200);
    set(a, SO_SNDTIMEO, 300);
    /* Data still on its way to the peer makes room again, so fill until it stays full. */
    int quiet = 0, passes = 0; long total = 0;
    for (; quiet < 3 && passes < 60; passes++) { long r, n = 0; while ((r = send(a, big, sizeof big, MSG_DONTWAIT)) > 0) n += r; total += n; quiet = n ? 0 : quiet + 1; usleep(50000); }
    printf("%s: full after %d passes, %ld bytes\n", what, passes, total); CHECK(quiet == 3, "%s: never stays full", what);
    struct msghdr full = {.msg_iov = &(struct iovec){big, sizeof big}, .msg_iovlen = 1}; EXPIRES(sendmsg(a, &full, 0), 300);
    EXPIRES(send(a, big, sizeof big, 0), 300); EXPIRES(write(a, big, sizeof big), 300);
    /* no timeout again: only the signal ends the wait */
    set(a, SO_RCVTIMEO, 0); struct itimerval it = {.it_value = {0, 500000}}; double t = now(); setitimer(ITIMER_REAL, &it, 0);
    CHECK(recv(a, c, 8, 0) == -1 && errno == EINTR && now() - t > 450 && now() - t < 700, "%s: signal after %.0f ms", what, now() - t);
}
/* A blocking send takes everything, however slowly the peer reads. */
enum { ALL = 3000000 };
static void reader(int fd) {
    static unsigned char b[50000]; long got = 0, r; int wrong = 0;
    while (got < ALL && (r = read(fd, b, sizeof b)) > 0) { for (long i = 0; i < r; i++) wrong += b[i] != (unsigned char)((got + i) * 7 >> 3); got += r; usleep(3000); }
    _exit(wrong || got != ALL);
}
static void whole(int a, int b) {
    static unsigned char d[ALL]; for (long i = 0; i < ALL; i++) d[i] = (unsigned char)(i * 7 >> 3);
    char path[] = "/tmp/sendfileXXXXXX"; int f = mkstemp(path); unlink(path); CHECK(f >= 0 && write(f, d, ALL) == ALL, "file");
    for (int how = 0; how < 5; how++) {
        pid_t p = fork(); if (!p) reader(b);
        struct iovec v[3] = {{d, 70000}, {d + 70000, 5}, {d + 70005, ALL - 70005}}; struct msghdr m = {.msg_iov = v, .msg_iovlen = 3}; off_t o = 0;
        long r = how == 0 ? send(a, d, ALL, 0) : how == 1 ? write(a, d, ALL) : how == 2 ? sendmsg(a, &m, 0) : how == 3 ? writev(a, v, 3) : sendfile(a, f, &o, ALL);
        CHECK(r == ALL, "%s: method %d sent only %ld bytes", what, how, r); if (r != ALL) kill(p, SIGKILL);
        int st = -1; while (waitpid(p, &st, 0) < 0 && errno == EINTR) ; CHECK(!st, "%s: method %d: wrong data", what, how); if (r != ALL) break;
    }
    fcntl(a, F_SETFL, O_NONBLOCK); off_t o = 0; long r; int n = 0; do { while ((r = sendfile(a, f, &o, ALL)) > 0) o = 0; o = 0; usleep(50000); } while (++n < 4);
    CHECK(r == -1 && errno == EAGAIN, "%s: sendfile to a full socket gave %ld", what, r); close(f);
}
/* A descriptor sent with a large message arrives once, with the first byte. */
static void fd_first(void) {
    static char d[ALL]; int s[2], p[2]; CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s) && !pipe(p), "socketpair"); set(s[0], SO_SNDTIMEO, 5000);
    pid_t child = fork();
    if (!child) {
        long got = 0, r; int fds = 0, at = -1;
        do { static char b[40000]; union { char c[64]; struct cmsghdr h; } u; struct msghdr m = {.msg_iov = &(struct iovec){b, sizeof b}, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof u};
            r = recvmsg(s[1], &m, 0); if (r > 0 && CMSG_FIRSTHDR(&m)) { fds++; at = got; } if (r > 0) got += r; usleep(1000); } while (r > 0 && got < ALL);
        _exit(got != ALL || fds != 1 || at != 0);
    }
    union { char c[CMSG_SPACE(sizeof(int))]; struct cmsghdr h; } u = {.h = {.cmsg_len = CMSG_LEN(sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS}}; memcpy(CMSG_DATA(&u.h), p, sizeof(int));
    struct msghdr m = {.msg_iov = &(struct iovec){d, ALL}, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof u};
    long r = sendmsg(s[0], &m, 0); CHECK(r == ALL, "message with a descriptor sent only %ld bytes", r); if (r != ALL) kill(child, SIGKILL);
    int st = -1; while (waitpid(child, &st, 0) < 0 && errno == EINTR) ; CHECK(!st, "descriptor or data arrived wrong");
}
static void tcp(int family) {
    union { struct sockaddr s; struct sockaddr_in v4; struct sockaddr_in6 v6; } a = {.s.sa_family = family}; socklen_t n = family == AF_INET ? sizeof a.v4 : sizeof a.v6;
    if (family == AF_INET) a.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK); else a.v6.sin6_addr = in6addr_loopback;
    int l = socket(family, SOCK_STREAM, 0), c = socket(family, SOCK_STREAM, 0);
    CHECK(!bind(l, &a.s, n) && !listen(l, 4) && !getsockname(l, &a.s, &n), "%s: listen", what);
    set(l, SO_RCVTIMEO, 400); EXPIRES(accept(l, 0, 0), 400);
    set(c, SO_SNDTIMEO, 2000); CHECK(!connect(c, &a.s, n), "%s: connect", what);
    int s = accept(l, 0, 0); CHECK(s >= 0, "%s: accept", what);
    char x; EXPIRES(read(s, &x, 1), 400); /* inherited */
    set(c, SO_SNDTIMEO, 0); whole(c, s); close(s); close(c);
    c = socket(family, SOCK_STREAM, 0); CHECK(!connect(c, &a.s, n), "%s: connect", what); s = accept(l, 0, 0);
    pair_test(c, s); close(s); close(c); close(l);
}
/* What a 32-bit program does: 8 bytes. The kernel takes 32-bit system calls
 * only from 32-bit code, so copy this below 4 GB and change code segment there. */
__asm__(".text\ntramp: push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
    "mov %rsp, 5f(%rip)\nlea tramp+8128(%rip), %rsp\nlea 3f(%rip), %r8\nmov %r8d, 4f(%rip)\nlcall *4f(%rip)\n"
    "mov 5f(%rip), %rsp\npop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n"
    ".code32\n3: int $0x80\nlret\n.code64\n4: .long 0\n.word 0x23\n5: .quad 0\ntramp_end:\n");
extern const char tramp[], tramp_end[];
static char *low; /* code, then a stack */
static long call32(long nr, long a, long b, long c, void *d, long e) {
    memcpy(low, tramp, tramp_end - tramp); register char *fn __asm__("r9") = low;
    long r; __asm__ volatile("sub $128, %%rsp\n\tcall *%%r9\n\tadd $128, %%rsp"
        : "=a"(r), "+r"(fn), "+b"(a), "+c"(b), "+d"(c), "+S"(d), "+D"(e) : "0"(nr) : "memory", "cc", "r8", "r10", "r11");
    return (int)r;
}
static void old32(void) {
    int s[2]; what = "32-bit"; CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s), "socketpair");
    int *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0); char c;
    low = mmap(0, 8192, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0); CHECK(low != MAP_FAILED, "mmap");
    m[0] = 1; m[1] = 250000; long r = call32(366, s[0], SOL_SOCKET, 20, m, 8); CHECK(!r, "set %ld", r); EXPIRES(read(s[0], &c, 1), 1250);
    m[0] = m[1] = 7; m[4] = 8; r = call32(365, s[0], SOL_SOCKET, 20, m, (long)(m + 4)); CHECK(!r && m[0] == 1 && m[4] == 8 && m[1] >= 250000 && m[1] < 260000, "get %ld: %d %d", r, m[0], m[1]);
}
int main(int argc, char **argv) {
    (void)argv; setvbuf(stdout, NULL, _IOLBF, 0); signal(SIGPIPE, SIG_IGN);
    sigaction(SIGALRM, &(struct sigaction){.sa_handler = on_alarm}, 0);
    struct ifreq r = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    if (getpid() == 1) ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &r);
    mkdir("/tmp", 0777); what = "TCP"; tcp(AF_INET); what = "TCP over IPv6"; tcp(AF_INET6);
    int s[2]; what = "Unix"; CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s), "socketpair"); whole(s[0], s[1]); close(s[0]); close(s[1]);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s), "socketpair"); pair_test(s[0], s[1]); fd_first();
    for (int f = 0; f < 2; f++) { what = f ? "UDP over IPv6" : "UDP"; int u = socket(f ? AF_INET6 : AF_INET, SOCK_DGRAM, 0); char c;
        struct sockaddr_in6 a = {.sin6_family = f ? AF_INET6 : AF_INET}; bind(u, (void *)&a, f ? sizeof a : sizeof(struct sockaddr_in)); set(u, SO_RCVTIMEO, 300); EXPIRES(recv(u, &c, 1, 0), 300); }
    struct timeval half = {0, 500}, wrong = {0, 1000000}; int u = socket(AF_INET, SOCK_STREAM, 0); socklen_t n = sizeof half;
    CHECK(!setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &half, n) && !getsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &half, &n) && half.tv_usec > 0, "half a millisecond became none");
    CHECK(setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &wrong, n) == -1 && errno == EDOM, "wrong value"); CHECK(setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &wrong, 4) == -1 && errno == EINVAL, "short value");
    if (argc < 2) old32();
    printf("SOCKET_TIMEOUT: %s\n", bad ? "FAIL" : "PASS"); fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return bad;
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
    run_probe('socket-timeout-boot', INIT, 'SOCKET_TIMEOUT: PASS', timeout=90)
    print('PASS')
