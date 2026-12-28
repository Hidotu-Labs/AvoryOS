#!/usr/bin/env python3
"""Large UDP datagrams through a network card.

The guest sends datagrams of up to 65507 bytes to an echo server on this
machine, reached through QEMU's private user network. They leave as IP
fragments and come back as fragments. The server listens on 127.0.0.1 only.
"""
import socket
import subprocess
import sys
import threading
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static char out[70000], in[70000];
static struct sockaddr_in at(const char *ip, int port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}
static int echo(int s, int n) {
    /* An old answer may still arrive after a lost round. */
    static int serial;
    memcpy(out, &(int){++serial}, 4);
    for (int try = 0; try < 3; try++) {
        if (send(s, out, n, 0) != n) { printf("UDP_FRAGMENT: send %d: %s\n", n, strerror(errno)); return 1; }
        int r;
        do r = recv(s, in, sizeof in, 0);
        while (r >= 4 && memcmp(in, out, 4)); /* late answer to an earlier round */
        if (r == n && !memcmp(in, out, n)) return 0;
        printf("UDP_FRAGMENT: size %d got %d (%s)\n", n, r, r < 0 ? strerror(errno) : "different");
    }
    return 1;
}
static long free_kb(void) { struct sysinfo i; sysinfo(&i); return i.freeram / 1024 * i.mem_unit; }
int main(void) {
    int failed = 0, control = socket(AF_INET, SOCK_DGRAM, 0), port = HOST_PORT;
    struct ifreq r = {.ifr_name = "eth0"};
    struct sockaddr_in a = at("10.0.2.15", 0);
    struct timeval tv = {1, 0};
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (unsigned i = 0; i < sizeof out; i++) out[i] = i * 31 + i / 251;
    sleep(3); /* the card starts in the background */
    memcpy(&r.ifr_addr, &a, sizeof a);
    if (ioctl(control, SIOCSIFADDR, &r)) { perror("UDP_FRAGMENT: address"); failed = 1; }
    r.ifr_flags = IFF_UP | IFF_RUNNING;
    ioctl(control, SIOCSIFFLAGS, &r);

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    a = at("10.0.2.2", port);
    failed |= connect(s, (void *)&a, sizeof a);
    int sizes[] = {100, 1472, 1473, 2952, 2953, 5000, 9000, 30000, 60000, 65507};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes && !failed; i++) {
        int bad = echo(s, sizes[i]);
        printf("UDP_FRAGMENT: %d bytes %s\n", sizes[i], bad ? "BAD" : "ok");
        failed |= bad;
    }
    /* A program that looks for the packet size wants the error instead. */
    int mode = IP_PMTUDISC_DO;
    if (setsockopt(s, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof mode) || echo(s, 1472) ||
        send(s, out, 1473, 0) != -1 || errno != EMSGSIZE) {
        printf("UDP_FRAGMENT: IP_MTU_DISCOVER BAD\n");
        failed = 1;
    }
    mode = IP_PMTUDISC_WANT;
    setsockopt(s, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof mode);

    /* Every reassembled datagram used to lose 8 KB. */
    for (int i = 0; i < 200 && !failed; i++) failed |= echo(s, 3000);
    long before = free_kb();
    for (int i = 0; i < 1500 && !failed; i++) failed |= echo(s, 3000);
    long lost = before - free_kb();
    printf("UDP_FRAGMENT: 1500 rounds used %ld KB\n", lost);
    failed |= lost > 6000;
    before = free_kb(); /* the counter itself must notice 16 MB */
    volatile char *block = malloc(16 << 20);
    for (int i = 0; i < 16 << 20; i += 4096) block[i] = 1;
    if (before - free_kb() < 12000) { printf("UDP_FRAGMENT: memory counter BAD\n"); failed = 1; }

    /* The machine's own address stays inside the machine. */
    int own = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in from;
    socklen_t n = sizeof from;
    setsockopt(own, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    a = at("10.0.2.15", 15400);
    if (bind(own, (void *)&a, sizeof a) || sendto(c, out, 20000, 0, (void *)&a, sizeof a) != 20000 ||
        recvfrom(own, in, sizeof in, 0, (void *)&from, &n) != 20000 || memcmp(in, out, 20000) ||
        from.sin_addr.s_addr != a.sin_addr.s_addr) {
        printf("UDP_FRAGMENT: own address BAD (%s)\n", strerror(errno));
        failed = 1;
    } else printf("UDP_FRAGMENT: own address ok\n");
    printf("UDP_FRAGMENT: %s\n", failed ? "FAIL" : "PASS");
    fflush(stdout);
    reboot(RB_POWER_OFF);
}
"""


received = {}


def serve(server):
    while True:
        try:
            data, peer = server.recvfrom(65535)
            received[len(data)] = received.get(len(data), 0) + 1
            server.sendto(data, peer)
        except OSError:
            return


if __name__ == '__main__':
    from boot_probe import run_probe
    card = sys.argv[1] if len(sys.argv) > 1 else 'e1000'
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
        server.bind(('127.0.0.1', 0))
        threading.Thread(target=serve, args=(server,), daemon=True).start()
        init = INIT.replace('HOST_PORT', str(server.getsockname()[1]))
        try:
            run_probe('udp-fragment-boot', init, 'UDP_FRAGMENT: PASS', timeout=60,
                      kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0',
                      qemu_args=('-netdev', 'user,id=n0', '-device', card + ',netdev=n0'))
        finally:
            print('server received (size: count):', received)
    print('PASS')
