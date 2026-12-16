"""ISO 9660 edge cases, loop-device mounting, and mount options."""

import os
import struct
import subprocess
import tempfile
from datetime import datetime, timezone
from pathlib import Path

from boot_probe import ROOT, run_probe

BLK = 2048
DEFAULT_DATE = bytes([126, 12, 16, 0, 0, 0, 0])
EXPECTED_LONG_TS = 1700000000


def le16(v):
    return struct.pack('<H', v)


def be16(v):
    return struct.pack('>H', v)


def le32(v):
    return struct.pack('<I', v)


def be32(v):
    return struct.pack('>I', v)


def both16(v):
    return le16(v) + be16(v)


def both32(v):
    return le32(v) + be32(v)


def dir_record(name, lba, size, flags, su=b''):
    if isinstance(name, str):
        name = name.encode()
    rec = bytearray()
    rec += b'\0'
    rec += b'\0'
    rec += both32(lba)
    rec += both32(size)
    rec += DEFAULT_DATE
    rec += bytes([flags, 0, 0])
    rec += both16(1)
    rec += bytes([len(name)]) + name
    if len(name) % 2 == 0:
        rec += b'\0'
    rec += su
    assert len(rec) <= 255, (len(rec), name)
    rec[0] = len(rec)
    return bytes(rec)


def susp_sp(skip=0):
    return b'SP' + bytes([7, 1]) + b'\xbe\xef' + bytes([skip])


def susp_px(mode, nlink=1, uid=1000, gid=1000):
    data = both32(mode) + both32(nlink) + both32(uid) + both32(gid)
    return b'PX' + bytes([36, 1]) + data


def susp_nm(name, flags=0):
    return b'NM' + bytes([5 + len(name), 1, flags]) + name


def susp_tf_long(flags, timestamp17):
    assert len(timestamp17) == 17
    return b'TF' + bytes([4 + 1 + len(timestamp17), 1, flags]) + timestamp17


def susp_ce(block, offset, length):
    return b'CE' + bytes([28, 1]) + both32(block) + both32(offset) + both32(length)


def descriptor(kind, total_blocks, root_lba, root_size, block_size=2048,
               joliet=False):
    block = bytearray(BLK)
    block[0] = kind
    block[1:6] = b'CD001'
    block[6] = 1
    if kind in (1, 2):
        block[80:84] = le32(total_blocks)
        block[84:88] = be32(total_blocks)
        if joliet:
            block[88:91] = b'%/E'
        block[128:130] = le16(block_size)
        block[130:132] = be16(block_size)
        root = dir_record(b'\x00', root_lba, root_size, 0x02)
        block[156:156 + len(root)] = root
    return block


def terminator():
    block = bytearray(BLK)
    block[0] = 255
    block[1:6] = b'CD001'
    block[6] = 1
    return block


def put(img, lba, data):
    assert len(data) <= BLK
    off = lba * BLK
    img[off:off + len(data)] = data


def base_iso(total_blocks, root_lba=18):
    img = bytearray(total_blocks * BLK)
    put(img, 16, descriptor(1, total_blocks, root_lba, BLK))
    put(img, 17, terminator())
    return img


def build_multi_extent():
    img = base_iso(32)
    records = (
        dir_record(b'\x00', 18, BLK, 0x02) +
        dir_record(b'\x01', 18, BLK, 0x02) +
        dir_record('MULTI.BIN;1', 20, 2048, 0x80) +
        dir_record('MULTI.BIN;1', 21, 1048, 0x00) +
        dir_record('SIMPLE.TXT;1', 22, 7, 0x00)
    )
    put(img, 18, records)
    pattern = bytes((i * 13 + 7) & 0xFF for i in range(3096))
    put(img, 20, pattern[:2048])
    put(img, 21, pattern[2048:])
    put(img, 22, b'simple\n')
    return img, pattern


