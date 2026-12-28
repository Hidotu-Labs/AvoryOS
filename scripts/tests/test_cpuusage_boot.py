#!/usr/bin/env python3
"""Run bench_cpuusage on AvoryOS and on a Linux kernel in identical VMs.

Results go to build/bench-cpuusage/{avory,linux}-vm.{txt,log}. Run the two one
after the other on a quiet host; they would disturb each other in parallel.
"""
import argparse
from pathlib import Path
import os
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts/tests'))
import boot_probe

INIT = r'''
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void dump(const char *tag, const char *path)
{
    char line[1024];
    FILE *f = fopen(path, "r");
    printf("\n@@%s-BEGIN\n", tag);
    while (f && fgets(line, sizeof(line), f))
        fputs(line, stdout);
    printf("@@%s-END\n", tag);
    fflush(stdout);
}

int main(void)
{
    int status = -1;
    mkdir("/proc", 0755);
    mkdir("/root", 0755);
    mkdir("/tmp", 0777);
    mount("proc", "/proc", "proc", 0, NULL);
    sleep(5); /* let boot-time kernel work settle */
    puts("CPUUSAGE_BOOT: START");
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        int fd = open("/root/bench.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        dup2(fd, 1);
        dup2(fd, 2);
        execl("/bin/bench_cpuusage", "bench_cpuusage", "-o", "/root/bench.log",
              (char *)NULL);
        _exit(127);
    }
    waitpid(p, &status, 0);
    sync();
    dump("TXT", "/root/bench.txt");
    dump("LOG", "/root/bench.log");
    printf("CPUUSAGE_BOOT: DONE status=%d\n", status);
    fflush(stdout);
    sleep(1);
    sync();
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
'''


def install(root):
    shutil.copy2(ROOT / 'userland/bench_cpuusage.elf', root / 'bin/bench_cpuusage')


def run_linux(kernel, cpus, timeout, args):
    """Same QEMU command as run_probe, with -kernel instead of the ISO."""
    out = ROOT / 'build/cpuusage-linux'
    real = subprocess.Popen

    def popen(cmd, **kw):
        if 'qemu-system' in str(cmd[0]):
            i = cmd.index('-cdrom')
            cmd = cmd[:i] + cmd[i + 4:] + [
                '-kernel', kernel, '-initrd', str(out / 'initrd'),
                '-append', f'console=ttyS0 loglevel=3 rdinit=/bin/probe-init {args}']
        return real(cmd, **kw)

    def initrd(_disk, _out):
        root = out / 'root'
        names = subprocess.run(['find', '.', '-print0'], cwd=root, check=True,
                               capture_output=True).stdout
        with (out / 'initrd').open('wb') as f:
            subprocess.run(['cpio', '--null', '-o', '-H', 'newc', '--quiet',
                            '-R', '0:0'], cwd=root, input=names, stdout=f, check=True)

    boot_probe.subprocess.Popen = popen
    try:
        return boot_probe.run_probe('cpuusage-linux', INIT, 'CPUUSAGE_BOOT: DONE',
                                    setup=install, cpus=cpus, timeout=timeout,
                                    prepare_disk=initrd)
    finally:
        boot_probe.subprocess.Popen = real


def section(text, tag):
    return text.split(f'@@{tag}-BEGIN')[1].split(f'@@{tag}-END')[0].strip() + '\n'


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('os', choices=['avory', 'linux'])
    ap.add_argument('--cpus', type=int, default=4)
    ap.add_argument('--timeout', type=int, default=180)
    ap.add_argument('--linux-kernel',
                    default=f'/usr/lib/modules/{os.uname().release}/vmlinuz')
    ap.add_argument('--linux-args', default='', help='e.g. mitigations=off')
    ap.add_argument('--label', default='vm', help='suffix of the result files')
    a = ap.parse_args()
    if a.os == 'linux':
        out = run_linux(a.linux_kernel, a.cpus, a.timeout, a.linux_args)
    else:
        out = boot_probe.run_probe('cpuusage-avory', INIT, 'CPUUSAGE_BOOT: DONE',
                                   setup=install, cpus=a.cpus, timeout=a.timeout)
    save = ROOT / 'build/bench-cpuusage'
    save.mkdir(parents=True, exist_ok=True)
    serial = (out / 'serial.log').read_text(errors='replace').replace('\r', '')
    for tag, path in (('TXT', '/root/bench.txt'), ('LOG', '/root/bench.log')):
        data = ''
        if a.os == 'avory':  # the disk copy has no kernel messages mixed in
            data = subprocess.run(['debugfs', '-R', f'cat {path}', out / 'root.img'],
                                  capture_output=True, text=True).stdout
        (save / f'{a.os}-{a.label}.{tag.lower()}').write_text(data or section(serial, tag))
    print((save / f'{a.os}-{a.label}.txt').read_text())


if __name__ == '__main__':
    main()
