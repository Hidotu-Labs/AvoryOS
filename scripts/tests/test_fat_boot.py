"""Exercise unified FAT12/FAT16/FAT32 mounts, read/write and directory ops."""

import subprocess
import sys
import tempfile
from pathlib import Path

from boot_probe import ROOT, run_probe


INIT = r"""
#define _GNU_SOURCE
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
        fprintf(stderr, "FAT check failed at line %d: %s (errno %d)\n", \
                __LINE__, #condition, errno); \
        goto poweroff; \
    } \
} while (0)

static unsigned char data[200000];
static unsigned char check[200000];

static int write_all(int fd, const char *bytes, size_t length) {
    size_t offset = 0;
    while (offset < length) {
        ssize_t written = pwrite(fd, bytes + offset, length - offset, offset);
        if (written <= 0)
            return -1;
        offset += (size_t)written;
    }
    return 0;
}

static int verify_file(const char *path, const char *expected, size_t length) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    char buf[64];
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

int main(void) {
    struct stat st;
    struct statfs before, after;
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (unsigned char)('a' + (i % 23));

    REQUIRE(mount("/dev/nvme1n1", "/mnt", "vfat", 0, NULL) == 0 ||
            mount("/dev/nvme0n1", "/mnt", "vfat", 0, NULL) == 0);

    REQUIRE(verify_file("/mnt/HELLO.TXT", "hello from host\n", 16) == 0);
    REQUIRE(verify_file("/mnt/SUBDIR/NESTED.TXT", "nested host file\n", 17) == 0);
    REQUIRE(verify_file("/mnt/Long Host Name.txt", "long host file\n", 15) == 0);

    REQUIRE(statfs("/mnt", &before) == 0);
    int fd = open("/mnt/newfile.txt", O_CREAT | O_EXCL | O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(write_all(fd, "created on fat\n", 15) == 0);
    REQUIRE(close(fd) == 0);
    REQUIRE(verify_file("/mnt/newfile.txt", "created on fat\n", 15) == 0);

    fd = open("/mnt/a very long filename in root.txt",
              O_CREAT | O_EXCL | O_RDWR, 0644);
    REQUIRE(fd >= 0 && write_all(fd, "lfn root\n", 9) == 0 && close(fd) == 0);
    REQUIRE(verify_file("/mnt/a very long filename in root.txt",
                        "lfn root\n", 9) == 0);

    REQUIRE(mkdir("/mnt/newdir", 0755) == 0);
    fd = open("/mnt/newdir/inner.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(write_all(fd, (const char *)data, sizeof(data)) == 0);
    REQUIRE(fstat(fd, &st) == 0 && st.st_size == (off_t)sizeof(data));
    REQUIRE(close(fd) == 0);

    fd = open("/mnt/newdir/inner.bin", O_RDONLY);
    REQUIRE(fd >= 0);
    REQUIRE(pread(fd, check, sizeof(check), 0) == (ssize_t)sizeof(check));
    REQUIRE(memcmp(check, data, sizeof(data)) == 0);
    REQUIRE(close(fd) == 0);

    fd = open("/mnt/newdir/inner.bin", O_RDWR);
    REQUIRE(fd >= 0 && ftruncate(fd, 15000) == 0);
    REQUIRE(fstat(fd, &st) == 0 && st.st_size == 15000);
    REQUIRE(close(fd) == 0);
    fd = open("/mnt/newdir/inner.bin", O_RDONLY);
    REQUIRE(fd >= 0 && pread(fd, check, 15000, 0) == 15000);
    REQUIRE(memcmp(check, data, 15000) == 0 && close(fd) == 0);

    REQUIRE(rename("/mnt/newdir/inner.bin",
                   "/mnt/newdir/renamed-long-name.bin") == 0);
    REQUIRE(access("/mnt/newdir/inner.bin", F_OK) == -1);
    fd = open("/mnt/newdir/renamed-long-name.bin", O_RDWR);
    REQUIRE(fd >= 0 && ftruncate(fd, 128) == 0);
    REQUIRE(fstat(fd, &st) == 0 && st.st_size == 128 && close(fd) == 0);

    REQUIRE(rename("/mnt/newfile.txt", "/mnt/renamed.txt") == 0);
    REQUIRE(verify_file("/mnt/renamed.txt", "created on fat\n", 15) == 0);
    REQUIRE(access("/mnt/newfile.txt", F_OK) == -1 && errno == ENOENT);

    /* Cross multiple fixed-root sectors and exercise deleted-slot reuse. */
    for (int i = 0; i < 40; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/mnt/entry-%02d.txt", i);
        fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);
        REQUIRE(fd >= 0 && close(fd) == 0);
    }
    REQUIRE(verify_file("/mnt/entry-39.txt", "", 0) == 0);
    for (int i = 0; i < 40; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/mnt/entry-%02d.txt", i);
        REQUIRE(unlink(path) == 0);
    }

    REQUIRE(unlink("/mnt/a very long filename in root.txt") == 0);
    REQUIRE(access("/mnt/a very long filename in root.txt", F_OK) == -1);
    REQUIRE(unlink("/mnt/newdir/renamed-long-name.bin") == 0);
    REQUIRE(rmdir("/mnt/newdir") == 0);
    REQUIRE(unlink("/mnt/renamed.txt") == 0);
    REQUIRE(access("/mnt/renamed.txt", F_OK) == -1);
    REQUIRE(statfs("/mnt", &after) == 0);
    /* FAT32's cluster-root directory may have grown for the temporary
     * entries above and does not shrink when they are removed. */
    REQUIRE(after.f_bfree + 16 >= before.f_bfree);
    REQUIRE(verify_file("/mnt/HELLO.TXT", "hello from host\n", 16) == 0);

    REQUIRE(umount("/mnt") == 0);
    REQUIRE(mount("/dev/nvme1n1", "/mnt", "vfat", MS_RDONLY, NULL) == 0 ||
            mount("/dev/nvme0n1", "/mnt", "vfat", MS_RDONLY, NULL) == 0);
    REQUIRE(verify_file("/mnt/HELLO.TXT", "hello from host\n", 16) == 0);
    fd = open("/mnt/created-ro.txt", O_CREAT | O_RDWR, 0644);
    REQUIRE(fd == -1 && errno == EROFS);
    REQUIRE(umount("/mnt") == 0);
    puts("FAT_READ_WRITE: PASS");
poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def make_image(kind, root_disk, out):
    image = out / 'fat.img'
    sizes = {12: 2, 16: 32, 32: 64}
    with image.open('wb') as stream:
        stream.truncate(sizes[kind] * 1024 * 1024)
    mkfs = ['mkfs.fat', '-F', str(kind)]
    if kind == 12:
        mkfs += ['-s', '1']
    mkfs += ['-n', f'TEST{kind}', str(image)]
    subprocess.run(mkfs, check=True, stdout=subprocess.DEVNULL)
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        (temp / 'hello.txt').write_text('hello from host\n')
        (temp / 'nested.txt').write_text('nested host file\n')
        (temp / 'long host name.txt').write_text('long host file\n')
        subprocess.run(['mcopy', '-i', str(image), str(temp / 'hello.txt'),
                        '::HELLO.TXT'], check=True)
        subprocess.run(['mmd', '-i', str(image), '::SUBDIR'], check=True)
        subprocess.run(['mcopy', '-i', str(image), str(temp / 'nested.txt'),
                        '::SUBDIR/NESTED.TXT'], check=True)
        subprocess.run(['mcopy', '-i', str(image),
                        str(temp / 'long host name.txt'),
                        '::Long Host Name.txt'], check=True)
    subprocess.run(['fsck.fat', '-n', str(image)], check=True,
                   stdout=subprocess.DEVNULL)


def run_fat_probe(kind):
    name = f'fat{kind}-read-write'
    image = ROOT / 'build' / name / 'fat.img'
    qemu_disk = ('-drive', f'file={image},format=raw,if=none,id=fat',
                 '-device', 'nvme,id=fat-ctrl,serial=fat-test',
                 '-device', 'nvme-ns,bus=fat-ctrl,drive=fat')
    out = run_probe(name, INIT, 'FAT_READ_WRITE: PASS', accel='tcg',
                    timeout=120, setup=lambda root: (root / 'mnt').mkdir(),
                    prepare_disk=lambda root, out: make_image(kind, root, out),
                    qemu_args=qemu_disk)
    subprocess.run(['fsck.fat', '-n', str(image)], check=True)
    print(f'FAT{kind}', out / 'serial.log')


if __name__ == '__main__':
    for kind in (12, 16, 32):
        run_fat_probe(kind)