def build_rr_edge():
    assert int(datetime(2023, 11, 14, 22, 13, 20,
                        tzinfo=timezone.utc).timestamp()) == EXPECTED_LONG_TS
    img = base_iso(32)
    cont = susp_nm(b'ce-continued-name.txt')
    put(img, 25, cont)
    long_ts = b'2023111422132000' + b'\x00'
    assert len(long_ts) == 17
    dot_su = susp_sp() + susp_px(0o040755, 2, 1000, 1000)
    records = (
        dir_record(b'\x00', 18, BLK, 0x02, su=dot_su) +
        dir_record(b'\x01', 18, BLK, 0x02,
                   su=susp_px(0o040755, 2, 1000, 1000)) +
        dir_record('TIME.TXT;1', 20, 5, 0x00,
                   su=susp_px(0o100644, 1, 1000, 1000) +
                      susp_tf_long(0x82, long_ts)) +
        dir_record('CEFILE.TXT;1', 21, 7, 0x00,
                   su=susp_px(0o100644, 1, 1000, 1000) +
                      susp_ce(25, 0, len(cont)))
    )
    put(img, 18, records)
    put(img, 20, b'time\n')
    put(img, 21, b'cefile\n')
    return img


def build_ce_loop():
    img = base_iso(32)
    ce = susp_ce(20, 0, 28)
    put(img, 20, ce)
    dot_su = susp_sp() + susp_px(0o040755) + ce
    records = (
        dir_record(b'\x00', 18, BLK, 0x02, su=dot_su) +
        dir_record(b'\x01', 18, BLK, 0x02) +
        dir_record('OK.TXT;1', 21, 3, 0x00)
    )
    put(img, 18, records)
    put(img, 21, b'ok\n')
    return img


def build_ce_oob():
    img = base_iso(32)
    ce = susp_ce(9999, 0, 128)
    dot_su = susp_sp() + susp_px(0o040755) + ce
    records = (
        dir_record(b'\x00', 18, BLK, 0x02, su=dot_su) +
        dir_record(b'\x01', 18, BLK, 0x02) +
        dir_record('OK.TXT;1', 21, 3, 0x00)
    )
    put(img, 18, records)
    put(img, 21, b'ok\n')
    return img


def build_bad_cross_record():
    img = base_iso(64, root_lba=18)
    records = bytearray()
    records += dir_record(b'\x00', 18, BLK, 0x02)
    records += dir_record(b'\x01', 18, BLK, 0x02)
    while len(records) + 40 <= 2020:
        records += dir_record('F%03d.TXT;1' % (len(records) // 40), 20, 0, 0)
    records += bytes([255])  # record length straddling the block boundary
    put(img, 18, bytes(records))
    return img


def build_bad_dir_record():
    img = bytearray(32 * BLK)
    put(img, 16, descriptor(1, 32, 18, BLK))
    put(img, 17, terminator())
    img[18 * BLK] = 10
    return img


def build_bad_blocksize():
    img = bytearray(32 * BLK)
    put(img, 16, descriptor(1, 32, 18, BLK, block_size=1024))
    put(img, 17, terminator())
    return img


def build_bad_root_extent():
    img = bytearray(32 * BLK)
    block = bytearray(descriptor(1, 32, 18, BLK))
    block[158:162] = le32(999)
    block[162:166] = be32(999)
    put(img, 16, bytes(block))
    put(img, 17, terminator())
    return img


def build_hybrid_iso(out):
    image = out / 'host-hybrid.iso'
    with tempfile.TemporaryDirectory() as temp:
        tree = Path(temp) / 'tree'
        tree.mkdir()
        (tree / 'hello.txt').write_text('hello hybrid\n')
        (tree / 'sub').mkdir()
        (tree / 'sub' / 'nested.txt').write_text('nested\n')
        (tree / 'long filename with spaces.txt').write_text('long name\n')
        (tree / 'unicode-\u03bb.txt').write_text('unicode\n')
        os.symlink('hello.txt', tree / 'link.txt')
        subprocess.run(
            ['xorriso', '-as', 'mkisofs', '-R', '-J', '-iso-level', '1',
             '-o', str(image), str(tree)],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    data = image.read_bytes()
    image.unlink()
    return data


INIT = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "ISO edge check failed at line %d: %s (errno %d)\n", \
                __LINE__, #condition, errno); \
        goto poweroff; \
    } \
} while (0)

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define LOOP_GET_STATUS64 0x4C05
#define LOOP_CONFIGURE 0x4C0A
#define LOOP_CTL_ADD 0x4C80
#define LOOP_CTL_REMOVE 0x4C81
#define LOOP_CTL_GET_FREE 0x4C82
#define LO_FLAGS_READ_ONLY 1
#define BLKSSZGET 0x1268
#define BLKGETSIZE64 0x80081272

struct loop_info64 {
    uint64_t lo_device;
    uint64_t lo_inode;
    uint64_t lo_rdevice;
    uint64_t lo_offset;
    uint64_t lo_sizelimit;
    uint32_t lo_number;
    uint32_t lo_encrypt_type;
    uint32_t lo_encrypt_key_size;
    uint32_t lo_flags;
    uint8_t lo_file_name[64];
    uint8_t lo_crypt_name[64];
    uint8_t lo_encrypt_key[32];
    uint64_t lo_init[2];
};

struct loop_config {
    uint32_t fd;
    uint32_t block_size;
    struct loop_info64 info;
    uint64_t __reserved[8];
};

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
        if (pread(fd, &extra, 1, (off_t)length) != 0)
            ok = 0;
    }
    close(fd);
    return ok ? 0 : -1;
}

