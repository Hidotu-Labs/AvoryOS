#!/usr/bin/env python3
"""A shared fd table that grows must be seen by every thread using it.

Threads kept private copies of the table's array pointers. When one thread
opened enough files to grow the shared table past 256, the others kept the old
256-entry arrays but checked bounds against the new size. Reading
/proc/<pid>/fd then took file offsets for vnode pointers and the kernel
crashed, which looked like a frozen screen in games under a real GPU driver.

One thread opens the files while the main thread sleeps in a system call; the
main thread, a second thread and another process then use them.

--host only compiles the program and runs it on this machine.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

INIT = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FILES 1500
#define ROUNDS 20
static int fds[FILES], ready[2], go[2];
static char tag;

static int fail(const char *what, int at) {
    printf("FD_GROWTH: %s failed at %d errno=%d\n", what, at, errno);
    return 1;
}
/* Offsets are what a stale array reader would take for pointers. */
static void *opener(void *arg) {
    (void)arg;
    for (int i = 0; i < FILES; i++) {
        fds[i] = open("/tmp/fd-growth", O_RDONLY);
        if (fds[i] < 0 || lseek(fds[i], 0x1000 + i, SEEK_SET) != 0x1000 + i) {
            fail("open", i);
            fds[i] = -1;
            break;
        }
    }
    write(ready[1], "r", 1);
    read(go[0], &tag, 1);
    return NULL;
}
static int check_table(void) {
    for (int i = 0; i < FILES; i++) {
        struct stat st;
        if (fds[i] < 0 || fstat(fds[i], &st)) return fail("fstat", i);
        if (lseek(fds[i], 0, SEEK_CUR) != 0x1000 + i) return fail("offset", i);
    }
    return 0;
}
static int check_proc(int pid) {
    char dir[64], path[384], link[256];
    int seen = 0;
    snprintf(dir, sizeof dir, "/proc/%d/fd", pid);
    DIR *d = opendir(dir);
    if (!d) return fail("opendir", pid);
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        ssize_t n = readlink(path, link, sizeof link - 1);
        if (n <= 0) continue;
        link[n] = 0;
        if (strstr(link, "fd-growth")) seen++;
    }
    closedir(d);
    return seen >= FILES ? 0 : fail("proc count", seen);
}
static void *checker(void *arg) {
    (void)arg;
    return (void *)(long)(check_table() || check_proc(getpid()));
}
static int one_round(void) {
    pthread_t a, b;
    void *bad;
    int status, failed;
    if (pipe(ready) || pipe(go)) return fail("pipe", 0);
    pthread_create(&a, NULL, opener, NULL);
    read(ready[0], &tag, 1); /* asleep in here while the table grows */
    failed = check_table() || check_proc(getpid());
    pthread_create(&b, NULL, checker, NULL);
    pthread_join(b, &bad);
    failed |= bad != NULL;
    int parent = getpid();
    pid_t pid = fork();
    if (!pid) _exit(check_table() || check_proc(parent));
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) failed = 1;
    write(go[1], "g", 1);
    pthread_join(a, NULL);
    return failed;
}
int main(void) {
    int failed = 0;
    struct rlimit r = {4096, 4096};
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) mount("proc", "/proc", "proc", 0, NULL);
    setrlimit(RLIMIT_NOFILE, &r);
    int f = open("/tmp/fd-growth", O_CREAT | O_RDWR, 0600);
    if (f < 0 || ftruncate(f, 65536)) failed = fail("create", 0);
    close(f);
    /* A new process each round: the table never shrinks again. */
    for (int i = 0; i < ROUNDS && !failed; i++) {
        int status;
        pid_t pid = fork();
        if (!pid) _exit(one_round());
        if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
            failed = fail("round", i);
    }
    printf("FD_GROWTH: %s\n", failed ? "FAIL" : "PASS");
    unlink("/tmp/fd-growth");
    if (getpid() == 1) { sync(); reboot(RB_POWER_OFF); }
    return failed;
}
"""

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-Wall', '-Wno-unused-result', '-pthread', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)]).returncode)
    from boot_probe import run_probe
    run_probe('fd-growth-boot', INIT, 'FD_GROWTH: PASS', timeout=120,
              kernel_cmdline='init=/bin/probe-init kpi_amdgpu=0')
    print('PASS')
