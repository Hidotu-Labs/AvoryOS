"""Boot Cinnamon through SDDM on a private copy of the make run rootfs."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

from boot_probe import ROOT
from test_wayland_boot import copy_root_partition, inject, qmp_connection


def prepare_disk(source, out, trace_portal, stall_user_dirs, invoke_launcher, blocking_user_dirs):
    disk = out / 'root.img'
    copy_root_partition(source, disk)

    def install_text(destination, content, mode=None):
        file = out / Path(destination).name
        file.write_text(content)
        inject(disk, file, destination, mode)

    early_path = '/usr/bin/avory-early-init'
    early = subprocess.check_output(['debugfs', '-R', f'cat {early_path}', disk], text=True)
    shebang, body = early.split('\n', 1)
    install_text(early_path, f'{shebang}\nchmod a+w /dev/kmsg\n{body}', '0100755')
    install_text('/bin/avory-login', '#!/bin/sh\nexec /usr/bin/sddm\n', '0100755')
    install_text('/etc/sddm.conf.d/99-avory-boot-test.conf',
                 '[Autologin]\nUser=avory\nSession=cinnamon.desktop\n')
    install_text('/usr/share/xsessions/cinnamon.desktop',
                 '[Desktop Entry]\nName=Cinnamon\nType=XSession\n'
                 'Exec=/usr/local/bin/cinnamon-terminal-probe'
                 + (' --invoke-launcher\n' if invoke_launcher else '\n'))
    inject(disk, Path(__file__).with_name('cinnamon_terminal_guest.sh').resolve(),
           '/usr/local/bin/cinnamon-terminal-probe', '0100755')
    directories = '/etc/systemd/user/xdg-user-dirs.service.d'
    subprocess.run(['debugfs', '-w', '-R', f'mkdir {directories}', disk],
                   check=True, capture_output=True)
    if blocking_user_dirs:
        install_text(f'{directories}/avoryos.conf', '[Service]\nType=oneshot\n')
    else:
        inject(disk, ROOT / 'config/systemd/xdg-user-dirs-background.conf',
               f'{directories}/avoryos.conf')
    if stall_user_dirs:
        install_text(f'{directories}/99-terminal-probe.conf',
                     '[Service]\nExecStart=\nExecStart=/usr/bin/sleep 120\n')
    if trace_portal:
        desktop = '/usr/share/applications/org.x.velocitty.desktop'
        entry = subprocess.check_output(['debugfs', '-R', f'cat {desktop}', disk], text=True)
        install_text(desktop, entry.replace('Exec=velocitty\n',
                                           'Exec=/usr/local/bin/terminal-probe-velocitty\n', 1))
        install_text('/usr/local/bin/terminal-probe-velocitty',
                     '#!/bin/sh\n'
                     'echo "taskbar launcher invoked" >> /tmp/terminal-probe-velocitty.log\n'
                     'exec env G_DBUS_DEBUG=message velocitty >> /tmp/terminal-probe-velocitty.log 2>&1\n',
                     '0100755')
        for service in ('xdg-desktop-portal', 'xdg-document-portal',
                        'xdg-desktop-portal-gtk', 'xdg-desktop-portal-xapp'):
            directory = f'/etc/systemd/user/{service}.service.d'
            subprocess.run(['debugfs', '-w', '-R', f'mkdir {directory}', disk],
                           check=True, capture_output=True)
            debug = ' G_DBUS_DEBUG=message' if service == 'xdg-desktop-portal' else ''
            install_text(f'{directory}/99-terminal-probe.conf',
                         f'[Service]\nEnvironment=G_MESSAGES_DEBUG=all{debug}\n'
                         f'StandardOutput=append:/tmp/terminal-probe-{service}.log\n'
                         'StandardError=inherit\n')
    return disk


def boot(args, out, disk):
    config = out / 'limine.conf'
    config.write_text('timeout: 0\n/Cinnamon terminal boot test\n'
                      '    protocol: limine\n    path: boot():/boot/kernel\n'
                      '    cmdline: root=/dev/nvme0n1 init=/usr/lib/systemd/systemd '
                      'systemd.unit=multi-user.target systemd.log_target=console plymouth.enable=0\n'
                      '    resolution: 1280x800\n')
    iso = out / 'boot.iso'
    serial = out / 'serial.log'
    qmp = out / 'qmp.sock'
    with (out / 'host.log').open('wb') as host:
        image = ['xorriso', '-indev', str(args.iso), '-outdev', str(iso),
                 '-return_with', 'FAILURE', '32', '-map', str(config), '/boot/limine/limine.conf']
        if args.kernel:
            kernel = out / 'kernel'
            subprocess.run(['strip', '--strip-all', '-o', kernel, args.kernel], check=True)
            image.extend(['-map', str(kernel), '/boot/kernel'])
        subprocess.run([*image, '-boot_image', 'any', 'replay'],
                       stdout=host, stderr=host, check=True)
        command = [os.environ.get('AVORY_TEST_QEMU', 'qemu-system-x86_64'),
                   '-M', 'q35', '-accel', args.accel, '-cpu', 'host' if args.accel == 'kvm' else 'max',
                   '-smp', '4', '-m', '3G', '-drive',
                   f'if=pflash,format=raw,file={ROOT}/edk2-ovmf/ovmf-code-x86_64.fd,readonly=on',
                   '-cdrom', str(iso), '-boot', 'd', '-drive',
                   f'file={disk},format=raw,if=none,id=root,snapshot=on',
                   '-device', 'nvme,serial=cinnamon-test,drive=root', '-vga', 'none',
                   '-device', 'virtio-vga', '-display', 'none', '-nic', 'none',
                   '-device', 'qemu-xhci,id=xhci', '-device', 'usb-tablet,bus=xhci.0',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-serial', f'file:{serial}', '-monitor', 'none', '-no-reboot']
        serial.touch()
        vm = subprocess.Popen(command, stdout=host, stderr=host)
        events = {}
        try:
            deadline = time.monotonic() + args.timeout
            with serial.open('r', errors='replace') as log:
                pending = ''
                while vm.poll() is None and time.monotonic() < deadline:
                    chunk = log.readline()
                    if not chunk:
                        time.sleep(0.1)
                        continue
                    pending += chunk
                    if not pending.endswith('\n'):
                        continue
                    match = re.search(r'CINNAMON_TERMINAL ([\d.]+) (.+)', pending)
                    pending = ''
                    if not match:
                        continue
                    print(match[0], flush=True)
                    events[match[2]] = float(match[1])
                    if match[2].startswith('taskbar position '):
                        x, y = map(int, match[2].split()[-2:])
                        with qmp_connection(qmp) as request:
                            request('input-send-event', events=[
                                {'type': 'abs', 'data': {'axis': 'x', 'value': x * 32767 // 1279}},
                                {'type': 'abs', 'data': {'axis': 'y', 'value': y * 32767 // 799}},
                            ])
                    if match[2] == 'taskbar press':
                        with qmp_connection(qmp) as request:
                            for down in (True, False):
                                request('input-send-event', events=[
                                    {'type': 'btn', 'data': {'button': 'left', 'down': down}},
                                ])
                                time.sleep(0.12)
                    if match[2].startswith('failed '):
                        break
                    if match[2] == 'done':
                        return events
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    raise RuntimeError(f'Cinnamon boot probe did not finish. See {serial} and {host.name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, default=ROOT / 'disk.img')
    parser.add_argument('--iso', type=Path, default=ROOT / 'avoryos-x86_64.iso')
    parser.add_argument('--kernel', type=Path, help='override the kernel embedded in the ISO')
    parser.add_argument('--trace-portal', action='store_true', help='capture portal service debug output')
    parser.add_argument('--stall-user-dirs', action='store_true',
                        help='simulate a stalled directory update on the private test disk')
    parser.add_argument('--blocking-user-dirs', action='store_true',
                        help='diagnose the original foreground directory update')
    parser.add_argument('--invoke-launcher', action='store_true',
                        help='call the taskbar launch handler directly to isolate input delivery')
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--timeout', type=float, default=180)
    parser.add_argument('--max-launch', type=float, default=10)
    args = parser.parse_args()
    out = Path(tempfile.mkdtemp(prefix='cinnamon-terminal-', dir=ROOT / 'build'))
    print(f'Boot logs: {out}', flush=True)
    try:
        disk = prepare_disk(args.disk, out, args.trace_portal, args.stall_user_dirs,
                            args.invoke_launcher, args.blocking_user_dirs)
        events = boot(args, out, disk)
    finally:
        (out / 'root.img').unlink(missing_ok=True)
    slow = False
    for terminal in ('velocitty', 'xfce4-terminal'):
        window = events.get(f'{terminal} window')
        start = 'taskbar launcher invoked' if terminal == 'velocitty' else f'{terminal} launch'
        if window is None or start not in events:
            print(f'{terminal} did not map a window')
            slow = True
        else:
            elapsed = max(0, window - events[start])
            print(f'{terminal} window mapped in {elapsed:.2f}s')
            slow |= elapsed > args.max_launch
    # The PTY control is diagnostic. The regression is time to map a window
    # and whether the document portal can identify its FUSE mount.
    required = ('session bus round trip ok', 'document mount device ok')
    return int(slow or any(event not in events for event in required))


if __name__ == '__main__':
    raise SystemExit(main())
