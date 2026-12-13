#!/usr/bin/env python3
"""Repeatable bench_launch runner for an AI agent (or a human) doing speed work.

One command per iteration: build -> boot AvoryOS headless on a THROWAWAY copy of
the disk -> run bench_launch inside -> pull the log -> compare -> record history.

AGENT WORKFLOW
--------------
  # once: Linux baseline on this machine, same rootfs as the guest (no QEMU)
  scripts/bench-launch-loop.py linux

  # every iteration (after editing kernel code):
  make -C kernel                                    # or let --build do it
  scripts/bench-launch-loop.py avory --build --label "readdir-batching"

  # quick iteration on just the areas you are working on:
  scripts/bench-launch-loop.py avory --sections parallel kernel --quick

  # how did a metric move over all runs?
  scripts/bench-launch-loop.py history
  scripts/bench-launch-loop.py history --tests kernel.readdir_usr_lib

  # explicit A/B of two runs (paths or run ids from `history`)
  scripts/bench-launch-loop.py compare last~1 last

Each `avory` run prints a short machine-readable block at the end:
  VERDICT run=<id> status=ok|bench_error|boot_failed regressions=N improvements=N
  REGRESSION name=... prev_us=... now_us=... ratio=...
  KEY name=... now_us=... linux_us=... vs_linux=...x vs_prev=...x
Exit codes: 0 ok, 1 bench errors, 2 boot/collect failure, 3 regressions with
--fail-on-regression, 4 setup problem.

SAFETY
------
* Never opens the real disk.img for writing: it is reflink-copied (btrfs, so
  instant and copy-on-write) into build/bench-launch/work/, and only the copy
  is edited (debugfs -w) and booted. Safe while `make run` is open.
* Boots with init=/usr/local/sbin/bench-launch-init (no systemd, no desktop):
  mounts proc/sys/dev/tmp, runs bench_launch, writes the log to the copy,
  syncs and powers off. Output is read back with debugfs, so kernel log spam
  on the serial console cannot corrupt it.
* Results: build/bench-launch/runs/<id>/{bench.log,serial.log,meta.json};
  history in build/bench-launch/history.csv.
"""
import argparse
import csv
import datetime as dt
import fcntl
import json
import os
import re
import shutil
import statistics
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/bench-launch'
RUNS = BASE / 'runs'
WORK = BASE / 'work'
HISTORY = BASE / 'history.csv'
LINUX_LOG = BASE / 'linux.log'
GLIBC_CC = ROOT / 'toolchain/x86_64-linux-glibc/bin/x86_64-linux-gcc'
GUEST_INIT = '/usr/local/sbin/bench-launch-init'
GUEST_BENCH = '/usr/local/bin/bench_launch'
GUEST_OUT = '/root/bench_launch.out'
GUEST_ARGS = '/etc/bench-launch.args'
GUEST_DUMP = '/etc/bench-launch.dump'

# The scorecard: what the speed work is judged on (see avoryos-vs-linux.txt).
KEY_TESTS = [
    'parallel.concurrent_x8.gsettings_get',
    'parallel.concurrent_x8.self_dyn',
    'parallel.concurrent_x8.python3',
    'parallel.concurrent_x8.tiny_static',
    'kernel.readdir_usr_lib',
    'kernel.readdir_usr_share_applications',
    'apps.python3',
    'apps.python3_import_gi',
    'apps.python3_gtk',
    'apps.fc_match',
    'kernel.ldso_map.libLLVM-23.so',
    'kernel.vfork_exit_wait',
    'kernel.posix_spawn_tiny',
    'ldso.self_dyn_spawn_to_main',
    'dlopen.now.libgtk-3.so.0',
    'dlopen.now.libGLX_mesa.so.0',
    'apps.cinnamon_version',
]
# A change only counts as a regression/improvement past both thresholds:
# run-to-run noise on a VM is ~5-10% and sub-microsecond tests are jittery.
REL_THRESHOLD = 0.10
ABS_THRESHOLD_US = 2.0

INIT_C = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void say(const char *m) {
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (fd >= 0) { (void)!write(fd, m, strlen(m)); close(fd); }
}
static void off(void) { sync(); say("BENCH_LAUNCH_INIT: POWEROFF\n"); reboot(RB_POWER_OFF); for (;;) pause(); }

