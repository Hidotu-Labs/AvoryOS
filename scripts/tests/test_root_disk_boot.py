#!/usr/bin/env python3
"""With no root= and no marked partition, the kernel must still pick the same
disk every time: internal ones in a fixed order, USB last.

Usage: test_root_disk_boot.py [rounds]   (default 6)"""
import shutil
import subprocess
import sys

from boot_probe import ROOT, run_probe

INIT = r'''
#include <stdio.h>
#include <sys/reboot.h>
#include <unistd.h>
int main(void) { puts("ROOT_DISK_BOOT: PASS"); fflush(stdout); sleep(1); reboot(RB_POWER_OFF); for (;;) pause(); }
'''
OUT = ROOT / 'build/root-disk-boot'
DISKS = {'sata0': 'ide-hd,bus=ide.0', 'sata1': 'ide-hd,bus=ide.1', 'usb': 'usb-storage,bus=x.0'}


def boot(home, others):
    """Put the system on `home`; `others` hold empty filesystems."""
    def prepare(disk, out):
        for name in DISKS:
            with (out / f'{name}.img').open('wb') as f:
                f.truncate(64 << 20)
        if home != 'nvme':
            shutil.copyfile(disk, out / f'{home}.img')
            with disk.open('wb') as f:      # blank, so NVMe has nothing to offer
                f.truncate(64 << 20)
        for name in others:
            subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext2', out / f'{name}.img'], check=True)

    qemu = ['-device', 'qemu-xhci,id=x']
    for name in {home, *others} - {'nvme'}:
        qemu += ['-drive', f'file={OUT}/{name}.img,format=raw,if=none,id={name}',
                 '-device', f'{DISKS[name]},drive={name}']
    run_probe('root-disk-boot', INIT, 'ROOT_DISK_BOOT: PASS', timeout=20, cpus=2,
              prepare_disk=prepare, qemu_args=qemu)


if __name__ == '__main__':
    failed = 0
    for home, others in (('nvme', ['sata0', 'sata1', 'usb']), ('sata0', ['sata1', 'usb']),
                         ('usb', [])):
        for i in range(int(sys.argv[1]) if len(sys.argv) > 1 else 6):
            try:
                boot(home, others)
            except (RuntimeError, subprocess.TimeoutExpired):
                failed += 1
                shutil.copy(OUT / 'serial.log', OUT / f'failed-{home}.log')
                print(f'FAIL system on {home}, other disks {others}, round {i}')
        print(f'{home}: done', flush=True)
    raise SystemExit(f'{failed} failed' if failed else print('PASS'))
