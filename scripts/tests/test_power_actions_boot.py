"""Boot-test what Shut Down, Restart and Hibernate need from the kernel.

  power-off, reboot  the inhibitor FIFO systemd-logind opens in its private
                     mount namespace, the SIGCHLD wait in systemd-shutdown, and
                     the reboot() call itself
  hibernate          /sys/power as logind reads it, then a real S4 cycle: the
                     guest swaps to a partition, hibernates to the same one, is
                     started again and must find its memory and swap intact

    python3 scripts/tests/test_power_actions_boot.py [power-off|reboot|hibernate]
"""

import argparse
import subprocess

from boot_probe import ROOT, run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c) do { if (!(c)) { bad++; printf("POWER: FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static const char *get(const char *file) {
    static char buf[4096];
    int fd = open(file, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (fd >= 0) close(fd);
    buf[n < 0 ? 0 : n] = 0;
    return buf;
}
/* What logind's inhibitor_create_fifo() does. */
static void fifo(void) {
    char c = 0;
    CHECK(!unshare(CLONE_NEWNS));
    CHECK(!mount("tmpfs", "/run", "tmpfs", 0, 0));
    CHECK(!mkfifo("/run/1.ref", 0600));
    int r = open("/run/1.ref", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int w = open("/run/1.ref", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(r >= 0 && w >= 0);
    if (r < 0 || w < 0) return;
    struct pollfd p = {r, 0, 0};
    CHECK(poll(&p, 1, 0) == 0);
    CHECK(write(w, "x", 1) == 1 && read(r, &c, 1) == 1 && c == 'x');
    close(w);
    CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLHUP));
    close(r);
}
/* What systemd-shutdown's broadcast_signal() does. */
static void children(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    CHECK(!sigprocmask(SIG_BLOCK, &set, 0));
    struct timespec ten = {10, 0};
    double start = now();
    if (!fork()) { usleep(300000); _exit(0); }
    CHECK(sigtimedwait(&set, 0, &ten) == SIGCHLD);
    printf("POWER: exit seen after %.1f s\n", now() - start);
    CHECK(now() - start < 3);
    CHECK(wait(0) > 0);

    enum { N = 8 };
    if (getpid() != 1) return; /* kill(-1) */
    for (int i = 0; i < N; i++)
        if (!fork()) { sigprocmask(SIG_UNBLOCK, &set, 0); for (;;) pause(); }
    usleep(200000);
    start = now();
    CHECK(!kill(-1, SIGSTOP));
    CHECK(!kill(-1, SIGTERM));
    CHECK(!kill(-1, SIGCONT));
    for (int left = N; left && now() - start < 30;) {
        while (left && waitpid(-1, 0, WNOHANG) > 0) left--;
        if (left) sigtimedwait(&set, 0, &ten);
    }
    printf("POWER: %d children gone after %.1f s\n", N, now() - start);
    CHECK(now() - start < 3);
    CHECK(waitpid(-1, 0, WNOHANG) < 0 && errno == ECHILD);
}
/* A process asleep in one of these calls must still die: systemd-userwork waits
 * in accept4() and held up every shutdown for minutes. */
static void killable(void) {
    struct sockaddr_un a = {AF_UNIX, "\0power-test"};
    for (int kind = 0; kind < 3; kind++) {
        pid_t pid = fork();
        if (!pid) {
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, 0);
            unsigned long long v;
            if (kind == 2) {
                int e = eventfd(0, 0);
                if (read(e, &v, 8)) {}
            } else {
                int l = socket(AF_UNIX, SOCK_STREAM, 0);
                bind(l, (void *)&a, sizeof(a));
                listen(l, 5);
                accept4(l, 0, 0, SOCK_CLOEXEC);
            }
            _exit(0);
        }
        int status = 0, sig = kind == 1 ? SIGKILL : SIGTERM, i;
        usleep(200000);
        kill(pid, sig);
        for (i = 0; i < 20 && waitpid(pid, &status, WNOHANG) != pid; i++) usleep(100000);
        CHECK(i < 20 && WIFSIGNALED(status) && WTERMSIG(status) == sig);
    }
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    struct timeval tv = {0, 300000};
    CHECK(!bind(l, (void *)&a, sizeof(a)) && !listen(l, 5));
    CHECK(!setsockopt(l, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    double start = now();
    CHECK(accept(l, 0, 0) < 0 && errno == EAGAIN);
    CHECK(now() - start >= 0.25 && now() - start < 2);
    close(l);
}
/* csd-print-notifications looks for CUPS on localhost: no server must mean an
 * immediate refusal, not a 30 s wait that also stalls the logout. */
static void refused(void) {
    struct sockaddr_in a = {AF_INET, htons(631), {htonl(INADDR_LOOPBACK)}, {0}};
    double start = now();
    int s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(s, (void *)&a, sizeof(a)) < 0 && errno == ECONNREFUSED);
    close(s);
    s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (connect(s, (void *)&a, sizeof(a)) < 0 && errno == EINPROGRESS) {
        struct pollfd p = {s, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof(err);
        CHECK(poll(&p, 1, 5000) == 1);
        CHECK(!getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) && err == ECONNREFUSED);
    } else CHECK(errno == ECONNREFUSED);
    close(s);
    CHECK(now() - start < 1);
}
#define DISK "/dev/nvme1n1p1"
#define PAGES 4096
static void hibernate(void) {
    struct stat st;
    char want[32], magic[10];
    CHECK(!stat(DISK, &st));
    snprintf(want, sizeof(want), "%u:%u\n", major(st.st_rdev), minor(st.st_rdev));
    CHECK(!strcmp(get("/sys/power/resume"), want));
    CHECK(!strcmp(get("/sys/power/resume_offset"), "0\n"));
    CHECK(!strcmp(get("/sys/power/state"), "mem disk\n"));
    CHECK(strstr(get("/sys/power/disk"), "platform") && !access("/sys/power/disk", W_OK));
    CHECK(strstr(get("/proc/meminfo"), "\nActive(anon):"));

    /* zram0 off, so that these pages go to the disk. */
    CHECK(!swapon(DISK, 0));
    CHECK(strstr(get("/proc/swaps"), DISK));
    CHECK(!swapoff("/dev/zram0"));
    unsigned *mem = aligned_alloc(4096, PAGES * 4096);
    for (unsigned i = 0; i < PAGES * 1024; i++) mem[i] = i * 2654435761u;
    CHECK(!madvise(mem, PAGES * 4096, 21 /* MADV_PAGEOUT */));
    printf("POWER: %s", get("/proc/swaps"));
    CHECK(!strcmp(get("/sys/power/state"), "mem disk\n"));
    if (bad) return;

    printf("POWER: HIBERNATING\n");
    int fd = open("/sys/power/state", O_WRONLY);
    CHECK(write(fd, "disk", 4) == 4);
    close(fd);
    printf("POWER: RESUMED\n");
    int wrong = 0;
    for (unsigned i = 0; i < PAGES * 1024; i++) wrong += mem[i] != i * 2654435761u;
    CHECK(!wrong);
    fd = open(DISK, O_RDONLY);
    CHECK(pread(fd, magic, 10, 4086) == 10 && !memcmp(magic, "SWAPSPACE2", 10));
    CHECK(pread(fd, magic, 8, 0) == 8 && !memcmp(magic, "\0\0\0\0\0\0\0", 8));
    close(fd);
    CHECK(!swapoff(DISK));
    CHECK(!swapon(DISK, 0));
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("POWER: START\n");
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    if (HIBERNATE) {
        hibernate();
    } else {
        /* No swap partition here: hibernation must not be offered. */
        CHECK(!strcmp(get("/sys/power/state"), "mem\n"));
        CHECK(!strcmp(get("/sys/power/resume"), "0:0\n"));
        children();
        killable();
        refused();
        fifo();
    }
    /* Kernel messages from other CPUs can land inside a line, so repeat it. */
    for (int i = 0; i < 6; i++) {
        usleep(200000);
        printf(bad ? "POWER: BAD\n" : "POWER: PASS\n");
    }
    reboot(COMMAND);
    return 1;
}
"""


def init(command, hibernate=0):
    return INIT.replace("COMMAND", command).replace("HIBERNATE)", f"{hibernate})")


def simple(action, command, message):
    out = run_probe(f"power-{action}", init(command), "POWER: PASS",
                    qemu_args=["-netdev", "user,id=net,restrict=on", "-device", "rtl8139,netdev=net"])
    if message not in (out / "serial.log").read_text(errors="replace"):
        raise RuntimeError(f"{action}: the kernel never got the request")


def hibernate():
    swap = ROOT / "build/power-hibernate-swap.img"
    swap.parent.mkdir(exist_ok=True)
    swap.unlink(missing_ok=True)
    with swap.open("wb") as f:
        f.truncate(3 << 30)
    subprocess.run(["sfdisk", "-q", swap], check=True, text=True,
                   input="label: gpt\nstart=2048, type=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F\n")
    subprocess.run(["mkswap", "-q", "--offset", str(1 << 20), swap, str((3 << 20) - 2048)],
                   check=True)
    argv = []
    out = run_probe("power-hibernate", init("RB_POWER_OFF", 1), "POWER: HIBERNATING",
                    timeout=180, started=lambda process, _: argv.extend(process.args),
                    qemu_args=["-drive", f"file={swap},format=raw,if=none,id=swap",
                               "-device", "nvme,serial=swap,drive=swap"])
    first = (out / "serial.log").read_text(errors="replace")
    if "POWER: BAD" in first or "POWER: RESUMED" in first:
        raise RuntimeError(f"the guest did not hibernate; see {out}/serial.log")

    print("Hibernated. Starting the same guest again.")
    serial = out / "serial-resume.log"
    argv[argv.index("-serial") + 1] = f"file:{serial}"
    subprocess.run(argv, check=True, timeout=180)
    log = serial.read_text(errors="replace")
    if "POWER: RESUMED" not in log or "POWER: PASS" not in log:
        raise RuntimeError(f"resume failed; see {serial}")
    swap.unlink()


TESTS = {
    "power-off": lambda: simple("off", "RB_POWER_OFF", "System power-off requested"),
    "reboot": lambda: simple("reboot", "RB_AUTOBOOT", "System reboot requested"),
    "hibernate": hibernate,
}

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", nargs="?", choices=TESTS)
    chosen = parser.parse_args().action
    for action in [chosen] if chosen else TESTS:
        TESTS[action]()
        print(f"PASS {action}")
