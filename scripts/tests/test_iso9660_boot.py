"""Exercise read-only ISO 9660 mounts (plain, Joliet, Rock Ridge)."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

from boot_probe import ROOT, run_probe


INIT = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "ISO9660 check failed at line %d: %s (errno %d)\n", \
                __LINE__, #condition, errno); \
        goto poweroff; \
    } \
} while (0)

static int verify_file(const char *path, const char *expected, size_t length) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    char buf[256];
    if (length >= sizeof(buf)) {
        close(fd);
        return -1;
    }
    ssize_t got = pread(fd, buf, sizeof(buf), 0);
    int ok = got == (ssize_t)length && memcmp(buf, expected, length) == 0;
    if (got >= 0) {
        char extra;
        if (pread(fd, &extra, 1, length) != 0)
            ok = 0;
    }
    close(fd);
    return ok ? 0 : -1;
}

static int verify_big(const char *path, size_t length) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    unsigned char buf[4096];
    size_t offset = 0;
    while (offset < length) {
        size_t want = sizeof(buf);
        if (want > length - offset)
            want = length - offset;
        ssize_t got = pread(fd, buf, want, (off_t)offset);
        if (got != (ssize_t)want) {
            close(fd);
            return -1;
        }
        for (size_t i = 0; i < want; i++) {
            unsigned char expected = (unsigned char)((offset + i) * 37 + 11);
            if (buf[i] != expected) {
                close(fd);
                return -1;
            }
        }
        offset += want;
    }
    char extra;
    if (pread(fd, &extra, 1, (off_t)length) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int dir_has(const char *path, const char *name, int *found_dot,
                   int *found_dotdot, int *found_hidden_rr) {
    DIR *dir = opendir(path);
    if (!dir)
        return -1;
    struct dirent *de;
    int matched = 0;
    *found_dot = *found_dotdot = *found_hidden_rr = 0;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0)
            *found_dot = 1;
        else if (strcmp(de->d_name, "..") == 0)
            *found_dotdot = 1;
        else if (strcmp(de->d_name, ".rr_moved") == 0)
            *found_hidden_rr = 1;
        else if (strcmp(de->d_name, name) == 0)
            matched = 1;
    }
    closedir(dir);
    return matched ? 0 : -1;
}

int main(void) {
    struct stat st;
    struct statfs sfs;
    int dot = 0, dotdot = 0, hidden_rr = 0;

    const char *dev = "/dev/nvme0n1";
    if (mount(dev, "/mnt", "iso9660", MS_RDONLY, NULL) != 0) {
        dev = "/dev/nvme1n1";
    REQUIRE(mount(dev, "/mnt", "iso9660", MS_RDONLY, NULL) == 0);
    }

    REQUIRE(statfs("/mnt", &sfs) == 0);
    REQUIRE(sfs.f_type == 0x9660);
    REQUIRE(sfs.f_bsize == 2048);
    REQUIRE(sfs.f_blocks > 0);
    REQUIRE(sfs.f_bfree == 0);
    REQUIRE((sfs.f_flags & 1) != 0);

    REQUIRE(dir_has("/mnt", "hello.txt", &dot, &dotdot, &hidden_rr) == 0);
    REQUIRE(dot && dotdot && !hidden_rr);

    REQUIRE(verify_file("/mnt/hello.txt", "hello from iso\n", 15) == 0);
    REQUIRE(verify_file("/mnt/sub/nested.txt", "nested\n", 7) == 0);
    REQUIRE(verify_file("/mnt/empty", "", 0) == 0);
    REQUIRE(verify_big("/mnt/big.bin", 100000) == 0);
    REQUIRE(stat("/mnt/hello.txt", &st) == 0);
    REQUIRE(S_ISREG(st.st_mode));
    REQUIRE(st.st_size == 15);
    REQUIRE(st.st_mtime > 0);

    int testfd = open("/mnt/hello.txt", O_RDONLY);
    REQUIRE(testfd >= 0);
    REQUIRE(close(testfd) == 0);
    int rofd = open("/mnt/new.txt", O_CREAT | O_RDWR, 0644);
    REQUIRE(rofd == -1 && errno == EROFS);
    REQUIRE(mkdir("/mnt/newdir", 0755) == -1 && errno == EROFS);
    REQUIRE(unlink("/mnt/hello.txt") == -1 && errno == EROFS);

    REQUIRE(access("/mnt/.rr_moved", F_OK) == -1);

#if ISO_MODE_RR
    REQUIRE(verify_file("/mnt/long filename with spaces.txt", "long name\n", 10) == 0);
    REQUIRE(verify_file("/mnt/unicode-\xce\xbb.txt", "unicode\n", 8) == 0);
    REQUIRE(verify_file("/mnt/link.txt", "hello from iso\n", 15) == 0);
    REQUIRE(verify_file("/mnt/deep/a/b/c/d/e/f/g/h/i/j/k/leaf.txt",
                        "deep leaf\n", 10) == 0);
    char linkbuf[64];
    ssize_t linklen = readlink("/mnt/link.txt", linkbuf, sizeof(linkbuf) - 1);
    REQUIRE(linklen > 0);
    linkbuf[linklen] = '\0';
    REQUIRE(strcmp(linkbuf, "hello.txt") == 0);
    linklen = readlink("/mnt/abs-link", linkbuf, sizeof(linkbuf) - 1);
    REQUIRE(linklen > 0);
    linkbuf[linklen] = '\0';
    REQUIRE(strcmp(linkbuf, "/sub/nested.txt") == 0);
    REQUIRE(lstat("/mnt/link.txt", &st) == 0);
    REQUIRE(S_ISLNK(st.st_mode));
    REQUIRE(stat("/mnt/deep/a/b/c/d/e/f/g/h/i/j/k/leaf.txt", &st) == 0);
    REQUIRE(st.st_size == 10);
    REQUIRE(opendir("/mnt/unicode-\xce\xbb.txt") == NULL);
#endif

#if ISO_MODE_JOLIET
    REQUIRE(verify_file("/mnt/long filename with spaces.txt", "long name\n", 10) == 0);
    REQUIRE(verify_file("/mnt/unicode-\xce\xbb.txt", "unicode\n", 8) == 0);
    REQUIRE(verify_file("/mnt/deep/a/b/c/d/e/f/g/h/i/j/k/leaf.txt",
                        "deep leaf\n", 10) == 0);
    DIR *rootdir = opendir("/mnt");
    REQUIRE(rootdir != NULL);
    closedir(rootdir);
#endif

    REQUIRE(umount("/mnt") == 0);

    /* Alias, forced read-only semantics without MS_RDONLY, and probing. */
    REQUIRE(mount(dev, "/mnt", "iso", 0, NULL) == 0);
    REQUIRE(verify_file("/mnt/hello.txt", "hello from iso\n", 15) == 0);
    rofd = open("/mnt/ro-test.txt", O_CREAT | O_RDWR, 0644);
    REQUIRE(rofd == -1 && errno == EROFS);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(mount(dev, "/mnt", NULL, MS_RDONLY, NULL) == 0);
    REQUIRE(verify_file("/mnt/hello.txt", "hello from iso\n", 15) == 0);
    REQUIRE(umount("/mnt") == 0);

    puts("ISO9660: PASS");
poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def make_tree(root):
    (root / 'hello.txt').write_text('hello from iso\n')
    (root / 'empty').write_bytes(b'')
    (root / 'big.bin').write_bytes(bytes((i * 37 + 11) & 0xFF
                                         for i in range(100000)))
    (root / 'sub').mkdir()
    (root / 'sub' / 'nested.txt').write_text('nested\n')
    (root / 'long filename with spaces.txt').write_text('long name\n')
    (root / 'unicode-\u03bb.txt').write_text('unicode\n')
    deep = root / 'deep'
    deep.mkdir()
    for part in 'abcdefghijk':
        deep = deep / part
        deep.mkdir()
    (deep / 'leaf.txt').write_text('deep leaf\n')
    os.symlink('hello.txt', root / 'link.txt')
    os.symlink('/sub/nested.txt', root / 'abs-link')


def make_iso(mode, out):
    image = out / 'test.img'
    with tempfile.TemporaryDirectory() as temp:
        tree = Path(temp) / 'tree'
        tree.mkdir()
        make_tree(tree)
        if mode == 'rr':
            cmd = ['xorriso', '-as', 'mkisofs', '-R', '-J', '-iso-level', '1',
                   '-hide-rr-moved', '-o', str(image), str(tree)]
        elif mode == 'joliet':
            cmd = ['xorriso', '-as', 'mkisofs', '-J', '--norock',
                   '-iso-level', '1', '-o', str(image), str(tree)]
        else:
            cmd = ['xorriso', '-as', 'mkisofs', '--norock', '-iso-level', '1',
                   '-o', str(image), str(tree)]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
    return image


def run_iso_probe(mode):
    name = f'iso9660-{mode}'
    image = ROOT / 'build' / name / 'test.img'
    qemu_disk = ('-drive', f'file={image},format=raw,if=none,id=iso',
                 '-device', 'nvme,id=iso-ctrl,serial=iso-test',
                 '-device', 'nvme-ns,bus=iso-ctrl,drive=iso')
    init = INIT
    if mode == 'rr':
        init = '#define ISO_MODE_RR 1\n' + init
    elif mode == 'joliet':
        init = '#define ISO_MODE_JOLIET 1\n' + init
    out = run_probe(name, init, 'ISO9660: PASS', accel='tcg',
                    timeout=180, setup=lambda root: (root / 'mnt').mkdir(),
                    prepare_disk=lambda root, out: make_iso(mode, out),
                    qemu_args=qemu_disk)
    print(f'ISO9660 {mode}', out / 'serial.log')


if __name__ == '__main__':
    modes = sys.argv[1:] or ['rr', 'joliet', 'plain']
    for mode in modes:
        run_iso_probe(mode)
