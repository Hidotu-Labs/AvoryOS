"""Compare Plasma Wayland startup and frame callbacks under rcS and systemd."""

import argparse
from contextlib import contextmanager
import errno
import fcntl
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time

from boot_probe import ROOT


ENTRIES = {'rcs': 'AvoryOS (Rcs)', 'systemd': 'AvoryOS (systemd)'}


def inject(disk, source, destination, mode=None):
    subprocess.run(['debugfs', '-w', '-R', f'rm {destination}', disk],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    commands = [f'write "{source}" {destination}']
    if mode is not None:
        commands.append(f'set_inode_field {destination} mode {mode}')
    result = subprocess.run(['debugfs', '-w', '-f', '/dev/stdin', disk],
                            input='\n'.join(commands) + '\n', text=True,
                            capture_output=True, check=True)
    if result.stderr.count('\n') != 1:  # debugfs also exits zero on command errors
        raise RuntimeError(result.stderr)


def copy_root_partition(source, disk):
    table = json.loads(subprocess.check_output(['sfdisk', '--json', source]))['partitiontable']
    partition = next(p for p in table['partitions'] if p.get('name') == 'rootfs')
    sector = table['sectorsize']
    offset, size = partition['start'] * sector, partition['size'] * sector
    try:
        with source.open('rb') as original, disk.open('wb') as copy:
            # Linux FICLONERANGE. Reflink only the root partition when supported.
            fcntl.ioctl(copy, 0x4020940D, struct.pack('qQQQ', original.fileno(), offset, size, 0))
    except OSError as error:
        if error.errno not in (errno.EINVAL, errno.EXDEV, errno.ENOTTY, errno.EOPNOTSUPP):
            raise
        subprocess.run(['dd', f'if={source}', f'of={disk}', 'bs=1M',
                        f'skip={offset}B', f'count={size}B', 'conv=sparse',
                        'status=none'], check=True)


def prepare_disk(source, out, sddm=False, drag=False, shell_recovery=False, firefox=False):
    disk = out / 'root.img'
    copy_root_partition(source, disk)
    early_path = '/usr/bin/avory-early-init'
    early = subprocess.check_output(['debugfs', '-R', f'cat {early_path}', disk], text=True)
    shebang, body = early.split('\n', 1)
    hook = out / 'early-init'
    hook.write_text(f'{shebang}\nchmod a+w /dev/kmsg\n{body}')
    inject(disk, hook, early_path, '0100755')
    probe = Path(__file__).with_name('wayland_boot_guest.sh').resolve()
    if sddm:
        launcher = out / 'sddm-launcher'
        launcher.write_text('#!/bin/sh\nexec /usr/bin/sddm\n')
        inject(disk, launcher, '/bin/avory-login', '0100755')
        if firefox:
            socket_probe = out / 'stream-batch-test'
            subprocess.run(['cc', '-O2', '-static',
                            str(Path(__file__).with_name('stream_batch_test.c')),
                            '-o', str(socket_probe)], check=True)
            inject(disk, socket_probe, '/usr/bin/stream-batch-test', '0100755')
        session = out / 'sddm-session.desktop'
        probe_args = (' firefox' if firefox else ' shell-recovery' if shell_recovery
                      else ' drag' if drag else '')
        session.write_text('[Desktop Entry]\nType=Application\nName=Plasma boot test\n'
                           f'Exec=/bin/bash /usr/bin/wayland-boot-probe{probe_args}\n')
        inject(disk, session, '/usr/share/wayland-sessions/avory-boot-test.desktop')
        autologin = out / 'sddm-autologin.conf'
        autologin.write_text('[Autologin]\nUser=avory\nSession=avory-boot-test.desktop\n')
        inject(disk, autologin, '/etc/sddm.conf.d/99-avory-boot-test.conf')
        inject(disk, probe, '/usr/bin/wayland-boot-probe')
    else:
        inject(disk, probe, '/home/avory/.bash_profile')
    return disk


@contextmanager
def qmp_connection(qmp):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(qmp))
        with connection.makefile('rwb') as stream:
            stream.readline()

            def request(command, **arguments):
                stream.write(json.dumps({'execute': command, 'arguments': arguments}).encode() + b'\n')
                stream.flush()
                while True:
                    result = json.loads(stream.readline())
                    if 'error' in result:
                        raise RuntimeError(result['error'])
                    if 'return' in result:
                        return

            request('qmp_capabilities')
            yield request


