"""Exercise overlayfs mounts: merged lookup/readdir, copy-up on write,
whiteouts on delete, rename, and read-only mounts."""

import subprocess
from pathlib import Path

from boot_probe import ROOT, run_probe


INIT = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "OVL check failed at line %d: %s (errno %d)\n", \
                __LINE__, #condition, errno); \
        goto poweroff; \
    } \
} while (0)

static int read_all(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t got = pread(fd, buf, size - 1, 0);
    if (got < 0) { close(fd); return -1; }
    buf[got] = '\0';
    close(fd);
    return (int)got;
}

static int write_at(const char *path, const char *data, size_t len, off_t off) {
    int fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    ssize_t put = pwrite(fd, data, len, off);
    int saved = errno;
    close(fd);
    errno = saved;
    return put == (ssize_t)len ? 0 : -1;
}

static int dir_has(const char *path, const char *name) {
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int found = 0;
    while ((de = readdir(d)) != NULL)
        if (strcmp(de->d_name, name) == 0) found = 1;
    closedir(d);
    return found;
}

static int dir_has_whiteout(const char *path) {
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int found = 0;
    while ((de = readdir(d)) != NULL)
        if (strncmp(de->d_name, ".wh.", 4) == 0) found = 1;
    closedir(d);
    return found;
}

