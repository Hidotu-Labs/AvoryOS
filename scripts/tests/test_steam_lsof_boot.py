#!/usr/bin/env python3
"""Steam startup error 0x3008: can lsof name the owner of a local connection?

Steam's window is drawn by steamwebhelper, which talks to `steam` over a local
websocket. For every connection Steam runs
    lsof -P -F upnR -i TCP@127.0.0.1:<port>
and accepts it only when lsof names a process of the same user whose parents
lead back to the steamwebhelper that Steam started. Each refusal adds one to the
number in the error, and the page tries 8 times: 0x3008.

This repeats that check with the real lsof and bwrap of this machine, as an
ordinary user, for clients that are started in different ways.

--host only compiles the program and runs it on this machine.
"""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---- the steamwebhelper side ---- */
static int port;
static void *client(void *arg) {
    (void)arg;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (connect(c, (void *)&a, sizeof a) && errno != EINPROGRESS) perror("connect");
    struct pollfd p = {c, POLLIN, 0};
    poll(&p, 1, 60000); /* the server closes when it has its answer */
    return NULL;
}
static void *worker(void *arg) {
    char **argv = arg;
    if (!fork()) { /* like Chromium, which starts its processes from a thread */
        if (!strcmp(argv[2], "leaves")) usleep(500000); /* outlive the thread */
        execl(argv[0], argv[0], "client", "plain", argv[3], NULL);
        _exit(1);
    }
    if (strcmp(argv[2], "leaves")) pause();
    return NULL;
}
static int client_main(char **argv) {
    alarm(20); /* never outlive the test */
    const char *how = argv[2];
    port = atoi(argv[3]);
    if (!strcmp(how, "worker") || !strcmp(how, "leaves")) {
        pthread_t t;
        pthread_create(&t, NULL, worker, argv);
        pthread_join(t, NULL);
        pause();
    }
    if (!strcmp(how, "exec")) { /* a process that hid itself starts a program */
        prctl(PR_SET_DUMPABLE, 0);
        execl(argv[0], argv[0], "client", "plain", argv[3], NULL);
        return 1;
    }
    if (!strcmp(how, "fork")) { /* a helper forked by another helper */
        pid_t p = fork();
        if (p) { waitpid(p, NULL, 0); return 0; }
    }
    if (strcmp(how, "plain")) {
        pthread_t t;
        pthread_create(&t, NULL, client, NULL);
        pthread_join(t, NULL);
    } else client(NULL);
    return 0;
}

/* ---- the steam side ---- */
/* Steam lists /proc and knows only the processes it finds there: a parent that
 * is really a thread id is not among them, although /proc/<tid> opens. */
