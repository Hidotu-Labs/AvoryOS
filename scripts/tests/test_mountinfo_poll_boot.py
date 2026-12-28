"""Verify that mountinfo poll reports a change once without a read."""

from boot_probe import run_probe


INIT = r"""
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    const char *path = "/proc/self/mountinfo";
    struct pollfd watch = {
        .fd = open(path, O_RDONLY),
        .events = POLLPRI,
    };
    struct pollfd other = { .fd = open(path, O_RDONLY), .events = POLLPRI };
    struct pollfd alias = { .fd = dup(watch.fd), .events = POLLPRI };
    if (watch.fd < 0 || other.fd < 0 || alias.fd < 0 ||
        poll(&watch, 1, 0) != 0 || poll(&other, 1, 0) != 0) {
        puts("MOUNTINFO_POLL: monitor did not start idle");
        goto poweroff;
    }
    if (mount("tmpfs", "/mnt", "tmpfs", 0, NULL) != 0) {
        perror("mount");
        goto poweroff;
    }
    struct pollfd fresh = { .fd = open(path, O_RDONLY), .events = POLLPRI };
    char byte;
    if (fresh.fd < 0 || poll(&fresh, 1, 0) != 0 ||
        read(fresh.fd, &byte, 1) != 1) {
        puts("MOUNTINFO_POLL: fresh open did not start idle and readable");
        goto poweroff;
    }
    close(fresh.fd);
    if (poll(&watch, 1, 0) != 1 || !(watch.revents & POLLPRI) ||
        poll(&other, 1, 0) != 1 || !(other.revents & POLLPRI)) {
        puts("MOUNTINFO_POLL: mount notification missing");
        goto poweroff;
    }
    if (poll(&watch, 1, 0) != 0 || poll(&other, 1, 0) != 0 ||
        poll(&alias, 1, 0) != 0) {
        puts("MOUNTINFO_POLL: mount notification repeated");
        goto poweroff;
    }
    int ep = epoll_create1(0);
    struct epoll_event event = { .events = EPOLLIN | EPOLLET };
    struct pollfd ep_watch = { .fd = ep, .events = POLLIN };
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, other.fd, &event) != 0 ||
        epoll_wait(ep, &event, 1, 0) != 1 || !(event.events & EPOLLIN) ||
        poll(&ep_watch, 1, 200) != 0) {
        puts("MOUNTINFO_POLL: edge-triggered monitor did not go idle");
        goto poweroff;
    }
    if (mkdir("/mnt/second", 0755) != 0 ||
        mount("tmpfs", "/mnt/second", "tmpfs", 0, NULL) != 0 ||
        poll(&watch, 1, 0) != 1 ||
        !(watch.revents & POLLPRI) || poll(&watch, 1, 0) != 0) {
        puts("MOUNTINFO_POLL: expected a single second mount notification");
        goto poweroff;
    }
    if (poll(&ep_watch, 1, 0) != 1 || !(ep_watch.revents & POLLIN) ||
        epoll_wait(ep, &event, 1, 0) != 1 || !(event.events & EPOLLERR) ||
        poll(&ep_watch, 1, 200) != 0) {
        puts("MOUNTINFO_POLL: expected a single epoll mount notification");
        goto poweroff;
    }
    /* An unmount in a private namespace belongs to that namespace's watchers
     * only; systemd rate-limits its own monitor at five events a second. */
    pid_t child = fork();
    if (child == 0) {
        if (unshare(CLONE_NEWNS) != 0 ||
            mount("tmpfs", "/tmp", "tmpfs", 0, NULL) != 0)
            _exit(2);
        struct pollfd own = { .fd = open(path, O_RDONLY), .events = POLLPRI };
        if (own.fd < 0 || poll(&own, 1, 0) != 0)
            _exit(3);
        if (umount2("/tmp", MNT_DETACH) != 0)
            _exit(4);
        _exit(poll(&own, 1, 0) == 1 && (own.revents & POLLPRI) ? 0 : 5);
    }
    int status = -1;
    if (child < 0 || waitpid(child, &status, 0) != child || status != 0) {
        printf("MOUNTINFO_POLL: private namespace child failed status=%x\n", status);
        goto poweroff;
    }
    if (poll(&watch, 1, 0) != 0 || poll(&ep_watch, 1, 200) != 0) {
        puts("MOUNTINFO_POLL: private namespace change leaked to the initial one");
        goto poweroff;
    }
    puts("MOUNTINFO_POLL: PASS");

poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


if __name__ == "__main__":
    run_probe("mountinfo-poll", INIT, "MOUNTINFO_POLL: PASS",
              setup=lambda root: (root / "mnt").mkdir(), accel="tcg")