int main(void) {
    char buf[256];
    struct stat st;
    struct statfs sf;

    /* --- ext2 upper/work, ext2 lower ---------------------------------- */
    REQUIRE(mount("overlay", "/mnt", "overlay", 0,
                  "lowerdir=/lower,upperdir=/upper,workdir=/work") == 0);

    /* Merged reads and directory listing. */
    REQUIRE(read_all("/mnt/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "lower-data\n") == 0);
    REQUIRE(read_all("/mnt/sub/nested.txt", buf, sizeof(buf)) == 7);
    REQUIRE(strcmp(buf, "nested\n") == 0);
    REQUIRE(dir_has("/mnt", "file.txt") == 1);
    REQUIRE(dir_has("/mnt", "sub") == 1);
    REQUIRE(dir_has("/mnt/sub", "nested.txt") == 1);
    REQUIRE(dir_has("/mnt/sub", "deep.txt") == 1);
    REQUIRE(dir_has("/mnt", ".wh.file.txt") == 0);
    REQUIRE(dir_has("/mnt", "onlyupper.txt") == 0);
    REQUIRE(statfs("/mnt", &sf) == 0);
    REQUIRE((unsigned int)sf.f_type == 0x794c7630u);

    /* Copy-up on write: overlay sees new data, lower is untouched,
     * the upper layer gains the file. */
    REQUIRE(write_at("/mnt/file.txt", "X", 1, 0) == 0);
    REQUIRE(read_all("/mnt/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "Xower-data\n") == 0);
    REQUIRE(read_all("/lower/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "lower-data\n") == 0);
    REQUIRE(read_all("/upper/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "Xower-data\n") == 0);

    /* Create goes to the upper layer only. */
    int fd = open("/mnt/new.txt", O_CREAT | O_EXCL | O_RDWR, 0640);
    REQUIRE(fd >= 0);
    REQUIRE(pwrite(fd, "fresh\n", 6, 0) == 6);
    REQUIRE(fchmod(fd, 0600) == 0);
    REQUIRE(close(fd) == 0);
    REQUIRE(read_all("/upper/new.txt", buf, sizeof(buf)) == 6);
    REQUIRE(access("/lower/new.txt", F_OK) == -1 && errno == ENOENT);
    REQUIRE(stat("/mnt/new.txt", &st) == 0 && (st.st_mode & 0777) == 0600);

    /* Truncate of a lower-only file copies up first. */
    fd = open("/mnt/sub/deep.txt", O_RDWR);
    REQUIRE(fd >= 0);
    REQUIRE(ftruncate(fd, 3) == 0);
    REQUIRE(fstat(fd, &st) == 0 && st.st_size == 3);
    REQUIRE(close(fd) == 0);
    REQUIRE(read_all("/mnt/sub/deep.txt", buf, sizeof(buf)) == 3);
    REQUIRE(strcmp(buf, "dee") == 0);
    REQUIRE(read_all("/lower/sub/deep.txt", buf, sizeof(buf)) > 3);
    REQUIRE(access("/upper/sub/deep.txt", F_OK) == 0);

    /* Unlink of a lower-only file leaves a whiteout in the upper layer;
     * the lower file itself is untouched and the merged view hides it. */
    REQUIRE(unlink("/mnt/sub/nested.txt") == 0);
    REQUIRE(access("/mnt/sub/nested.txt", F_OK) == -1 && errno == ENOENT);
    REQUIRE(read_all("/lower/sub/nested.txt", buf, sizeof(buf)) == 7);
    REQUIRE(access("/upper/sub/.wh.nested.txt", F_OK) == 0);
    REQUIRE(dir_has("/mnt/sub", "nested.txt") == 0);
    REQUIRE(dir_has("/mnt/sub", "deep.txt") == 1);
    REQUIRE(dir_has_whiteout("/mnt/sub") == 0);
    REQUIRE(dir_has_whiteout("/upper/sub") == 1);

    /* Non-empty directories cannot be removed. */
    REQUIRE(rmdir("/mnt/sub") == -1 && errno == ENOTEMPTY);

    /* Symlinks are created in the upper layer. */
    REQUIRE(symlink("/lower/file.txt", "/mnt/link1") == 0);
    REQUIRE(readlink("/mnt/link1", buf, sizeof(buf) - 1) > 0);
    REQUIRE(strcmp(buf, "/lower/file.txt") == 0);
    REQUIRE(lstat("/upper/link1", &st) == 0 && S_ISLNK(st.st_mode));

    /* Same-directory rename, including a lower-backed source. */
    REQUIRE(rename("/mnt/new.txt", "/mnt/renamed.txt") == 0);
    REQUIRE(access("/mnt/new.txt", F_OK) == -1);
    REQUIRE(read_all("/mnt/renamed.txt", buf, sizeof(buf)) == 6);
    REQUIRE(rename("/mnt/file.txt", "/mnt/moved.txt") == 0);
    REQUIRE(access("/mnt/file.txt", F_OK) == -1 && errno == ENOENT);
    REQUIRE(read_all("/mnt/moved.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "Xower-data\n") == 0);
    REQUIRE(read_all("/lower/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "lower-data\n") == 0);

    /* Cross-directory rename out of a lower-only directory. */
    REQUIRE(mkdir("/mnt/newdir", 0755) == 0);
    REQUIRE(rename("/mnt/sub/deep.txt", "/mnt/newdir/deep-moved.txt") == 0);
    REQUIRE(access("/mnt/sub/deep.txt", F_OK) == -1);
    REQUIRE(read_all("/mnt/newdir/deep-moved.txt", buf, sizeof(buf)) == 3);
    REQUIRE(strcmp(buf, "dee") == 0);
    REQUIRE(read_all("/lower/sub/deep.txt", buf, sizeof(buf)) > 3);

    /* rmdir of a lower-only empty directory whiteouts it. */
    REQUIRE(rmdir("/mnt/emptylower") == 0);
    REQUIRE(access("/mnt/emptylower", F_OK) == -1 && errno == ENOENT);
    REQUIRE(stat("/lower/emptylower", &st) == 0 && S_ISDIR(st.st_mode));
    REQUIRE(access("/upper/.wh.emptylower", F_OK) == 0);

    REQUIRE(umount("/mnt") == 0);

    /* --- read-only mount ---------------------------------------------- */
    REQUIRE(mount("overlay", "/mnt", "overlay", MS_RDONLY,
                  "lowerdir=/lower,upperdir=/upper,workdir=/work") == 0);
    /* The whiteout from the read-write session persists. */
    REQUIRE(access("/mnt/sub/nested.txt", F_OK) == -1 && errno == ENOENT);
    REQUIRE(read_all("/mnt/renamed.txt", buf, sizeof(buf)) == 6);
    REQUIRE(strcmp(buf, "fresh\n") == 0);
    fd = open("/mnt/created-ro.txt", O_CREAT | O_RDWR, 0644);
    REQUIRE(fd == -1 && errno == EROFS);
    fd = open("/mnt/renamed.txt", O_RDWR);
    if (fd >= 0) {
        /* The open may succeed and fail at write time instead. */
        REQUIRE(pwrite(fd, "q", 1, 0) == -1 && errno == EROFS);
        close(fd);
    } else {
        REQUIRE(errno == EROFS);
    }
    REQUIRE(read_all("/mnt/renamed.txt", buf, sizeof(buf)) == 6);
    REQUIRE(strcmp(buf, "fresh\n") == 0);
    REQUIRE(umount("/mnt") == 0);

    /* --- tmpfs upper layer -------------------------------------------- */
    REQUIRE(mount("tmpfs", "/shm", "tmpfs", 0, NULL) == 0);
    REQUIRE(mkdir("/shm/u", 0755) == 0);
    REQUIRE(mkdir("/shm/w", 0755) == 0);
    REQUIRE(mount("overlay", "/mnt", "overlay", 0,
                  "lowerdir=/lower,upperdir=/shm/u,workdir=/shm/w") == 0);
    REQUIRE(read_all("/mnt/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "lower-data\n") == 0);
    REQUIRE(write_at("/mnt/file.txt", "Y", 1, 0) == 0);
    REQUIRE(read_all("/mnt/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "Yower-data\n") == 0);
    REQUIRE(read_all("/shm/u/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(unlink("/mnt/sub/nested.txt") == 0);
    REQUIRE(access("/mnt/sub/nested.txt", F_OK) == -1);
    REQUIRE(access("/shm/u/sub/.wh.nested.txt", F_OK) == 0);
    REQUIRE(umount("/mnt") == 0);
    /* Note: umount of an initial-namespace tmpfs is not supported by the
     * kernel (only overlay/fuse/block roots are), so /shm stays mounted. */

    /* --- stacked lowers: leftmost lowerdir wins ------------------------ */
    REQUIRE(mount("overlay", "/mnt", "overlay", 0,
                  "lowerdir=/lower:/lower2,upperdir=/upper2,workdir=/work2") == 0);
    REQUIRE(read_all("/mnt/file.txt", buf, sizeof(buf)) == 11);
    REQUIRE(strcmp(buf, "lower-data\n") == 0);
    REQUIRE(read_all("/mnt/only2.txt", buf, sizeof(buf)) == 6);
    REQUIRE(strcmp(buf, "two\n") == 0 || strcmp(buf, "second") == 0);
    REQUIRE(umount("/mnt") == 0);

    puts("OVERLAYFS: PASS");
poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def setup(root):
    lower = root / 'lower'
    (lower / 'sub').mkdir(parents=True)
    (lower / 'emptylower').mkdir()
    (lower / 'file.txt').write_text('lower-data\n')
    (lower / 'sub' / 'nested.txt').write_text('nested\n')
    (lower / 'sub' / 'deep.txt').write_text('deep-content\n')
    lower2 = root / 'lower2'
    lower2.mkdir()
    (lower2 / 'file.txt').write_text('second-layer\n')
    (lower2 / 'only2.txt').write_text('second')
    for name in ('upper', 'work', 'upper2', 'work2', 'mnt', 'shm'):
        (root / name).mkdir(parents=True, exist_ok=True)


if __name__ == '__main__':
    out = run_probe('overlayfs-read-write', INIT, 'OVERLAYFS: PASS',
                    accel='tcg', timeout=180, setup=setup, memory='2G')
    print('OVERLAYFS', out / 'serial.log')