int main(void) {
    mkdir("/proc", 0555); mkdir("/sys", 0555); mkdir("/dev", 0755); mkdir("/tmp", 01777); mkdir("/run", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
    mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777");
    mount("tmpfs", "/run", "tmpfs", 0, "mode=0755");
    say("BENCH_LAUNCH_INIT: START\n");

    char *argv[64]; int argc = 0; static char buf[4096];
    argv[argc++] = "bench_launch";
    int afd = open("@ARGS@", O_RDONLY);
    if (afd >= 0) {
        ssize_t n = read(afd, buf, sizeof(buf) - 1); close(afd);
        if (n > 0) { buf[n] = 0; for (char *t = strtok(buf, " \n"); t && argc < 63; t = strtok(0, " \n")) argv[argc++] = t; }
    }
    argv[argc] = 0;
    char *envp[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin",
                    "HOME=/root", "LANG=C.UTF-8", "TMPDIR=/tmp", "TERM=dumb", 0};

    int out = open("@OUT@", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { say("BENCH_LAUNCH_INIT: FAIL open output\n"); off(); }
    /* Optional probe: "reset <path>" lines are written to before the bench,
     * other lines are files appended to the log after it (--proc-dump). */
    static char dl[2048]; int dn = 0;
    int dfd = open("@DUMP@", O_RDONLY);
    if (dfd >= 0) { dn = read(dfd, dl, sizeof(dl) - 1); close(dfd); if (dn < 0) dn = 0; }
    dl[dn] = 0;
    for (char *s = dl, *e; *s; s = e + (*e ? 1 : 0)) {
        e = strchr(s, '\n'); if (!e) e = s + strlen(s);
        if (!strncmp(s, "reset ", 6)) {
            char pth[256]; snprintf(pth, sizeof(pth), "%.*s", (int)(e - s - 6), s + 6);
            int r = open(pth, O_WRONLY); if (r >= 0) { (void)!write(r, "0\n", 2); close(r); }
        }
    }
    pid_t p = fork();
    if (!p) {
        dup2(out, 1); dup2(out, 2);
        execve("@BENCH@", argv, envp);
        dprintf(1, "BENCH_LAUNCH_INIT: exec failed errno=%d\n", errno);
        _exit(127);
    }
    int st = 0;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) ;
    char m[96];
    snprintf(m, sizeof(m), "BENCH_LAUNCH_INIT: EXIT status=0x%x\n", st);
    (void)!write(out, m, strlen(m));
    for (char *s = dl, *e; *s; s = e + (*e ? 1 : 0)) {
        e = strchr(s, '\n'); if (!e) e = s + strlen(s);
        if (e == s || !strncmp(s, "reset ", 6)) continue;
        char pth[256]; snprintf(pth, sizeof(pth), "%.*s", (int)(e - s), s);
        dprintf(out, "PROCDUMP BEGIN %s\n", pth);
        int f = open(pth, O_RDONLY);
        if (f >= 0) { static char b[65536]; ssize_t n; while ((n = read(f, b, sizeof(b))) > 0) (void)!write(out, b, n); close(f); }
        dprintf(out, "PROCDUMP END %s\n", pth);
    }
    fsync(out); close(out);
    say(m);
    off();
    return 0;
}
'''


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------
def log(msg):
    print(f'[bench-loop] {msg}', flush=True)


def run(cmd, **kw):
    kw.setdefault('check', True)
    return subprocess.run([str(c) for c in cmd], **kw)


def git_info():
    def g(*a):
        r = subprocess.run(['git', *a], cwd=ROOT, capture_output=True, text=True)
        return r.stdout.strip()
    diff = g('diff', 'HEAD', '--stat', '--', 'kernel', 'userland/benchmarks')
    return {'rev': g('rev-parse', '--short', 'HEAD'), 'branch': g('rev-parse', '--abbrev-ref', 'HEAD'),
            'dirty_files': len([l for l in diff.splitlines() if '|' in l])}


def gpt_first_partition_offset(disk):
    """Byte offset of GPT partition 1 (disk.img uses 1 MiB, but don't assume)."""
    with open(disk, 'rb') as f:
        f.seek(512)
        hdr = f.read(92)
        if hdr[:8] != b'EFI PART':
            return 1048576
        entries_lba, = struct.unpack_from('<Q', hdr, 72)
        f.seek(entries_lba * 512)
        entry = f.read(128)
        first_lba, = struct.unpack_from('<Q', entry, 32)
        return first_lba * 512 if first_lba else 1048576


def parse_log(path):
    """{name: {p50, mean, ...}} from LATENCY/COLD lines, plus errors list."""
    lat, errors, done = {}, [], None
    for line in Path(path).read_text(errors='replace').splitlines():
        if line.startswith(('LATENCY ', 'COLD ')):
            f = dict(p.split('=', 1) for p in line.split()[1:] if '=' in p)
            if 'name' not in f:
                continue
            d = lat.setdefault(f['name'], {})
            if line.startswith('COLD '):
                d['cold'] = f.get('value')
            else:
                d.update(f)
        elif line.startswith('RESULT ') and 'status=ERROR' in line:
            errors.append(line)
        elif line.startswith('DONE '):
            done = line
    out = {}
    for name, f in lat.items():
        vals = {}
        for k in ('p50', 'mean', 'p90', 'cold'):
            try:
                vals[k] = float(f[k])
            except (KeyError, TypeError, ValueError):
                pass
        if vals:
            out[name] = vals
    return out, errors, done


def runs_sorted():
    if not RUNS.is_dir():
        return []
    return sorted((p for p in RUNS.iterdir() if (p / 'bench.log').is_file()), key=lambda p: p.name)


def resolve_run(ref):
    """'last', 'last~2', a run id, a run dir, or a log file -> bench.log path."""
    if ref == 'linux':
        return LINUX_LOG
    m = re.fullmatch(r'last(?:~(\d+))?', ref)
    if m:
        runs = runs_sorted()
        i = len(runs) - 1 - int(m.group(1) or 0)
        if i < 0:
            raise SystemExit(f'no run for {ref}')
        return runs[i] / 'bench.log'
    p = Path(ref)
    if p.is_dir():
        return p / 'bench.log'
    if p.is_file():
        return p
    if (RUNS / ref / 'bench.log').is_file():
        return RUNS / ref / 'bench.log'
    raise SystemExit(f'unknown run/log: {ref}')


# --------------------------------------------------------------------------
# build + guest image preparation
# --------------------------------------------------------------------------
def build(args):
    if args.build:
        log('building kernel (make -C kernel) ...')
        run(['make', '-C', ROOT / 'kernel', f'-j{os.cpu_count()}'], stdout=subprocess.DEVNULL)
    log('building userland/bench_launch.elf ...')
    run(['make', '-C', ROOT, 'userland/bench_launch.elf'], stdout=subprocess.DEVNULL)


def prepare_disk(args, work):
    src = Path(args.disk).resolve()
    disk = work / 'disk.img'
    if disk.exists():
        disk.unlink()
    log(f'reflink copy {src} -> {disk}')
    r = run(['cp', '--reflink=always', src, disk], check=False,
            stderr=subprocess.PIPE, text=True)
    if r.returncode:
        if not args.allow_full_copy:
            raise SystemExit(f'reflink copy failed ({r.stderr.strip()}); '
                             'pass --allow-full-copy to do a slow full copy')
        run(['cp', '--sparse=always', src, disk])
    off = gpt_first_partition_offset(disk)
    fs = f'{disk}?offset={off}'
    # The source may be mid-write under a running VM: repair the copy first.
    r = run(['e2fsck', '-fy', fs], check=False, capture_output=True, text=True)
    if r.returncode >= 4:
        raise SystemExit(f'e2fsck on the copy failed ({r.returncode}):\n{r.stdout[-2000:]}')

    init_c = (INIT_C.replace('@ARGS@', GUEST_ARGS).replace('@OUT@', GUEST_OUT)
              .replace('@BENCH@', GUEST_BENCH).replace('@DUMP@', GUEST_DUMP))
    (work / 'init.c').write_text(init_c)
    run([GLIBC_CC, '-O2', '-Wall', f'--sysroot={ROOT}/build/arch/rootfs',
         f'-Wl,-T,{ROOT}/config/userland-link.ld', work / 'init.c', '-o', work / 'init'])
    bench_args = list(args.sections or ['all'])
    if args.quick:
        bench_args.append('--quick')
    if args.cold:
        bench_args.append('--cold')
    if args.samples:
        bench_args += ['-n', str(args.samples)]
    (work / 'args').write_text(' '.join(bench_args) + '\n')
    dump = ['reset /proc/sysprof', '/proc/sysprof', '/proc/tlbstats', '/proc/stat'] + list(args.proc_dump or []) \
        if args.proc_dump is not None else []
    (work / 'dump').write_text('\n'.join(dump) + '\n')

    cmds = [
        'mkdir /usr/local', 'mkdir /usr/local/bin', 'mkdir /usr/local/sbin', 'mkdir /root',
        f'rm {GUEST_INIT}', f'write {work / "init"} {GUEST_INIT}',
        f'set_inode_field {GUEST_INIT} mode 0100755',
        f'rm {GUEST_BENCH}', f'write {args.bench_elf or ROOT / "userland/bench_launch.elf"} {GUEST_BENCH}',
        f'set_inode_field {GUEST_BENCH} mode 0100755',
        f'rm {GUEST_ARGS}', f'write {work / "args"} {GUEST_ARGS}',
        f'rm {GUEST_OUT}',
        f'rm {GUEST_DUMP}', f'write {work / "dump"} {GUEST_DUMP}',
    ]
    run(['debugfs', '-w', '-f', '-', fs], input='\n'.join(cmds) + '\n', text=True,
        capture_output=True)
    return disk, fs


def prepare_iso(args, work):
    kernel = Path(args.kernel).resolve()
    if not kernel.is_file():
        raise SystemExit(f'kernel not found: {kernel} (make -C kernel, or --build)')
    src_iso = ROOT / 'avoryos-x86_64.iso'
    boot = work / 'iso-root'
    shutil.rmtree(boot, ignore_errors=True)
    run(['xorriso', '-osirrox', 'on', '-indev', src_iso, '-extract', '/', boot],
        capture_output=True)
    for d, _, files in os.walk(boot):
        os.chmod(d, 0o755)
        for n in files:
            os.chmod(Path(d) / n, 0o644)
    cmdline = f'init={GUEST_INIT} {args.cmdline}'.strip()
    (boot / 'boot/limine/limine.conf').write_text(
        'timeout: 0\n/bench_launch\n    protocol: limine\n'
        '    path: boot():/boot/kernel\n'
        f'    cmdline: {cmdline}\n    resolution: 1280x800\n')
    shutil.copy2(kernel, boot / 'boot/kernel')
    run(['strip', '--strip-all', boot / 'boot/kernel'])
    iso = work / 'boot.iso'
    run(['xorriso', '-as', 'mkisofs', '-R', '-r', '-J', '-b', 'boot/limine/limine-bios-cd.bin',
         '-no-emul-boot', '-boot-load-size', '4', '-boot-info-table',
         '--efi-boot', 'boot/limine/limine-uefi-cd.bin', '-efi-boot-part', '--efi-boot-image',
         '--protective-msdos-label', boot, '-o', iso], capture_output=True)
    run([ROOT / 'limine/limine', 'bios-install', iso], capture_output=True)
    return iso


def qemu_cmd(args, disk, iso, serial):
    q = os.environ.get('AVORY_TEST_QEMU', 'qemu-system-x86_64')
    return [q, '-M', 'q35', '-cpu', 'host', '-accel', 'kvm', '-smp', str(args.smp), '-m', args.mem,
            '-drive', f'if=pflash,unit=0,format=raw,file={ROOT}/edk2-ovmf/ovmf-code-x86_64.fd,readonly=on',
            '-cdrom', str(iso), '-boot', 'd',
            '-drive', f'file={disk},format=raw,if=none,id=nvme0',
            '-device', 'nvme,serial=avoryos0,drive=nvme0,max_ioqpairs=1,ioeventfd=on',
            '-nic', 'none', '-vga', 'none', '-device', 'virtio-vga,addr=06.0',
            '-display', 'none', '-serial', f'file:{serial}', '-monitor', 'none', '-no-reboot']


def boot_once(args, work, run_dir, idx):
    disk, fs = prepare_disk(args, work)
    iso = prepare_iso(args, work)
    serial = run_dir / (f'serial.{idx}.log' if args.repeat > 1 else 'serial.log')
    cmd = qemu_cmd(args, disk, iso, serial)
    (run_dir / 'qemu-cmd.txt').write_text(' '.join(cmd) + '\n')
    if args.dry_run:
        log('dry run, would boot:\n  ' + ' '.join(cmd))
        return None
    log(f'booting (timeout {args.timeout}s, serial -> {serial}) ...')
    t0 = time.time()
    with open(run_dir / 'qemu.out', 'ab') as qout:
        p = subprocess.Popen(cmd, stdout=qout, stderr=qout)
        try:
            p.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
            log(f'TIMEOUT after {args.timeout}s')
    log(f'guest finished in {time.time() - t0:.0f}s (qemu exit {p.returncode})')
    out = run_dir / (f'bench.{idx}.log' if args.repeat > 1 else 'bench.log')
    r = run(['debugfs', '-R', f'dump {GUEST_OUT} {out}', fs], check=False, capture_output=True)
    if not out.is_file() or out.stat().st_size == 0:
        # fall back to whatever made it onto the serial console
        text = serial.read_text(errors='replace') if serial.is_file() else ''
        lines = [l for l in text.splitlines() if l.startswith(('BENCH ', 'LATENCY ', 'COLD ', 'LDSO ', 'RESULT ', 'DONE '))]
        if not lines:
            return None
        log('log file missing on disk; using serial fallback (may be partial)')
        out.write_text('\n'.join(lines) + '\n')
    return out


def merge_repeats(logs, dest):
    """Median-of-p50 across repeated boots into one LATENCY log."""
    per = {}
    header, done = '', ''
    for lp in logs:
        parsed, _, d = parse_log(lp)
        for name, v in parsed.items():
            for k, x in v.items():
                per.setdefault(name, {}).setdefault(k, []).append(x)
        text = Path(lp).read_text(errors='replace')
        header = header or next((l for l in text.splitlines() if l.startswith('BENCH ')), '')
        done = d or done
    with open(dest, 'w') as f:
        f.write(f'{header} merged_runs={len(logs)}\n')
        for lp in logs:
            for l in Path(lp).read_text(errors='replace').splitlines():
                if l.startswith('RESULT ') and 'status=ERROR' in l:
                    f.write(l + '\n')
        for name, v in sorted(per.items()):
            parts = ' '.join(f'{k}={statistics.median(x):.3f}' for k, x in v.items() if k != 'cold')
            f.write(f'LATENCY name={name} unit=us {parts}\n')
            if 'cold' in v:
                f.write(f'COLD name={name} unit=us value={statistics.median(v["cold"]):.3f}\n')
        if done:
            f.write(done + '\n')


# --------------------------------------------------------------------------
# reporting
# --------------------------------------------------------------------------
def fmt(us):
    if us is None:
        return '-'
    return f'{us / 1000:.2f}ms' if us >= 1000 else f'{us:.2f}us'


def diff(prev, now):
    regs, imps = [], []
    for name, v in now.items():
        a, b = prev.get(name, {}).get('p50'), v.get('p50')
        if a is None or b is None or a <= 0:
            continue
        if abs(b - a) < ABS_THRESHOLD_US:
            continue
        r = b / a
        if r > 1 + REL_THRESHOLD:
            regs.append((name, a, b, r))
        elif r < 1 - REL_THRESHOLD:
            imps.append((name, a, b, r))
    regs.sort(key=lambda x: -(x[2] - x[1]))
    imps.sort(key=lambda x: (x[2] - x[1]))
    return regs, imps


def append_history(run_id, meta, parsed):
    new = not HISTORY.exists()
    with open(HISTORY, 'a', newline='') as f:
        w = csv.writer(f)
        if new:
            w.writerow(['run', 'label', 'git_rev', 'dirty_files', 'test', 'p50_us', 'mean_us', 'cold_us'])
        for name, v in sorted(parsed.items()):
            w.writerow([run_id, meta.get('label', ''), meta['git']['rev'], meta['git']['dirty_files'],
                        name, v.get('p50', ''), v.get('mean', ''), v.get('cold', '')])


def report(run_id, log_path, prev_path, status, fail_on_regression):
    now, errors, done = parse_log(log_path)
    prev = parse_log(prev_path)[0] if prev_path else {}
    linux = parse_log(LINUX_LOG)[0] if LINUX_LOG.is_file() else {}
    regs, imps = diff(prev, now) if prev else ([], [])
    print()
    print(f'run      : {run_id}  ({log_path})')
    print(f'previous : {prev_path or "-"}')
    print(f'linux    : {LINUX_LOG if linux else "- (run: bench-launch-loop.py linux)"}')
    if done:
        print(f'guest    : {done}')
    print(f'\n{"key test":<44} {"now":>10} {"prev":>10} {"linux":>10} {"vs prev":>8} {"vs linux":>9}')
    for name in KEY_TESTS:
        n = now.get(name, {}).get('p50')
        if n is None:
            continue
        p = prev.get(name, {}).get('p50')
        l = linux.get(name, {}).get('p50')
        vp = f'{n / p:.2f}x' if p else '-'
        vl = f'{n / l:.2f}x' if l else '-'
        print(f'{name:<44} {fmt(n):>10} {fmt(p):>10} {fmt(l):>10} {vp:>8} {vl:>9}')
    print()
    if errors:
        status = 'bench_error' if status == 'ok' else status
    print(f'VERDICT run={run_id} status={status} errors={len(errors)} '
          f'regressions={len(regs)} improvements={len(imps)} '
          f'threshold=+-{int(REL_THRESHOLD * 100)}%&{ABS_THRESHOLD_US}us')
    for e in errors[:20]:
        print(f'ERROR {e}')
    for name, a, b, r in regs[:25]:
        print(f'REGRESSION name={name} prev_us={a:.3f} now_us={b:.3f} ratio={r:.2f}')
    for name, a, b, r in imps[:25]:
        print(f'IMPROVEMENT name={name} prev_us={a:.3f} now_us={b:.3f} ratio={r:.2f}')
    for name in KEY_TESTS:
        n = now.get(name, {}).get('p50')
        if n is None:
            continue
        p, l = prev.get(name, {}).get('p50'), linux.get(name, {}).get('p50')
        print(f'KEY name={name} now_us={n:.3f} linux_us={l if l is not None else "na"} '
              f'vs_linux={f"{n / l:.2f}" if l else "na"}x vs_prev={f"{n / p:.2f}" if p else "na"}x')
    if status == 'boot_failed':
        return 2
    if errors:
        return 1
    if regs and fail_on_regression:
        return 3
    return 0


# --------------------------------------------------------------------------
# subcommands
# --------------------------------------------------------------------------
def cmd_avory(args):
    if not Path('/dev/kvm').exists():
        raise SystemExit('no /dev/kvm')
    BASE.mkdir(parents=True, exist_ok=True)
    WORK.mkdir(parents=True, exist_ok=True)
    lock = open(BASE / '.lock', 'a')
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit('another bench-launch-loop run is in progress')
    build(args)
    prev = runs_sorted()
    prev_path = (resolve_run(args.against) if args.against else
                 (prev[-1] / 'bench.log' if prev else None))
    stamp = dt.datetime.now().strftime('%Y%m%d-%H%M%S')
    label = re.sub(r'[^A-Za-z0-9_.-]+', '-', args.label or '').strip('-')
    run_id = f'{stamp}-{label}' if label else stamp
    run_dir = RUNS / run_id
    run_dir.mkdir(parents=True)
    meta = {'run': run_id, 'label': args.label or '', 'git': git_info(), 'disk': str(args.disk),
            'kernel': str(args.kernel), 'sections': args.sections or ['all'], 'quick': args.quick,
            'cold': args.cold, 'samples': args.samples, 'repeat': args.repeat, 'smp': args.smp,
            'mem': args.mem, 'cmdline': args.cmdline, 'started': stamp}
    logs = []
    try:
        for i in range(args.repeat):
            if args.repeat > 1:
                log(f'--- boot {i + 1}/{args.repeat} ---')
            out = boot_once(args, WORK, run_dir, i)
            if args.dry_run:
                shutil.rmtree(run_dir)
                return 0
            if out:
                logs.append(out)
    except BaseException:
        # setup failed before anything booted: leave no empty run behind
        if not any(run_dir.glob('serial*.log')):
            shutil.rmtree(run_dir, ignore_errors=True)
        raise
    if not args.keep_work:
        (WORK / 'disk.img').unlink(missing_ok=True)
    if not logs:
        (run_dir / 'meta.json').write_text(json.dumps({**meta, 'status': 'boot_failed'}, indent=2))
        print(f'VERDICT run={run_id} status=boot_failed see={run_dir}/serial*.log')
        return 2
    final = run_dir / 'bench.log'
    if args.repeat > 1:
        merge_repeats(logs, final)
    meta['status'] = 'ok'
    (run_dir / 'meta.json').write_text(json.dumps(meta, indent=2))
    append_history(run_id, meta, parse_log(final)[0])
    return report(run_id, final, prev_path, 'ok', args.fail_on_regression)


def cmd_linux(args):
    rootfs = Path(args.rootfs).resolve()
    BASE.mkdir(parents=True, exist_ok=True)
    run(['make', '-C', ROOT, 'userland/bench_launch.elf'], stdout=subprocess.DEVNULL)
    bench = ROOT / 'userland/bench_launch.elf'
    bargs = ' '.join(list(args.sections or ['all']) + (['--quick'] if args.quick else []) +
                     (['-n', str(args.samples)] if args.samples else []) + (['--cold'] if args.cold else []))
    script = (f'set -e; R={rootfs}; mount --rbind /dev $R/dev; '
              f'mount -t proc proc $R/proc 2>/dev/null || mount --rbind /proc $R/proc; '
              f'mount -t tmpfs tmpfs $R/tmp; cp {bench} $R/tmp/bench_launch; '
              f'chroot $R /tmp/bench_launch {bargs}')
    # --cold needs real root for drop_caches; otherwise a user namespace is enough.
    cmd = (['sudo', 'unshare', '-m', '--propagation', 'private', 'sh', '-c', script] if args.cold else
           ['unshare', '-rm', '--propagation', 'private', 'sh', '-c', script])
    out = Path(args.output) if args.output else LINUX_LOG
    log(f'Linux baseline in chroot {rootfs} -> {out}')
    with open(out, 'w') as f:
        r = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT)
    _, errors, done = parse_log(out)
    print(done or f'no DONE line (exit {r.returncode}); see {out}')
    for e in errors:
        print('ERROR', e)
    return 0 if r.returncode == 0 else 1


def cmd_compare(args):
    a, b = resolve_run(args.a), resolve_run(args.b)
    extra = ['--section', args.section] if args.section else []
    return subprocess.run([sys.executable, ROOT / 'scripts/compare-launch-benchmarks.py',
                           str(a), str(b), '--metric', args.metric, *extra]).returncode


def cmd_history(args):
    if not HISTORY.is_file():
        raise SystemExit('no history yet')
    rows = list(csv.DictReader(open(HISTORY)))
    tests = args.tests or KEY_TESTS
    runs = []
    for r in rows:
        if r['run'] not in [x[0] for x in runs]:
            runs.append((r['run'], r['label'], r['git_rev']))
    runs = runs[-args.last:]
    val = {(r['run'], r['test']): r['p50_us'] for r in rows}
    linux = parse_log(LINUX_LOG)[0] if LINUX_LOG.is_file() else {}
    print(f'{"run":<34} {"label":<22} ' + ' '.join(f'{"#" + str(i + 1):>10}' for i in range(len(tests))))
    if linux:
        print(f'{"linux baseline":<34} {"":<22} ' +
              ' '.join(f'{fmt(linux.get(t, {}).get("p50")):>10}' for t in tests))
    for rid, label, rev in runs:
        cells = []
        for t in tests:
            v = val.get((rid, t))
            cells.append(f'{fmt(float(v)) if v else "-":>10}')
        print(f'{rid:<34} {label[:22]:<22} ' + ' '.join(cells))
    print()
    for i, t in enumerate(tests):
        print(f'  #{i + 1:<3} {t}')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)

    a = sub.add_parser('avory', help='boot a throwaway AvoryOS copy and run bench_launch')
    a.add_argument('--build', action='store_true', help='make -C kernel first (bench is always rebuilt)')
    a.add_argument('--disk', default=str(ROOT / 'disk.img'),
                   help='source image (reflink-copied, never written). build/minimal/disk.img = Cinnamon')
    a.add_argument('--kernel', default=str(ROOT / 'kernel/bin-x86_64/kernel'))
    a.add_argument('--sections', nargs='+', choices=['all', 'kernel', 'ldso', 'dlopen', 'apps', 'parallel'])
    a.add_argument('--quick', action='store_true', help='bench_launch --quick (fast smoke iteration)')
    a.add_argument('--cold', action='store_true', help='bench_launch --cold (drop caches per test)')
    a.add_argument('-n', '--samples', type=int, help='samples per app/dlopen test (default 10)')
    a.add_argument('--repeat', type=int, default=1, help='boot N times, record median of p50s')
    a.add_argument('--label', help='short name for this run (what you changed)')
    a.add_argument('--against', help='compare to this run instead of the previous one (id/last~N/path)')
    a.add_argument('--fail-on-regression', action='store_true', help='exit 3 on regressions')
    a.add_argument('--smp', type=int, default=8)
    a.add_argument('--mem', default='4G')
    a.add_argument('--cmdline', default='quiet', help='extra kernel cmdline (init= is added)')
    a.add_argument('--timeout', type=int, default=600)
    a.add_argument('--allow-full-copy', action='store_true', help='if reflink fails, copy the whole image')
    a.add_argument('--keep-work', action='store_true', help='keep the throwaway disk copy afterwards')
    a.add_argument('--bench-elf', help='probe: boot this static binary instead of bench_launch '
                                       '(gets the same args; its stdout becomes bench.log)')
    a.add_argument('--proc-dump', nargs='*', metavar='FILE',
                   help='probe: reset /proc/sysprof before the bench and append /proc/sysprof, '
                        '/proc/tlbstats, /proc/stat (+FILEs) to bench.log afterwards')
    a.add_argument('--dry-run', action='store_true', help='prepare everything, print the QEMU command, do not boot')
    a.set_defaults(fn=cmd_avory)

    l = sub.add_parser('linux', help='Linux baseline: chroot the guest rootfs on this host')
    l.add_argument('--rootfs', default=str(ROOT / 'build/arch/rootfs'),
                   help='build/minimal/rootfs for the Cinnamon image')
    l.add_argument('--sections', nargs='+', choices=['all', 'kernel', 'ldso', 'dlopen', 'apps', 'parallel'])
    l.add_argument('--quick', action='store_true')
    l.add_argument('--cold', action='store_true', help='needs sudo (drop_caches)')
    l.add_argument('-n', '--samples', type=int)
    l.add_argument('--output', help=f'default {LINUX_LOG}')
    l.set_defaults(fn=cmd_linux)

    c = sub.add_parser('compare', help='diff two runs (ids, last, last~N, linux, or log paths)')
    c.add_argument('a')
    c.add_argument('b')
    c.add_argument('--metric', default='p50', choices=['p50', 'mean', 'p90', 'cold'])
    c.add_argument('--section')
    c.set_defaults(fn=cmd_compare)

    h = sub.add_parser('history', help='key metrics across recorded runs')
    h.add_argument('--tests', nargs='+')
    h.add_argument('--last', type=int, default=20)
    h.set_defaults(fn=cmd_history)

    args = ap.parse_args()
    try:
        sys.exit(args.fn(args))
    except subprocess.CalledProcessError as e:
        err = e.stderr.decode(errors='replace') if isinstance(e.stderr, bytes) else (e.stderr or '')
        print(f'SETUP_FAILED cmd={" ".join(map(str, e.cmd))[:300]} rc={e.returncode}\n{err[-2000:]}')
        sys.exit(4)


if __name__ == '__main__':
    main()
