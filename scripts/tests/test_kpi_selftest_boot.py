#!/usr/bin/env python3
"""The kernel's own tests: page tables, and the Linux driver layer with its
locks, preemption count, sleeps, wake-ups, work queues, RCU and fences."""
import re
import shutil
import subprocess
import threading
import time

from boot_probe import ROOT, run_probe

SERIAL = ROOT / 'build/kpi-selftest-boot/serial.log'

# The self-tests end, or time out, before init starts.
FIRMWARE = ROOT / 'build/firmware/lib/firmware'
MANIFEST = ROOT / 'build/firmware/kpi_fw_manifest.h'
LARGE = 20 << 20

INIT = r'''
#include <stdio.h>
#include <sys/reboot.h>
#include <unistd.h>
int main(void) { puts("KPI_SELFTEST_BOOT: PASS"); fflush(stdout); sleep(1); reboot(RB_POWER_OFF); for (;;) pause(); }
'''


def firmware():
    """The files the firmware test reads, and those too large for the disk."""
    entries = re.findall(r'\{"([^"]+)", (\d+)u', MANIFEST.read_text()) if MANIFEST.exists() else []
    return ([n for n, size in entries if int(size) <= LARGE],
            {n for n, size in entries if int(size) > LARGE})


def add_firmware(root):
    target = root / 'lib/firmware'
    (target / 'test_fw.bin').write_bytes(bytes((i * 7 + 3) & 0xff for i in range(4096)))
    for name in firmware()[0]:
        (target / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(FIRMWARE / name, target / name)


def stop_on_panic(process, _):
    def watch():
        while process.poll() is None:
            time.sleep(1)
            if SERIAL.exists() and b'report complete - direct' in SERIAL.read_bytes():
                process.terminate()
    threading.Thread(target=watch, daemon=True).start()


def report(log):
    """Problem lines and the number of passed driver-layer tests."""
    log = re.sub(r'\x1b\[[0-9;]*m', '', log)
    bad = re.findall(r'^.*(?:\[ *FAIL *\] LinuxKPI|TEST\] FAIL|\[PANIC\]|self-tests timed out).*$', log, re.M)
    # Files left off the disk must be reported missing, and nothing else.
    absent = firmware()[1]
    expected = [line for line in bad
                if (m := re.search(r'fw (\S+) \(-2\)', line)) and m[1] in absent]
    bad = [line for line in bad if line not in expected]
    if len(expected) == len(absent):
        bad = [line for line in bad if f'fw suite had {len(absent)} failure(s)' not in line]
    return bad, len(re.findall(r'\[ *OK *\] LinuxKPI', log))


if __name__ == '__main__':
    SERIAL.unlink(missing_ok=True)
    error = None
    try:
        run_probe('kpi-selftest-boot', INIT, 'KPI_SELFTEST_BOOT: PASS', timeout=150,
                  setup=add_firmware,
                  started=stop_on_panic,
                  # Part of the memory above 4 GB, as on a laptop with 4 GB.
                  qemu_args=('-machine', 'max-ram-below-4g=512M'), memory='1200M',
                  kernel_cmdline='kpi_amdgpu=0 boot_selftest=1 init=/bin/probe-init')
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        error = e
    bad, passed = report(SERIAL.read_text(errors='replace') if SERIAL.exists() else '')
    print('\n'.join(line.strip()[:200] for line in bad))
    if bad or error:
        raise SystemExit(f'FAIL, {passed} driver-layer tests passed; {error or ""} log: {SERIAL}')
    print(f'PASS, {passed} driver-layer tests ({len(firmware()[1])} large firmware files not tested)')
