"""Boot-test writing another process's uid_map/gid_map/setgroups, the way
systemd's PrivateUsers= does, and the permission checks around it."""

import argparse
from pathlib import Path

from boot_probe import run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>
static int bad;
#define CHECK(c) do { if (!(c)) { bad++; printf("USERNS_MAP: FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)

/* 0, or the errno of the failed write; -1 for a short write. */
static int put(int pid, const char *file, const char *text) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, file);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return errno;
    ssize_t n = write(fd, text, strlen(text));
    int e = n < 0 ? errno : n == (ssize_t)strlen(text) ? 0 : -1;
    close(fd);
    return e;
}
static const char *get(int pid, const char *file) {
    static char buf[512];
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, file);
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (fd >= 0) close(fd);
    buf[n < 0 ? 0 : n] = 0;
    return buf;
}
/* A process sleeping in its own new user namespace, created as `uid`. */
static int target(int uid) {
    int p[2]; char c;
    pipe(p);
    int pid = fork();
    if (!pid) {
        if (uid && (setgid(uid) || setuid(uid))) _exit(1);
        if (unshare(CLONE_NEWUSER)) _exit(2);
        write(p[1], "x", 1);
        for (;;) pause();
    }
    close(p[1]);
    int n, st = 0;
    /* AvoryOS lets an ignored SIGCHLD interrupt a pipe read; Linux does not. */
    do n = read(p[0], &c, 1); while (n < 0 && errno == EINTR);
    if (n != 1) {
        waitpid(pid, &st, WNOHANG);
        printf("USERNS_MAP: target(%d) read %d, errno %d, status 0x%x\n", uid, n, errno, st);
        bad++;
    }
    close(p[0]);
    return pid;
}
static void finish(int pid) { kill(pid, SIGKILL); waitpid(pid, 0, 0); }
/* Runs put() as an unprivileged user and returns its result. */
static int put_as(int uid, int pid, const char *file, const char *text) {
    int st, kid = fork();
    if (!kid) {
        if (setgid(uid) || setuid(uid)) _exit(99);
        _exit(put(pid, file, text) & 0xff);
    }
    waitpid(kid, &st, 0);
    return WEXITSTATUS(st);
}
int main(void) {
    /* Let late boot messages finish: the serial console mixes them in. */
    sleep(2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("USERNS_MAP: START\n");
    /* systemd's sequence: a helper writes, from the parent namespace. */
    int t = target(0);
    CHECK(!*get(t, "uid_map"));
    CHECK(put(t, "setgroups", "deny\n") == 0);
    CHECK(put(t, "uid_map", "0 0 1\n65534 65534 1\n") == 0);
    CHECK(put(t, "gid_map", "0 0 1\n") == 0);
    CHECK(!strcmp(get(t, "uid_map"), "         0          0          1\n"
                                     "     65534      65534          1\n"));
    CHECK(!strcmp(get(t, "setgroups"), "deny\n"));
    CHECK(put(t, "uid_map", "0 0 1\n") == EPERM);      /* only once */
    CHECK(put(t, "setgroups", "allow\n") == EPERM);
    finish(t);
    /* Malformed maps. */
    t = target(0);
    CHECK(put(t, "uid_map", "0 0\n") == EINVAL);
    CHECK(put(t, "uid_map", "0 0 0\n") == EINVAL);
    CHECK(put(t, "uid_map", "0 0 10\n5 100 1\n") == EINVAL);
    CHECK(put(t, "uid_map", "0 0 10\n100 5 1\n") == EINVAL);
    CHECK(put(t, "uid_map", "1 1 4294967295\n") == EINVAL);
    /* Other users may not touch it; a large range is fine for root. */
    CHECK(put_as(1000, t, "uid_map", "0 1000 1\n") != 0);
    CHECK(!*get(t, "uid_map"));
    CHECK(put(t, "uid_map", "0 100000 65536\n") == 0);
    finish(t);
    /* An unprivileged creator maps only its own id, and drops setgroups. */
    t = target(1000);
    CHECK(put_as(1000, t, "uid_map", "0 0 1\n") == EPERM);
    CHECK(put_as(1000, t, "uid_map", "0 1000 2\n") == EPERM);
    CHECK(put_as(1001, t, "uid_map", "0 1001 1\n") != 0);
    CHECK(put_as(1000, t, "uid_map", "0 1000 1\n") == 0);
    CHECK(put_as(1000, t, "gid_map", "0 1000 1\n") == EPERM);
    CHECK(put_as(1000, t, "setgroups", "deny") == 0);
    CHECK(put_as(1000, t, "gid_map", "0 1000 1\n") == 0);
    finish(t);
    /* The initial namespace, and a process mapping itself (unshare -r). */
    CHECK(put(1, "uid_map", "0 0 1\n") == EPERM);
    int st, kid = fork();
    if (!kid) {
        if (setgid(1000) || setuid(1000) || unshare(CLONE_NEWUSER)) _exit(1);
        if (put(getpid(), "uid_map", "0 0 1\n") != EPERM) _exit(2);
        if (put(getpid(), "setgroups", "deny") || put(getpid(), "uid_map", "0 1000 1\n") ||
            put(getpid(), "gid_map", "0 1000 1\n")) _exit(3);
        /* A nested namespace cannot map ids its parent lacks. */
        if (unshare(CLONE_NEWUSER)) _exit(4);
        if (put(getpid(), "uid_map", "0 1000 1\n") != EPERM) _exit(5);
        if (put(getpid(), "uid_map", "0 0 1\n")) _exit(6);
        _exit(0);
    }
    waitpid(kid, &st, 0);
    CHECK(st == 0);
    if (st) printf("self map status %d\n", WEXITSTATUS(st));
    /* Kernel messages from other CPUs can land inside a line, so repeat it. */
    for (int i = 0; i < 6; i++) {
        usleep(300000);
        printf(bad ? "USERNS_MAP: FAILED\n" : "USERNS_MAP: PASS\n");
    }
    reboot(RB_POWER_OFF);
    return 1;
}
"""

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--accel", choices=("kvm", "tcg"),
                        default="kvm" if Path("/dev/kvm").exists() else "tcg")
    args = parser.parse_args()
    run_probe("userns-map", INIT, "USERNS_MAP: PASS", timeout=60, accel=args.accel,
              kernel_cmdline="kpi_amdgpu=0 init=/bin/probe-init")
    print("USERNS_MAP_TEST: PASS")