def login(qmp):
    with qmp_connection(qmp) as request:
        for key in ('a', 'v', 'o', 'r', 'y', 'ret'):
            request('human-monitor-command', **{'command-line': f'sendkey {key}'})
            time.sleep(0.12)


def move_window(qmp, vm, relative):
    with qmp_connection(qmp) as request:
        def send(*events):
            request('input-send-event', events=list(events))

        last_x, last_y = 640, 400

        def move(x, y):
            nonlocal last_x, last_y
            if relative:
                send({'type': 'rel', 'data': {'axis': 'x', 'value': x - last_x}},
                     {'type': 'rel', 'data': {'axis': 'y', 'value': y - last_y}})
                last_x, last_y = x, y
                return
            send({'type': 'abs', 'data': {'axis': 'x', 'value': x * 32767 // 1279}},
                 {'type': 'abs', 'data': {'axis': 'y', 'value': y * 32767 // 799}})

        def button(down):
            send({'type': 'btn', 'data': {'button': 'left', 'down': down}})

        move(640, 400)
        time.sleep(0.15)
        for dx in (*range(0, 32, 2), *range(32, -1, -2)):
            move(640 + dx, 400)
            time.sleep(0.025)
        button(True)
        try:
            for dx in (*range(0, 160, 3), *range(160, -1, -3)):
                if vm.poll() is not None:
                    return
                move(640 + dx, 400 + dx // 2)
                time.sleep(0.04)
        finally:
            if vm.poll() is None:
                button(False)


def move_idle_pointer(qmp, relative):
    with qmp_connection(qmp) as request:
        for index in range(150):
            offset = index % 40
            step = 3 if offset < 20 else -3
            if relative:
                axis = {'type': 'rel', 'data': {'axis': 'x', 'value': step}}
            else:
                position = 640 + 3 * min(offset, 40 - offset)
                axis = {'type': 'abs', 'data': {'axis': 'x', 'value': position * 32767 // 1279}}
            request('input-send-event', events=[axis])
            time.sleep(0.02)


def boot(mode, disk, out, args):
    entry = (ROOT / 'limine.conf').read_text().split(f'/{ENTRIES[mode]}\n', 1)[1].split('\n/', 1)[0]
    config = out / f'{mode}.conf'
    config.write_text('timeout: 0\n/Wayland boot test\n' + '\n'.join(
        line + (' root=/dev/nvme0n1' if line.lstrip().startswith('cmdline:') else '')
        for line in entry.splitlines() if not line.lstrip().startswith('module_')
    ) + '\n')
    iso = out / f'{mode}.iso'
    serial = out / f'{mode}.log'
    qmp = out / f'{mode}.sock'
    failure_markers = ('[KPF]', 'WAYLAND_BOOT failed',
                       'VirtIO asynchronous flip publication failed')
    graphics = ['-device', 'virtio-vga', '-display', 'none']
    if args.virgl:
        graphics = ['-device', 'virtio-vga-gl,xres=1280,yres=800,blob=true,hostmem=4G,venus=true',
                    '-display', args.display, '-object',
                    f'memory-backend-memfd,id=mem,size={args.memory},share=on',
                    '-machine', 'memory-backend=mem']
    with (out / f'{mode}.host.log').open('wb') as host:
        iso_command = ['xorriso', '-indev', str(args.iso), '-outdev', str(iso),
                       '-return_with', 'FAILURE', '32',
                       '-map', str(config), '/boot/limine/limine.conf']
        if args.kernel:
            kernel = out / 'kernel'
            subprocess.run(['strip', '--strip-all', '-o', kernel, args.kernel],
                           stdout=host, stderr=host, check=True)
            iso_command.extend(['-map', str(kernel), '/boot/kernel'])
        subprocess.run([*iso_command, '-boot_image', 'any', 'replay'],
                       stdout=host, stderr=host, check=True)
        command = [os.environ.get('AVORY_TEST_QEMU', 'qemu-system-x86_64'),
                   '-M', 'q35', '-accel', args.accel, '-cpu', 'host' if args.accel == 'kvm' else 'max',
                   '-smp', str(args.cpus), '-m', args.memory, '-drive',
                   f'if=pflash,format=raw,file={ROOT}/edk2-ovmf/ovmf-code-x86_64.fd,readonly=on',
                   '-cdrom', str(iso), '-boot', 'd', '-drive',
                   f'file={disk},format=raw,if=none,id=root,snapshot=on',
                   '-device', 'nvme,serial=wayland-test,drive=root',
                   '-vga', 'none', *graphics, '-nic', 'none',
                   '-device', 'qemu-xhci,id=xhci', '-device', f'{args.pointer},bus=xhci.0',
                   '-device', 'usb-kbd,bus=xhci.0',
                   '-serial', f'file:{serial}', '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-monitor', 'none', '-no-reboot']
        if args.desktop_devices:
            command.extend(['-audiodev', 'none,id=guest-audio', '-device', 'intel-hda',
                            '-device', 'hda-duplex,audiodev=guest-audio',
                            '-device', 'rtl8139,netdev=testnet',
                            '-netdev', 'user,id=testnet,restrict=on'])
        vm = subprocess.Popen(command, stdout=host, stderr=host,
                              env={**os.environ, 'TMPDIR': str(out)})
        try:
            logged_in = args.sddm
            drag_sent = False
            idle_sent = False
            deadline = time.monotonic() + args.timeout
            while vm.poll() is None and time.monotonic() < deadline:
                log = serial.read_text(errors='replace') if serial.exists() else ''
                if any(marker in log for marker in failure_markers):
                    break
                if not logged_in and 'login: ' in log:
                    login(qmp)
                    logged_in = True
                if not idle_sent and 'WAYLAND_BOOT idle-pointer' in log:
                    move_idle_pointer(qmp, args.pointer == 'usb-mouse')
                    idle_sent = True
                if not drag_sent and 'WAYLAND_BOOT drag' in log:
                    move_window(qmp, vm, args.pointer == "usb-mouse")
                    drag_sent = True
                if 'WAYLAND_BOOT done' in log:
                    start = float(re.search(r'WAYLAND_BOOT start ([\d.]+)', log)[1])
                    ready = float(re.search(r'WAYLAND_BOOT connected ([\d.]+)', log)[1])
                    samples = re.findall(r'WAYLAND_BOOT sample (startup|drag) ((?:\d+ ){5}\d+)', log)
                    expected = ['startup', 'drag'] if args.drag else ['startup']
                    if [phase for phase, _ in samples] != expected or (args.drag and not drag_sent):
                        raise RuntimeError(f'{mode} Wayland samples are incomplete; see {serial}')
                    if args.drag:
                        idle = re.search(r'WAYLAND_BOOT idle presentations (\d+)', log)
                        motion = re.search(r'WAYLAND_BOOT pointer motions (\d+)', log)
                        if not idle_sent or not idle or not motion:
                            raise RuntimeError(f'{mode} pointer sample is incomplete; see {serial}')
                        idle_frames, motion_events = int(idle[1]), int(motion[1])
                        print(f'{mode}: {idle_frames} idle desktop presentations, '
                              f'{motion_events} client motion events', flush=True)
                        if idle_frames < 40 or motion_events < 12:
                            raise RuntimeError(f'{mode} cursor updates are too slow; see {serial}')
                    if args.shell_recovery:
                        recovery = re.search(r'PLASMA_RECOVERY shell (\d+) -> (\d+); D-Bus responds', log)
                        if not recovery:
                            raise RuntimeError(f'Plasma Shell recovery was not verified; see {serial}')
                        print(recovery[0], flush=True)
                    if args.firefox and 'FIREFOX_PROBE shell responsive' not in log:
                        raise RuntimeError(f'Firefox launch was not verified; see {serial}')
                    if args.firefox:
                        print('Firefox launched and Plasma Shell continued responding on D-Bus.', flush=True)
                    measurements = {}
                    print(f'{mode}: Wayland connected after {ready - start:.2f}s', flush=True)
                    for phase, values in samples:
                        frames, slow, worst, presented, failed, elapsed = map(int, values.split())
                        print(f'  {phase}: {frames} callbacks, {slow} gaps >50ms (max {worst}ms), '
                              f'{presented} presentations, {failed} failures, '
                              f'{elapsed} atomic flips ready after their original vblank', flush=True)
                        measurements[phase] = (presented, slow, worst)
                        if min(frames, presented) < 30 or failed:
                            raise RuntimeError(f'{mode} {phase} did not render reliably; see {serial}')
                    return ready - start, measurements
                time.sleep(0.2)
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    raise RuntimeError(f'{mode} Wayland boot failed; see {serial} and {host.name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--iso', type=Path, default=ROOT / 'avoryos-x86_64.iso')
    parser.add_argument('--disk', type=Path, default=ROOT / 'disk.img')
    parser.add_argument('--kernel', type=Path, help='override the kernel embedded in the ISO')
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--memory', default='2G', help='QEMU guest RAM (default: %(default)s)')
    parser.add_argument('--sddm', action='store_true', help='launch Plasma through SDDM and PAM')
    parser.add_argument('--firefox', action='store_true',
                        help='launch Firefox in systemd Plasma and check session-bus responsiveness')
    parser.add_argument('--shell-recovery', action='store_true',
                        help='test systemd Plasma Shell recovery using the stock service')
    parser.add_argument('--virgl', action='store_true', help='use the accelerated GPU configuration from make run')
    parser.add_argument('--display', default='egl-headless', help='QEMU display for --virgl')
    parser.add_argument('--desktop-devices', action='store_true',
                        help='include HDA audio and an isolated RTL8139 network')
    parser.add_argument('--pointer', choices=('usb-mouse', 'usb-tablet'), default='usb-mouse')
    parser.add_argument('--cpus', type=int, default=4, help='QEMU virtual CPUs')
    parser.add_argument('--timeout', type=float, default=180)
    args = parser.parse_args()
    if args.firefox and args.shell_recovery:
        parser.error('--firefox and --shell-recovery run separate probes')
    args.drag = args.sddm and args.virgl and not (args.shell_recovery or args.firefox)
    if args.shell_recovery or args.firefox:
        args.sddm = True

    build = ROOT / 'build'
    build.mkdir(exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix='wayland-boot-', dir=build))
    print(f'Boot logs: {out}', flush=True)
    try:
        disk = prepare_disk(args.disk, out, args.sddm, args.drag, args.shell_recovery, args.firefox)
        if args.shell_recovery or args.firefox:
            boot('systemd', disk, out, args)
            return
        rcs_start, rcs = boot('rcs', disk, out, args)
        systemd_start, systemd = boot('systemd', disk, out, args)
        if (any(systemd[phase][0] < rcs[phase][0] * 0.75 for phase in rcs)
                or systemd_start > rcs_start + 5):
            raise SystemExit('systemd Wayland throughput regressed relative to rcS')

        if args.drag:
            _, rcs_gaps, rcs_worst = rcs['drag']
            _, systemd_gaps, systemd_worst = systemd['drag']
            # Allow a few gaps from host scheduling, but catch repeated stalls
            # and isolated long freezes during the post-login window move.
            if systemd_gaps > rcs_gaps + 5 or systemd_worst > max(150, 2 * rcs_worst):
                raise SystemExit('systemd Wayland frame pacing regressed during window movement')
    finally:
        (out / 'root.img').unlink(missing_ok=True)


if __name__ == '__main__':
    main()