static int dir_stats(const char *path, const char *want, int *total,
                     int *found) {
    DIR *dir = opendir(path);
    if (!dir)
        return -1;
    *total = 0;
    *found = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        (*total)++;
        if (*total > 1024) {
            closedir(dir);
            return -1;
        }
        if (strcmp(de->d_name, want) == 0)
            (*found)++;
    }
    closedir(dir);
    return 0;
}

static int loop_configure(const char *image, unsigned block_size,
                          uint64_t offset, const char *file_name,
                          int *out_lfd) {
    int bfd = open(image, O_RDONLY);
    if (bfd < 0)
        return -1;
    int lfd = open("/dev/loop0", O_RDWR);
    if (lfd < 0) {
        close(bfd);
        return -1;
    }
    struct loop_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.fd = (uint32_t)bfd;
    cfg.block_size = block_size;
    cfg.info.lo_offset = offset;
    if (file_name) {
        size_t n = strlen(file_name);
        if (n >= sizeof(cfg.info.lo_file_name))
            n = sizeof(cfg.info.lo_file_name) - 1;
        memcpy(cfg.info.lo_file_name, file_name, n);
    }
    int rc = ioctl(lfd, LOOP_CONFIGURE, &cfg);
    close(bfd);
    if (rc != 0) {
        close(lfd);
        return -1;
    }
    *out_lfd = lfd;
    return 0;
}

static int loop_clear(int lfd) {
    int rc = ioctl(lfd, LOOP_CLR_FD, 0);
    close(lfd);
    return rc;
}

static int mount_loop(const char *opts) {
    return mount("/dev/loop0", "/mnt", "iso9660", MS_RDONLY, opts);
}

static int check_dir_terminates(const char *path) {
    DIR *dir = opendir(path);
    if (!dir)
        return -1;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (++count > 256) {
            closedir(dir);
            return -1;
        }
    }
    closedir(dir);
    return count;
}

