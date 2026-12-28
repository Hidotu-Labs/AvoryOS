#!/usr/bin/env python3
"""Private mount namespaces share file nodes and pages with everyone else.

A name looked up in one namespace is cached, so renames, deletions and mounts
made in another must not leave a stale entry; a shared mapping made in a private
namespace must reach the file; and programs in private namespaces must not each
hold their own copy of a library.
"""
import subprocess

from boot_probe import run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) do { if (!(x)) { failed = 1; \
    printf("NAMESPACE_CACHE: FAIL line %d: %s errno=%d\n", __LINE__, #x, errno); fflush(stdout); } } while (0)

static void put(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    close(fd);
}
static int is(const char *path, const char *text) {
    char b[64] = {0};
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    return n == (ssize_t)strlen(text) && !memcmp(b, text, n);
}
static int gone(const char *path) { struct stat s; return stat(path, &s) != 0 && errno == ENOENT; }

static int go[2], back[2];
static void step(void) { char c = 'x'; CHECK(write(go[1], &c, 1) == 1 && read(back[0], &c, 1) == 1); }
static void done(void) { char c = 'x'; CHECK(write(back[1], &c, 1) == 1); }
static void wait_step(void) { char c; if (read(go[0], &c, 1) != 1) _exit(1); }
static void own_ns(void) {
    CHECK(unshare(CLONE_NEWNS) == 0);
    CHECK(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0);
}
static void reap(pid_t pid) {
    int st = -1;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}
static long free_mb(void) { struct sysinfo i; sysinfo(&i); return (long)(i.freeram * i.mem_unit >> 20); }

static void child(void) {
    own_ns();
    CHECK(is("/data/a", "one") && gone("/data/late") && is("/data/kept/in", "disk"));
    CHECK(is("/data/kept2/in", "disk2"));
    done();
    wait_step();                       /* the parent changed all of them */
    CHECK(is("/data/a", "two") && is("/data/late", "late") && gone("/data/b"));
    CHECK(is("/data/kept2/in", "disk2"));  /* its new mount is not ours */
    CHECK(mount("t", "/data/kept", "tmpfs", 0, NULL) == 0);
    put("/data/kept/mine", "mine");
    CHECK(gone("/data/kept/in"));
    CHECK(unlink("/data/late") == 0 && gone("/data/late"));
    put("/data/child", "child");
    char *m;
    int fd = open("/data/shared", O_RDWR);
    m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED);
    memcpy(m, "mapped", 6); memcpy(m + 4096, "second", 6);
    CHECK(msync(m, 4096, MS_SYNC) == 0);
    munmap(m, 8192); close(fd);
    done();
    wait_step();
    CHECK(is("/data/kept/mine", "mine"));
    CHECK(umount("/data/kept") == 0);
    CHECK(is("/data/kept/in", "disk"));
    fflush(stdout);
    _exit(failed);
}

/* Lookups of a name in one namespace race with its creation and removal in
 * another. Once they stop, both must agree with the disk. */
static void races(void) {
    for (int round = 0; round < 300 && !failed; round++) {
        char path[64];
        int start[2], stop[2];
        snprintf(path, sizeof path, "/data/race%d", round % 7);
        CHECK(pipe(start) == 0 && pipe(stop) == 0);
        pid_t pid[3];
        for (int i = 0; i < 3; i++) {
            if ((pid[i] = fork()) == 0) {
                char c;
                struct stat s;
                if (i) own_ns();
                close(start[1]); close(stop[1]);
                fcntl(stop[0], F_SETFL, O_NONBLOCK);
                CHECK(read(start[0], &c, 1) == 1);
                while (read(stop[0], &c, 1) < 0) for (int k = 0; k < 20; k++) stat(path, &s);
                CHECK((round & 1) ? is(path, "x") : gone(path));
                fflush(stdout);
                _exit(failed);
            }
        }
        close(stop[0]);
        CHECK(write(start[1], "xxx", 3) == 3);
        for (int k = 0; k < 6; k++) { put(path, "x"); unlink(path); }
        if (round & 1) put(path, "x");
        close(stop[1]);
        for (int i = 0; i < 3; i++) reap(pid[i]);
        close(start[0]); close(start[1]);
        unlink(path);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    puts("NAMESPACE_CACHE: START");
    mount("proc", "/proc", "proc", 0, NULL);
    put("/data/a", "one"); put("/data/b", "two");
    mkdir("/data/kept", 0755); mkdir("/data/kept2", 0755);
    put("/data/kept/in", "disk"); put("/data/kept2/in", "disk2");
    static char zero[8192];
    int fd = open("/data/shared", O_CREAT | O_RDWR, 0644);
    CHECK(write(fd, zero, sizeof zero) == sizeof zero);
    close(fd);
    CHECK(pipe(go) == 0 && pipe(back) == 0);

    pid_t pid = fork();
    if (!pid) child();
    char c;
    CHECK(read(back[0], &c, 1) == 1);
    CHECK(rename("/data/b", "/data/a") == 0);
    put("/data/late", "late");
    CHECK(mount("t", "/data/kept2", "tmpfs", 0, NULL) == 0);
    CHECK(gone("/data/kept2/in"));
    step();
    CHECK(gone("/data/late") && is("/data/child", "child"));
    CHECK(is("/data/kept/in", "disk") && gone("/data/kept/mine"));
    fd = open("/data/shared", O_RDONLY);
    char b[6];
    CHECK(pread(fd, b, 6, 0) == 6 && !memcmp(b, "mapped", 6));
    CHECK(pread(fd, b, 6, 4096) == 6 && !memcmp(b, "second", 6));
    close(fd);
    CHECK(write(go[1], "x", 1) == 1);
    reap(pid);
    CHECK(umount("/data/kept2") == 0 && is("/data/kept2/in", "disk2"));
    puts("NAMESPACE_CACHE: names ok, races next");
    races();

    /* Eight namespaces map one 48 MiB file: one copy, not eight. */
    static char block[1 << 20];
    memset(block, 7, sizeof block);
    fd = open("/data/lib", O_CREAT | O_RDWR, 0644);
    for (int i = 0; i < 48; i++) CHECK(write(fd, block, sizeof block) == sizeof block);
    fsync(fd); close(fd);
    long before = free_mb();
    int hold[2], ready[2];
    CHECK(pipe(hold) == 0 && pipe(ready) == 0);
    pid_t kids[8];
    for (int i = 0; i < 8; i++) if ((kids[i] = fork()) == 0) {
        close(hold[1]);
        own_ns();
        int f = open("/data/lib", O_RDONLY);
        volatile char *m = mmap(NULL, 48 << 20, PROT_READ, MAP_PRIVATE, f, 0);
        CHECK(m != MAP_FAILED);
        for (long o = 0; o < 48L << 20; o += 4096) if (m[o] != 7) { CHECK(!"contents"); break; }
        CHECK(write(ready[1], "x", 1) == 1);
        char x; if (read(hold[0], &x, 1)) {}
        fflush(stdout);
        _exit(failed);
    }
    for (int i = 0; i < 8; i++) CHECK(read(ready[0], &c, 1) == 1);
    long used = before - free_mb();
    printf("NAMESPACE_CACHE: 8 namespaces x 48 MiB used %ld MiB\n", used);
    CHECK(used < 96);
    close(hold[1]);
    for (int i = 0; i < 8; i++) reap(kids[i]);
    sync();
    puts(failed ? "NAMESPACE_CACHE: FAILED" : "NAMESPACE_CACHE: PASS");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""

def format_disk(disk, out):
    # The host's default features would make the kernel mount it read-only.
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "1024", "-I", "128", "-O",
                    "none,filetype,sparse_super,extent,has_journal,dir_index",
                    "-d", out / "root", disk], check=True, stderr=subprocess.DEVNULL)


if __name__ == "__main__":
    out = run_probe("namespace-cache", INIT, "NAMESPACE_CACHE: PASS", filesystem="ext4",
                    setup=lambda root: (root / "data").mkdir(), disk_mib=256, timeout=60,
                    prepare_disk=format_disk)
    disk = str(out / "root.img")
    data = subprocess.run(["debugfs", "-R", "cat /data/shared", disk], capture_output=True).stdout
    if data[:6] != b"mapped" or data[4096:4102] != b"second":
        raise SystemExit("FAIL: the mapped writes are not on the disk")
    fsck = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True)
    print(f"e2fsck rc={fsck.returncode}")
    if fsck.returncode:
        raise SystemExit("FAIL: " + fsck.stdout[-400:])
