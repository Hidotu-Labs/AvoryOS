"""Unmounting a tmpfs in the initial namespace: busy, lazy and new mount API."""

from boot_probe import run_probe


INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <unistd.h>

static int failed;
#define CHECK(x) do { if (!(x)) { failed = 1; \
    printf("TMPFS_UMOUNT: FAIL line %d: %s errno=%d\n", __LINE__, #x, errno); } } while (0)

static int mounted(const char *path) {
    char line[1024], want[256];
    int n = 0;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    snprintf(want, sizeof want, " %s ", path);
    while (f && fgets(line, sizeof line, f)) n += strstr(line, want) != NULL;
    if (f) fclose(f);
    return n;
}

static int put(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_RDWR, 0644);
    if (fd < 0) return -1;
    if (write(fd, text, strlen(text)) < 0) { close(fd); return -1; }
    return fd;
}

static int api_mount(const char *path, unsigned flags) {
    int fs = syscall(SYS_fsopen, "tmpfs", 1);
    if (syscall(SYS_fsconfig, fs, 1, "mode", "0700", 0) ||
        syscall(SYS_fsconfig, fs, 6, NULL, NULL, 0)) return -1;
    int m = syscall(SYS_fsmount, fs, 1, 0);
    int r = syscall(SYS_move_mount, m, "", AT_FDCWD, path, 4 | flags);
    int e = errno;
    close(m); close(fs);
    errno = e;
    return r;
}

int main(void) {
    char b[16] = {0};
    struct stat st;

    /* The covered directory comes back, contents do not leak through. */
    CHECK(close(put("/mnt/below", "disk")) == 0);
    CHECK(mount("t", "/mnt", "tmpfs", 0, NULL) == 0);
    CHECK(stat("/mnt/below", &st) != 0);
    mkdir("/mnt/a", 0755); mkdir("/mnt/a/b", 0755);
    CHECK(close(put("/mnt/a/b/f", "x")) == 0);
    CHECK(symlink("a/b/f", "/mnt/l") == 0);
    CHECK(stat("/mnt/l", &st) == 0);
    CHECK(umount("/mnt") == 0);
    CHECK(mounted("/mnt") == 0);
    CHECK(stat("/mnt/below", &st) == 0 && stat("/mnt/a", &st) != 0);
    CHECK(umount("/mnt") != 0 && errno == EINVAL);

    /* An open file or a working directory keeps it busy. */
    CHECK(mount("t", "/mnt", "tmpfs", 0, NULL) == 0);
    mkdir("/mnt/d", 0755);
    int fd = put("/mnt/d/open", "hello");
    CHECK(fd >= 0);
    CHECK(umount("/mnt") != 0 && errno == EBUSY);
    char *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);

    /* A lazy unmount leaves the open file usable until its last user. */
    CHECK(umount2("/mnt", MNT_DETACH) == 0);
    CHECK(mounted("/mnt") == 0 && stat("/mnt/d", &st) != 0);
    CHECK(pread(fd, b, 5, 0) == 5 && !strcmp(b, "hello"));
    CHECK(pwrite(fd, "HELLO", 5, 8192) == 5);
    CHECK(!memcmp(map, "hello", 5));
    close(fd);
    CHECK(!memcmp(map, "hello", 5));
    munmap(map, 4096);

    CHECK(mount("t", "/mnt", "tmpfs", 0, NULL) == 0);
    mkdir("/mnt/d", 0755);
    CHECK(chdir("/mnt/d") == 0);
    CHECK(umount("/mnt") != 0 && errno == EBUSY);
    CHECK(chdir("/") == 0);
    CHECK(umount("/mnt") == 0);

    /* A second tmpfs on top comes off first. */
    CHECK(mount("t", "/mnt", "tmpfs", 0, NULL) == 0);
    CHECK(close(put("/mnt/first", "1")) == 0);
    CHECK(mount("t", "/mnt", "tmpfs", 0, NULL) == 0);
    CHECK(stat("/mnt/first", &st) != 0);
    CHECK(umount("/mnt") == 0);
    CHECK(stat("/mnt/first", &st) == 0);
    CHECK(umount("/mnt") == 0);

    /* The way systemd replaces a service's credentials. */
    CHECK(api_mount("/mnt", 0) == 0);
    CHECK(close(put("/mnt/old", "o")) == 0);
    CHECK(api_mount("/mnt", 0x200) != 0 && errno == EINVAL);
    CHECK(umount2("/mnt", MNT_DETACH | UMOUNT_NOFOLLOW) == 0);
    CHECK(api_mount("/mnt", 0) == 0);
    CHECK(stat("/mnt/old", &st) != 0);
    CHECK(umount2("/mnt", MNT_DETACH | UMOUNT_NOFOLLOW) == 0);
    CHECK(mounted("/mnt") == 0 && stat("/mnt/below", &st) == 0);

    /* The memory comes back: 200 rounds of 8 MiB do not fit in 1 GiB. */
    static char block[1 << 20];
    memset(block, 'm', sizeof block);
    for (int i = 0; i < 200 && !failed; i++) {
        CHECK(mount("t", "/mnt", "tmpfs", 0, NULL) == 0);
        mkdir("/mnt/d", 0755);
        fd = open("/mnt/d/big", O_CREAT | O_RDWR, 0644);
        for (int k = 0; k < 8; k++) CHECK(write(fd, block, sizeof block) == sizeof block);
        if (i & 1) { CHECK(umount2("/mnt", MNT_DETACH) == 0); close(fd); }
        else { close(fd); CHECK(umount("/mnt") == 0); }
    }
    puts(failed ? "TMPFS_UMOUNT: FAILED" : "TMPFS_UMOUNT: PASS");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


if __name__ == '__main__':
    run_probe('tmpfs-umount', INIT, 'TMPFS_UMOUNT: PASS',
              setup=lambda root: (root / 'mnt').mkdir())
