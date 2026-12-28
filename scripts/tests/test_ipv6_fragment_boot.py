#!/usr/bin/env python3
"""IPv6 fragments through a network card, with this machine's Linux as the peer.

The guest sends datagrams of up to 65527 bytes to an echo server and then runs
one itself. The host side answers, and also sends fragments out of order,
twice, overlapping and one at a time, plus a large ping. Everything happens in
a private network namespace with its own virtual link; no real network is used.
Pass the card model as the argument (default e1000).
"""
import os
import random
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

GUEST = 'fe80::5054:ff:fe12:3456'
GUEST_MAC = bytes.fromhex('525400123456')
HOST = 'fe80::1'
HOST_PORT, GUEST_PORT = 15600, 15601

INIT = r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <unistd.h>

static char out[70000], in[70000];
static int echo(int s, int n) {
    static int serial;
    memcpy(out, &(int){++serial}, 4);
    for (int try = 0; try < 3; try++) {
        if (send(s, out, n, 0) != n) { printf("IPV6_FRAGMENT: send %d: %s\n", n, strerror(errno)); return 1; }
        int r;
        do r = recv(s, in, sizeof in, 0);
        while (r >= 4 && memcmp(in, out, 4));
        if (r == n && !memcmp(in, out, n)) return 0;
        printf("IPV6_FRAGMENT: size %d got %d (%s)\n", n, r, r < 0 ? strerror(errno) : "different");
    }
    return 1;
}
static void on_alarm(int n) { (void)n; }
static long free_kb(void) { struct sysinfo i; sysinfo(&i); return i.freeram / 1024 * i.mem_unit; }
static int refused(int s, int option, int on, int off) {
    int bad = setsockopt(s, IPPROTO_IPV6, option, &on, sizeof on) || echo(s, 1452) ||
              send(s, out, 1453, 0) != -1 || errno != EMSGSIZE;
    setsockopt(s, IPPROTO_IPV6, option, &off, sizeof off);
    return bad || echo(s, 1453);
}
int main(void) {
    int failed = 0;
    struct timeval tv = {1, 0};
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(15600), .sin6_scope_id = 2};
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (unsigned i = 0; i < sizeof out; i++) out[i] = i * 31 + i / 251;
    sleep(3); /* the card starts in the background */
    inet_pton(AF_INET6, "fe80::1", &a.sin6_addr);
    int s = socket(AF_INET6, SOCK_DGRAM, 0);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    failed |= connect(s, (void *)&a, sizeof a);
    /* A receive timeout and a signal both end the wait. */
    int quiet = socket(AF_INET6, SOCK_DGRAM, 0);
    struct timeval half = {0, 500000};
    setsockopt(quiet, SOL_SOCKET, SO_RCVTIMEO, &half, sizeof half);
    failed |= bind(quiet, (void *)&(struct sockaddr_in6){.sin6_family = AF_INET6}, sizeof a);
    alarm(10);
    if (recv(quiet, in, 10, 0) != -1 || errno != EAGAIN) { printf("IPV6_FRAGMENT: timeout BAD\n"); failed = 1; }
    alarm(0);
    struct sigaction action = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &action, NULL);
    half.tv_sec = 5;
    setsockopt(quiet, SOL_SOCKET, SO_RCVTIMEO, &half, sizeof half);
    alarm(1);
    if (recv(quiet, in, 10, 0) != -1 || errno != EINTR) { printf("IPV6_FRAGMENT: signal BAD\n"); failed = 1; }
    int sizes[] = {100, 1452, 1453, 2888, 2889, 5000, 9000, 30000, 60000, 65527};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes && !failed; i++) {
        int bad = echo(s, sizes[i]);
        printf("IPV6_FRAGMENT: %d bytes %s\n", sizes[i], bad ? "BAD" : "ok");
        failed |= bad;
    }
    if (!failed && (refused(s, 23, 2, 1) || refused(s, 62, 1, 0))) {
        printf("IPV6_FRAGMENT: don't fragment BAD\n");
        failed = 1;
    }
    for (int i = 0; i < 200 && !failed; i++) failed |= echo(s, 3000);
    long before = free_kb();
    for (int i = 0; i < 1500 && !failed; i++) failed |= echo(s, 3000);
    long lost = before - free_kb();
    printf("IPV6_FRAGMENT: 1500 rounds used %ld KB\n", lost);
    failed |= lost > 6000;

    int server = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 from, any = {.sin6_family = AF_INET6, .sin6_port = htons(15601)};
    tv.tv_sec = 30;
    setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    failed |= bind(server, (void *)&any, sizeof any);
    if (!failed) send(s, "READY", 5, 0);
    while (!failed) {
        socklen_t n = sizeof from;
        int r = recvfrom(server, in, sizeof in, 0, (void *)&from, &n);
        if (r == 7 && !memcmp(in, "VERDICT", 7)) break;
        if (r < 0 || (r == 6 && !memcmp(in, "FAILED", 6))) { printf("IPV6_FRAGMENT: host part BAD\n"); failed = 1; break; }
        sendto(server, in, r, 0, (void *)&from, n);
    }
    printf("IPV6_FRAGMENT: %s\n", failed ? "FAIL" : "PASS");
    fflush(stdout);
    reboot(RB_POWER_OFF);
}
"""


def csum(data):
    data += b'\0' * (len(data) % 2)
    total = sum(struct.unpack(f'!{len(data) // 2}H', data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


class Driver:
    def __init__(self, index):
        self.index = index
        self.raw = socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, 0)
        self.udp = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        self.udp.bind((HOST, 0, 0, index))
        self.udp.settimeout(1)
        self.failed = []

    def segment(self, data):
        size = len(data) + 8
        pseudo = (socket.inet_pton(socket.AF_INET6, HOST) + socket.inet_pton(socket.AF_INET6, GUEST)
                  + struct.pack('!II', size, 17))
        head = (self.udp.getsockname()[1], GUEST_PORT, size)
        check = csum(pseudo + struct.pack('!4H', *head, 0) + data) or 0xffff
        return struct.pack('!4H', *head, check) + data

    def fragment(self, ident, whole, start, end, more=None):
        more = end < len(whole) if more is None else more
        body = struct.pack('!BBHI', 17, 0, start | more, ident) + whole[start:end]
        packet = (struct.pack('!IHBB', 6 << 28, len(body), 44, 64) + socket.inet_pton(socket.AF_INET6, HOST)
                  + socket.inet_pton(socket.AF_INET6, GUEST) + body)
        self.raw.sendto(packet, ('tap0', 0x86dd, 0, 0, GUEST_MAC))

    def case(self, name, data, send, answer=True):
        self.udp.settimeout(1 if answer else 0.3)
        good = False
        send()
        try:
            good = self.udp.recvfrom(70000)[0] == data and answer
        except socket.timeout:
            good = not answer
        print(f'{name}: {"ok" if good else "BAD"}')
        if not good:
            self.failed.append(name)

    def run(self):
        ident = random.getrandbits(31)
        for size in (1453, 20000, 65527):
            data = os.urandom(size)
            self.case(f'Linux sends {size}', data,
                      lambda: self.udp.sendto(data, (GUEST, GUEST_PORT, 0, self.index)))
        data = os.urandom(6000 - 8 + 3)
        whole = self.segment(data)
        parts = [(i, min(i + 1000, len(whole))) for i in range(0, len(whole), 1000)]

        def crafted(name, order, answer=True, extra=lambda n: None):
            nonlocal ident
            ident += 1

            def send():
                for part in order:
                    if part is None:
                        extra(ident)
                    else:
                        self.fragment(ident, whole, *part)
            self.case(name, data, send, answer)

        shuffled = parts[:]
        random.shuffle(shuffled)
        crafted('last first', parts[::-1])
        crafted('shuffled', shuffled)
        crafted('each twice', [p for p in parts[:-1] for _ in (0, 1)] + parts[-1:])
        crafted('single missing', parts[:2] + parts[3:], False)
        crafted('overlap', parts[:2] + [None] + parts[2:], False,
                lambda n: self.fragment(n, whole, 1504, 2504))
        crafted('two ends', parts[:3] + [None] + parts[3:], False,
                lambda n: self.fragment(n, whole, 3000, 3500, False))
        crafted('past the end', parts[-1:] + [None] + parts[:-1], False,
                lambda n: self.fragment(n, whole + b'x' * 4000, 7000, 8000, True))
        # More unfinished datagrams than the guest has room for
        for i in range(10):
            ident += 1
            self.fragment(ident, whole, *parts[0])
        crafted('after unfinished ones', parts)
        short, long_data, long_whole = os.urandom(50), data, whole
        data, whole = short, self.segment(short)
        crafted('only one fragment', [(0, len(whole))])
        data, whole = long_data, long_whole

        ping = socket.socket(socket.AF_INET6, socket.SOCK_RAW, socket.IPPROTO_ICMPV6)
        ping.settimeout(1)
        body = struct.pack('!HH', 77, 1) + os.urandom(20000)
        ping.sendto(struct.pack('!BBH', 128, 0, 0) + body, (GUEST, 0, 0, self.index))
        good, until = False, time.time() + 1
        try:
            while not good and time.time() < until:
                reply = ping.recvfrom(70000)[0]
                good = reply[0] == 129 and reply[4:] == body
        except socket.timeout:
            pass
        print('large ping:', 'ok' if good else 'BAD')
        if not good:
            self.failed.append('large ping')


def trace():
    raw = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
    raw.bind(('tap0', 0))
    for _ in range(40):
        data, where = raw.recvfrom(2000)
        print('frame', where[2], len(data), data[:80].hex(), flush=True)


def serve(server, driver):
    while True:
        data, peer = server.recvfrom(70000)
        if data != b'READY':
            server.sendto(data, peer)
            continue
        try:
            driver.run()
        except Exception as error:
            print('host error:', repr(error))
            driver.failed.append('error')
        sys.stdout.flush()
        driver.udp.sendto(b'FAILED' if driver.failed else b'VERDICT', (GUEST, GUEST_PORT, 0, driver.index))


def main():
    card = sys.argv[1] if len(sys.argv) > 1 else 'e1000'
    if os.environ.get('AVORY_TEST_NETNS') != '1':
        os.environ['AVORY_TEST_NETNS'] = '1'
        os.execvp('unshare', ['unshare', '-Urn', sys.executable, os.path.abspath(__file__), card])
    from boot_probe import run_probe
    for command in ('link set lo up', 'tuntap add tap0 mode tap', 'link set tap0 addrgenmode none',
                    f'-6 addr add {HOST}/64 dev tap0 nodad',
                    'link set tap0 up'):
        subprocess.run(['ip', *command.split()], check=True)
    index = socket.if_nametoindex('tap0')
    server = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
    server.bind((HOST, HOST_PORT, 0, index))
    driver = Driver(index)
    if os.environ.get('TRACE'):
        threading.Thread(target=trace, daemon=True).start()
    threading.Thread(target=serve, args=(server, driver), daemon=True).start()
    run_probe('ipv6-fragment-boot', INIT, 'IPV6_FRAGMENT: PASS', timeout=45,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0',
              qemu_args=('-netdev', 'tap,id=n0,ifname=tap0,script=no,downscript=no',
                         '-device', card + ',netdev=n0,mac=52:54:00:12:34:56'))
    print('PASS')


if __name__ == '__main__':
    main()