int main(void) {
    int lfd = -1;
    struct stat st;
    struct loop_info64 li;
    uint64_t size64 = 0;

    /* Multi-extent file concatenation and deduplicated readdir. */
    REQUIRE(loop_configure("/multi.iso", 0, 0, "multi.iso", &lfd) == 0);
    REQUIRE(mount_loop(NULL) == 0);
    int total = 0, found = 0;
    REQUIRE(dir_stats("/mnt", "multi.bin", &total, &found) == 0);
    REQUIRE(total == 4 && found == 1);
    unsigned char pattern[3096];
    for (size_t i = 0; i < sizeof(pattern); i++)
        pattern[i] = (unsigned char)(i * 13 + 7);
    int mfd = open("/mnt/multi.bin", O_RDONLY);
    REQUIRE(mfd >= 0);
    REQUIRE(fstat(mfd, &st) == 0 && st.st_size == (off_t)sizeof(pattern));
    unsigned char gotbuf[3096];
    REQUIRE(pread(mfd, gotbuf, sizeof(gotbuf), 0) == (ssize_t)sizeof(gotbuf));
    REQUIRE(memcmp(gotbuf, pattern, sizeof(pattern)) == 0);
    char extra;
    REQUIRE(pread(mfd, &extra, 1, (off_t)sizeof(pattern)) == 0);
    close(mfd);
    REQUIRE(verify_file("/mnt/simple.txt", "simple\n", 7) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    /* Long-form Rock Ridge TF timestamps and positive CE continuation. */
    REQUIRE(loop_configure("/rr-edge.iso", 0, 0, "rr-edge", &lfd) == 0);
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(stat("/mnt/time.txt", &st) == 0);
    REQUIRE(st.st_mtime == 1700000000);
    REQUIRE((st.st_mode & 0777) == 0644);
    REQUIRE(st.st_uid == 1000 && st.st_gid == 1000);
    REQUIRE(verify_file("/mnt/ce-continued-name.txt", "cefile\n", 7) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    /* Malformed images must fail cleanly without hanging or crashing. */
    static const char *const reject_imgs[] = {
        "/bad-nopvd.iso", "/bad-blocksize.iso",
        "/bad-rootextent.iso", "/bad-dirrec.iso",
    };
    for (size_t i = 0; i < sizeof(reject_imgs) / sizeof(reject_imgs[0]); i++) {
        REQUIRE(loop_configure(reject_imgs[i], 0, 0, NULL, &lfd) == 0);
        REQUIRE(mount_loop(NULL) == -1);
        REQUIRE(loop_clear(lfd) == 0);
    }

    REQUIRE(loop_configure("/bad-ce-loop.iso", 0, 0, NULL, &lfd) == 0);
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(check_dir_terminates("/mnt") > 0);
    REQUIRE(verify_file("/mnt/ok.txt", "ok\n", 3) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    REQUIRE(loop_configure("/bad-ce-oob.iso", 0, 0, NULL, &lfd) == 0);
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(check_dir_terminates("/mnt") >= 0);
    REQUIRE(verify_file("/mnt/ok.txt", "ok\n", 3) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    REQUIRE(loop_configure("/bad-cross-record.iso", 0, 0, NULL, &lfd) == 0);
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(check_dir_terminates("/mnt") > 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    /* Loop status, block device reads, and mount options on a hybrid ISO. */
    REQUIRE(loop_configure("/hybrid.iso", 0, 0, "hybrid.iso", &lfd) == 0);
    REQUIRE(ioctl(lfd, LOOP_GET_STATUS64, &li) == 0);
    REQUIRE(li.lo_number == 0 && li.lo_offset == 0);
    REQUIRE((li.lo_flags & LO_FLAGS_READ_ONLY) != 0);
    REQUIRE(strcmp((char *)li.lo_file_name, "hybrid.iso") == 0);
    REQUIRE(ioctl(lfd, BLKGETSIZE64, &size64) == 0 && size64 > 0);
    unsigned char rawblk[2048];
    REQUIRE(pread(lfd, rawblk, sizeof(rawblk), 16 * 2048) ==
            (ssize_t)sizeof(rawblk));
    REQUIRE(memcmp(rawblk + 1, "CD001", 5) == 0);

    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(ioctl(lfd, LOOP_CLR_FD, 0) == -1 && errno == EBUSY);
    REQUIRE(verify_file("/mnt/hello.txt", "hello hybrid\n", 13) == 0);
    REQUIRE(verify_file("/mnt/long filename with spaces.txt",
                        "long name\n", 10) == 0);
    REQUIRE(verify_file("/mnt/unicode-\xce\xbb.txt", "unicode\n", 8) == 0);
    REQUIRE(verify_file("/mnt/link.txt", "hello hybrid\n", 13) == 0);
    REQUIRE(umount("/mnt") == 0);

    REQUIRE(mount_loop("norock") == 0);
    REQUIRE(verify_file("/mnt/long filename with spaces.txt",
                        "long name\n", 10) == 0);
    REQUIRE(verify_file("/mnt/unicode-\xce\xbb.txt", "unicode\n", 8) == 0);
    REQUIRE(lstat("/mnt/link.txt", &st) == -1 && errno == ENOENT);
    REQUIRE(umount("/mnt") == 0);

    REQUIRE(mount_loop("norock,nojoliet") == 0);
    REQUIRE(verify_file("/mnt/hello.txt", "hello hybrid\n", 13) == 0);
    REQUIRE(verify_file("/mnt/sub/nested.txt", "nested\n", 7) == 0);
    REQUIRE(access("/mnt/long filename with spaces.txt", F_OK) == -1);
    REQUIRE(umount("/mnt") == 0);

    REQUIRE(mount_loop("norock,nojoliet,map=off") == 0);
    REQUIRE(verify_file("/mnt/HELLO.TXT;1", "hello hybrid\n", 13) == 0);
    REQUIRE(access("/mnt/hello.txt", F_OK) == -1);
    REQUIRE(umount("/mnt") == 0);

    REQUIRE(mount_loop("uid=1234,gid=5678,dmode=0750,fmode=0640") == 0);
    REQUIRE(stat("/mnt", &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0750);
    REQUIRE(st.st_uid == 1234 && st.st_gid == 5678);
    REQUIRE(stat("/mnt/hello.txt", &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0640);
    REQUIRE(st.st_uid == 1234 && st.st_gid == 5678);
    REQUIRE(stat("/mnt/sub", &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0750);
    REQUIRE(umount("/mnt") == 0);

    REQUIRE(mount_loop("mode=0700,uid=42,gid=43") == 0);
    REQUIRE(stat("/mnt", &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0700);
    REQUIRE(st.st_uid == 42 && st.st_gid == 43);
    REQUIRE(stat("/mnt/hello.txt", &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0700);
    REQUIRE(umount("/mnt") == 0);

    REQUIRE(mount_loop("uid=notanumber") == -1 && errno == EINVAL);
    REQUIRE(loop_clear(lfd) == 0);

    /* Non-512-byte loop block size. */
    REQUIRE(stat("/hybrid.iso", &st) == 0);
    uint64_t hybrid_size = (uint64_t)st.st_size;
    REQUIRE(loop_configure("/hybrid.iso", 2048, 0, "bs2048", &lfd) == 0);
    int ssz = 0;
    REQUIRE(ioctl(lfd, BLKSSZGET, &ssz) == 0 && ssz == 2048);
    REQUIRE(ioctl(lfd, BLKGETSIZE64, &size64) == 0);
    REQUIRE(size64 == (hybrid_size / 2048) * 2048);
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(verify_file("/mnt/hello.txt", "hello hybrid\n", 13) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    /* Loop offset into the backing file. */
    REQUIRE(loop_configure("/offset.iso", 0, 4096, "offset", &lfd) == 0);
    REQUIRE(ioctl(lfd, LOOP_GET_STATUS64, &li) == 0 && li.lo_offset == 4096);
    REQUIRE(ioctl(lfd, BLKGETSIZE64, &size64) == 0);
    REQUIRE(size64 == (hybrid_size / 512) * 512);
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(verify_file("/mnt/hello.txt", "hello hybrid\n", 13) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(loop_clear(lfd) == 0);

    /* loop-control device and legacy LOOP_SET_FD path. */
    int cfd = open("/dev/loop-control", O_RDWR);
    REQUIRE(cfd >= 0);
    REQUIRE(ioctl(cfd, LOOP_CTL_GET_FREE, (void *)0) == 0);
    REQUIRE(ioctl(cfd, LOOP_CTL_ADD, (void *)(uintptr_t)3) == 3);
    REQUIRE(ioctl(cfd, LOOP_CTL_REMOVE, (void *)(uintptr_t)3) == 0);

    int bfd = open("/hybrid.iso", O_RDONLY);
    REQUIRE(bfd >= 0);
    lfd = open("/dev/loop0", O_RDWR);
    REQUIRE(lfd >= 0);
    REQUIRE(ioctl(lfd, LOOP_SET_FD, (void *)(uintptr_t)bfd) == 0);
    close(bfd);
    REQUIRE(ioctl(cfd, LOOP_CTL_GET_FREE, (void *)0) == 1);
    REQUIRE(ioctl(cfd, LOOP_CLR_FD, (void *)0) == -1); /* not a loop dev */
    REQUIRE(mount_loop(NULL) == 0);
    REQUIRE(verify_file("/mnt/hello.txt", "hello hybrid\n", 13) == 0);
    REQUIRE(umount("/mnt") == 0);
    REQUIRE(ioctl(lfd, LOOP_CLR_FD, 0) == 0);
    close(lfd);
    REQUIRE(ioctl(cfd, LOOP_CTL_GET_FREE, (void *)0) == 0);
    close(cfd);

    /* Writable loop device on a regular file. */
    int sfd = open("/scratch.img", O_CREAT | O_TRUNC | O_RDWR, 0600);
    REQUIRE(sfd >= 0);
    REQUIRE(ftruncate(sfd, 8192) == 0);
    lfd = open("/dev/loop0", O_RDWR);
    REQUIRE(lfd >= 0);
    REQUIRE(ioctl(lfd, LOOP_SET_FD, (void *)(uintptr_t)sfd) == 0);
    unsigned char wbuf[512];
    memset(wbuf, 0x5a, sizeof(wbuf));
    REQUIRE(pwrite(lfd, wbuf, sizeof(wbuf), 512) == (ssize_t)sizeof(wbuf));
    REQUIRE(ioctl(lfd, LOOP_CLR_FD, 0) == 0);
    close(lfd);
    close(sfd);
    int rfd = open("/scratch.img", O_RDONLY);
    REQUIRE(rfd >= 0);
    unsigned char rbuf[512];
    REQUIRE(pread(rfd, rbuf, sizeof(rbuf), 512) == (ssize_t)sizeof(rbuf));
    REQUIRE(memcmp(rbuf, wbuf, sizeof(wbuf)) == 0);
    close(rfd);
    REQUIRE(unlink("/scratch.img") == 0);

    puts("ISO9660_EDGE: PASS");
poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def make_images(out):
    images = {}
    multi, _ = build_multi_extent()
    images['multi.iso'] = multi
    images['rr-edge.iso'] = build_rr_edge()
    images['bad-nopvd.iso'] = bytes(32 * BLK)
    images['bad-blocksize.iso'] = build_bad_blocksize()
    images['bad-rootextent.iso'] = build_bad_root_extent()
    images['bad-dirrec.iso'] = build_bad_dir_record()
    images['bad-ce-loop.iso'] = build_ce_loop()
    images['bad-ce-oob.iso'] = build_ce_oob()
    images['bad-cross-record.iso'] = build_bad_cross_record()
    hybrid = build_hybrid_iso(out)
    images['hybrid.iso'] = hybrid
    images['offset.iso'] = bytes(4096) + hybrid
    return images


def run_edge_probe():
    name = 'iso9660-edge'
    out_dir = ROOT / 'build' / name
    out_dir.mkdir(parents=True, exist_ok=True)
    images = make_images(out_dir)

    def setup(root):
        (root / 'mnt').mkdir()
        for img_name, data in images.items():
            (root / img_name).write_bytes(data)

    out = run_probe(name, INIT, 'ISO9660_EDGE: PASS', accel='tcg',
                    timeout=180, setup=setup,
                    prepare_disk=lambda root, out: None)
    print('ISO9660 edge', out / 'serial.log')


if __name__ == '__main__':
    run_edge_probe()
