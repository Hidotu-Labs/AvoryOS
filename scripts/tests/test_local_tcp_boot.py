#!/usr/bin/env python3
"""Local TCP connections and pages whose access comes back.

A client may send as soon as connect() returns. That data could reach the
server before the last handshake packet and was thrown away, so the answer took
a second. A full accept queue reset clients that were already connected.

Each request here must be answered quickly over 127.0.0.1 and ::1. The second
part reads a page while another thread switches it between PROT_NONE and
read-write: untouched memory must stay zero for everyone.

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
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 2000
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void *serve(void *arg) {
    int l = *(int *)arg;
    char b[16];
    for (int i = 0; i < ROUNDS; i++) {
        int s = accept(l, NULL, NULL);
        if (s < 0) break;
        if (read(s, b, sizeof b) == 4) (void)!write(s, "pong", 4);
        close(s);
    }
    return NULL;
}
static int tcp(int family) {
    const char *name = family == AF_INET ? "127.0.0.1" : "::1";
    struct sockaddr_storage a = {.ss_family = family};
    socklen_t len = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    inet_pton(family, name, family == AF_INET ? (void *)&((struct sockaddr_in *)&a)->sin_addr
                                              : (void *)&((struct sockaddr_in6 *)&a)->sin6_addr);
    ((struct sockaddr_in *)&a)->sin_port = htons(8123); /* same place in both */
    int l = socket(family, SOCK_STREAM, 0), one = 1, slow = 0, bad = 0;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(l, (void *)&a, len) || listen(l, 16)) {
        printf("LOCAL_TCP: %s listen: %s\n", name, strerror(errno));
        return 1;
    }
    pthread_t t;
    pthread_create(&t, NULL, serve, &l);
    double worst = 0;
    for (int i = 0; i < ROUNDS && bad < 3; i++) {
        char b[16];
        double start = now();
        int c = socket(family, SOCK_STREAM, 0);
        struct timeval tv = {5, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (connect(c, (void *)&a, len) || write(c, "ping", 4) != 4 || read(c, b, sizeof b) != 4) {
            printf("LOCAL_TCP: %s round %d: %s\n", name, i, strerror(errno));
            bad++;
        }
        close(c);
        double took = now() - start;
        if (took > worst) worst = took;
        if (took > 0.5) slow++;
    }
    printf("LOCAL_TCP: %s failed=%d slow=%d worst=%.0fms\n", name, bad, slow, worst * 1000);
    if (bad) return 1; /* the server may still wait in accept() */
    pthread_join(t, NULL);
    close(l);
    return slow > 0;
}

#define PAGES 64
static volatile int stop;
static char *area;
/* Returning repeats the read until the page is readable again. */
static void on_segv(int s) { (void)s; }
static void *reader(void *arg) {
    (void)arg;
    while (!stop)
        for (int i = 0; i < PAGES; i++)
            (void)*(volatile char *)(area + i * 4096);
    return NULL;
}
static int access_comes_back(void) {
    struct sigaction sa = {.sa_handler = on_segv};
    pthread_t t[2];
    size_t size = PAGES * 4096;
    int dirty = 0;
    sigaction(SIGSEGV, &sa, NULL);
    area = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, reader, NULL);
    for (double end = now() + 8; now() < end && !dirty;) {
        madvise(area, size, MADV_DONTNEED);
        for (int i = 0; i < PAGES; i++) (void)*(volatile char *)(area + i * 4096);
        mprotect(area, size, PROT_NONE);
        for (volatile int i = 0; i < 2000; i++) ;
        mprotect(area, size, PROT_READ | PROT_WRITE);
        for (volatile int i = 0; i < 2000; i++) ;
        memset(area, 0xAA, size);
        char *fresh = mmap(NULL, size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (size_t i = 0; i < size; i++) dirty += fresh[i] != 0;
        munmap(fresh, size);
    }
    stop = 1;
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    printf("LOCAL_TCP: dirty bytes in new memory: %d\n", dirty);
    return dirty != 0;
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct ifreq r = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    if (getpid() == 1) ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &r);
    int failed = tcp(AF_INET);
    failed |= tcp(AF_INET6);
    failed |= access_comes_back();
    printf("LOCAL_TCP: %s\n", failed ? "FAIL" : "PASS");
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return failed;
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
    run_probe('local-tcp-boot', INIT, 'LOCAL_TCP: PASS', timeout=60,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0',
              qemu_args=('-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0'))
    print('PASS')