static int listed(int pid) {
    DIR *d = opendir("/proc");
    int found = 0;
    for (struct dirent *e; d && !found && (e = readdir(d));) found = atoi(e->d_name) == pid;
    if (d) closedir(d);
    return found;
}
static int parent_of(int pid) {
    char path[64], line[512];
    int ppid = 0;
    if (!listed(pid)) return printf("STEAM_LSOF:   parent %d is not a process\n", pid), 0;
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    if (fgets(line, sizeof line, f)) {
        char *end = strrchr(line, ')');
        if (end) sscanf(end + 1, " %*c %d", &ppid);
    }
    fclose(f);
    return ppid;
}
static int check(int peer, int helper) {
    char cmd[128], line[256];
    int pid = 0, uid = -1, owner = 0, lines = 0;
    snprintf(cmd, sizeof cmd, "lsof -P -F upnR -i TCP@127.0.0.1:%d 2>&1", peer);
    FILE *f = popen(cmd, "r");
    if (!f) return printf("STEAM_LSOF:   popen: %s\n", strerror(errno)), 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        printf("STEAM_LSOF:   lsof: %s\n", line);
        lines++;
        if (*line == 'p') pid = atoi(line + 1);
        if (*line == 'u') uid = atoi(line + 1);
        if (*line == 'n') {
            char *arrow = strstr(line, "->"), *colon = NULL;
            if (arrow) { *arrow = 0; colon = strrchr(line, ':'); }
            if (colon && atoi(colon + 1) == peer && uid == (int)getuid()) owner = pid;
        }
    }
    int status = pclose(f);
    if (!lines) printf("STEAM_LSOF:   lsof printed nothing, status %#x\n", status);
    for (int p = owner, i = 0; p > 1 && i < 32; p = parent_of(p), i++)
        if (p == helper) return 1;
    if (owner) printf("STEAM_LSOF:   pid %d is not below %d\n", owner, helper);
    return 0;
}
static int one(const char *how, int boxed) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    int l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bind(l, (void *)&a, sizeof a);
    listen(l, 8);
    getsockname(l, (void *)&a, &len);
    char number[16], self[256] = {0};
    snprintf(number, sizeof number, "%d", ntohs(a.sin_port));
    if (access(strcpy(self, "/bin/probe-init"), X_OK) &&
        readlink("/proc/self/exe", self, sizeof self - 1) < 0) return 0;
    pid_t helper = fork();
    if (!helper) {
        if (boxed)
            execlp("bwrap", "bwrap", "--dev-bind", "/", "/", self, "client", how, number, NULL);
        else
            execl(self, self, "client", how, number, NULL);
        perror("exec");
        _exit(1);
    }
    struct pollfd p = {l, POLLIN, 0};
    int ok = 0;
    double took = 0;
    if (poll(&p, 1, 15000) == 1) {
        len = sizeof a;
        int s = accept4(l, (void *)&a, &len, SOCK_CLOEXEC);
        double start = now();
        ok = check(ntohs(a.sin_port), helper);
        took = now() - start;
        close(s);
    } else printf("STEAM_LSOF:   no connection arrived\n");
    close(l);
    kill(helper, SIGKILL);
    waitpid(helper, NULL, 0);
    printf("STEAM_LSOF: %-5s %-6s %s (%.0f ms)\n", how, boxed ? "bwrap" : "direct",
           ok ? "accepted" : "REJECTED", took * 1000);
    return ok;
}
static int steam(void) {
    static const char *how[] = {"plain", "thread", "fork", "exec", "worker", "leaves"};
    int bad = 0;
    for (int boxed = 0; boxed < 2; boxed++)
        for (int i = 0; i < 6; i++) bad += !one(how[i], boxed);
    printf("STEAM_LSOF: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}
int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "client")) return client_main(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() != 1) return steam() != 0;
    mount("proc", "/proc", "proc", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    chmod("/tmp", 01777);
    setenv("PATH", "/usr/bin:/bin", 1);
    setenv("HOME", "/tmp", 1);
    struct ifreq r = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    ioctl(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), SIOCSIFFLAGS, &r);
    sleep(5); /* the network starts in the background */
    pid_t p = fork();
    if (!p) {
        if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000))
            perror("setuid");
        _exit(steam() != 0);
    }
    waitpid(p, NULL, 0);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
"""


def add_tools(root):
    """Copy lsof, bwrap and sh with their libraries into the test disk."""
    for tool, name in (('lsof', 'usr/bin/lsof'), ('bwrap', 'usr/bin/bwrap'),
                       ('bash', 'bin/sh')):
        exe = shutil.which(tool)
        if not exe:
            raise RuntimeError(f'{tool} is needed on this machine')
        shutil.copy2(exe, root / name)
        libs = subprocess.run(['ldd', exe], check=True, capture_output=True, text=True).stdout
        for lib in re.findall(r'(/\S+) \(0x', libs):
            target = root / lib.lstrip('/')
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(Path(lib).resolve(), target)
            shutil.copy2(Path(lib).resolve(), root / 'usr/lib' / Path(lib).name)
    (root / 'lib64').mkdir(exist_ok=True)
    shutil.copy2(Path('/lib64/ld-linux-x86-64.so.2').resolve(),
                 root / 'lib64/ld-linux-x86-64.so.2')
    (root / 'etc/hosts').write_text('127.0.0.1 localhost\n')
    (root / 'etc/passwd').write_text('root:x:0:0::/root:/bin/sh\navory:x:1000:1000::/tmp:/bin/sh\n')
    (root / 'etc/group').write_text('root:x:0:\navory:x:1000:\n')
    (root / 'etc/nsswitch.conf').write_text(
        'passwd: files\ngroup: files\nhosts: files\nservices: files\n')


if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-Wall', '-pthread', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    from boot_probe import run_probe
    run_probe('steam-lsof-boot', INIT, 'STEAM_LSOF: PASS', setup=add_tools, timeout=150,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0',
              # The network workers start only when there is a network card.
              qemu_args=('-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0'))
    print('PASS')
