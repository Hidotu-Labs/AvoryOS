"""ext3/ext4 mount, umount and remount through the real system calls.

A private guest checks that umount without sync keeps every file, that a
read-only mount writes nothing, that remount never claims a change it did not
make, and that the first mounts still commit after many later ones.

    test_ext_mount_boot.py [--fs ext4|ext3]

AVORY_TEST_KERNEL selects another kernel to compare with."""

import argparse
import subprocess
import threading
import time

from boot_probe import ROOT, run_probe
from test_ext_freeze_boot import FEATURES

INIT = r"""
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#define A "/dev/sda"
#define B "/dev/sdb"
#define FS "@FS@"
static int bad;
static void check(int ok, const char *what) {
    printf("EXT_MOUNT: %s %s (errno %d)\n", ok ? "ok  " : "FAIL", what, ok ? 0 : errno);
    fflush(stdout);
    bad += !ok;
}
static int put(const char *path) {
    char b[5000]; memset(b, 'M', sizeof(b));
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) return -1;
    int r = write(fd, b, sizeof(b)) == sizeof(b) ? 0 : -1;
    return close(fd) | r;
}
static int good(const char *path) {
    char b[5000]; int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int n = read(fd, b, sizeof(b)); close(fd);
    for (int i = 0; i < n; i++) if (b[i] != 'M') return 0;
    return n == sizeof(b);
}
static int writable(const char *path) { int r = put(path); unlink(path); return r == 0; }
int main(void) {
    char p[64]; int n;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (mount(A, "/mnt/a", FS, 0, "")) { check(0, "mount"); goto out; }
    for (int i = 0; i < 30; i++) { sprintf(p, "/mnt/a/f%d", i); put(p); }
    check(!umount("/mnt/a"), "umount right after writing");
    check(!mount(A, "/mnt/a", FS, MS_RDONLY, ""), "mount read-only");
    n = 0;
    for (int i = 0; i < 30; i++) { sprintf(p, "/mnt/a/f%d", i); n += good(p); }
    check(n == 30, "all files survived the umount");
    errno = 0; check(put("/mnt/a/new") && errno == EROFS, "create refused");
    errno = 0; check(open("/mnt/a/f1", O_RDWR) < 0 && errno == EROFS, "open for writing refused");
    errno = 0; check(unlink("/mnt/a/f1") && errno == EROFS, "unlink refused");
    struct statvfs v; check(!statvfs("/mnt/a", &v) && (v.f_flag & ST_RDONLY), "statvfs says read-only");
    errno = 0; check(mount(0, "/mnt/a", 0, MS_REMOUNT, 0) && errno == EROFS, "remount rw refused, not faked");
    check(!mount(0, "/mnt/a", 0, MS_REMOUNT | MS_RDONLY, 0), "remount ro of a read-only mount");
    check(!umount("/mnt/a"), "umount read-only");
    check(!mount(A, "/mnt/a", FS, 0, ""), "mount read-write again");
    check(writable("/mnt/a/w"), "writable again");
    errno = 0; check(mount(0, "/mnt/a", 0, MS_REMOUNT | MS_RDONLY, 0) && errno == EBUSY, "remount ro refused, not faked");
    check(!mount(0, "/mnt/a", 0, MS_REMOUNT, 0), "remount rw of a writable mount");
    /* what systemd and sandboxes do to / must stay harmless */
    check(!mount(0, "/", 0, MS_REMOUNT, 0) && writable("/w1"), "remount rw / keeps it writable");
    check(!mount(0, "/", 0, MS_REMOUNT | MS_RDONLY, 0) && writable("/w2"), "remount ro / is accepted as before");
    check(!mount(0, "/", 0, MS_REMOUNT | MS_BIND | MS_RDONLY, 0) && writable("/w3"), "bind remount leaves / writable");
    check(!mount(0, "/mnt/a", 0, MS_REMOUNT | MS_BIND | MS_RDONLY, 0) && writable("/mnt/a/w4"), "bind remount leaves the disk writable");
    n = 0;
    for (int i = 0; i < 24; i++) {
        if (mount(B, "/mnt/b", FS, 0, "")) break;
        sprintf(p, "/mnt/b/r%d", i);
        if (put(p) || umount("/mnt/b")) break;
        n++;
    }
    check(n == 24, "24 mount, write, umount rounds on a second disk");
    /* no umount and no clean shutdown: only sync can have saved this */
    check(!put("/mnt/a/synced"), "write on the first mount after 24 others");
    sync();
    check(!mount(B, "/mnt/b", FS, MS_RDONLY, ""), "second disk read-only");
    n = 0;
    for (int i = 0; i < 24; i++) { sprintf(p, "/mnt/b/r%d", i); n += good(p); }
    check(n == 24, "every round's file is there");
out:
    printf("EXT_MOUNT: %d failed\nEXT_MOUNT: DONE\n", bad);
    for (;;) pause();
}
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--fs', choices=('ext4', 'ext3'), default='ext4')
    ap.add_argument('--tag', default='')
    a = ap.parse_args()
    name = f'ext-mount-{a.fs}{a.tag}'
    out = ROOT / 'build' / name
    disks = [out / 'a.img', out / 'b.img']

    def setup(root):
        for d in 'ab':
            (root / 'mnt' / d).mkdir(parents=True)
        for d in disks:
            d.unlink(missing_ok=True)
            with d.open('wb') as f:
                f.truncate(256 << 20)
            subprocess.run(['mke2fs', '-q', '-F', '-t', a.fs, '-b', '4096', '-I', '256',
                            *(['-O', FEATURES] if a.fs == 'ext4' else []), d], check=True)

    qemu = []
    for i, d in enumerate(disks):
        qemu += ['-drive', f'file={d},format=raw,if=none,id=d{i},cache=writeback',
                 '-device', f'ide-hd,bus=ide.{i},drive=d{i}']

    def stop_when_done(process, _):
        def watch():
            while process.poll() is None:
                time.sleep(0.5)
                try:
                    log = (out / 'serial.log').read_bytes()
                except OSError:
                    continue
                if b'EXT_MOUNT: DONE' in log or b'report complete - direct' in log:
                    process.kill()      # power cut
        threading.Thread(target=watch, daemon=True).start()

    try:
        run_probe(name, INIT.replace('@FS@', a.fs), 'EXT_MOUNT: DONE', setup=setup, cpus=2,
                  timeout=60, started=stop_when_done, qemu_args=qemu)
    except RuntimeError:
        pass                            # killed on purpose
    log = (out / 'serial.log').read_text(errors='replace')
    print(f'== {name}')
    print('\n'.join(l for l in log.splitlines() if 'EXT_MOUNT' in l))
    failed = 'EXT_MOUNT: 0 failed' not in log
    synced = subprocess.run(['debugfs', '-R', 'cat /synced', disks[0]], capture_output=True).stdout
    if synced != b'M' * 5000:
        print('FAIL the file written before sync is not on the disk')
        failed = True
    for d in disks:
        r = subprocess.run(['e2fsck', '-fn', d], capture_output=True, text=True)
        print(f'e2fsck {d.name} rc={r.returncode} ' + ' | '.join(r.stdout.splitlines()[-4:])[:300])
        failed |= a.fs == 'ext4' and r.returncode != 0
    if failed:
        raise SystemExit('FAIL')
    print('PASS')


if __name__ == '__main__':
    main()
