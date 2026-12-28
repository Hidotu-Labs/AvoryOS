#!/usr/bin/env python3
"""Build and run the FAT host tests, checking every image with fsck.fat.

    run.py [--kernel DIR] [scenario ...]
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
SOURCES = ['fat', 'fat_dir', 'fat_lfn', 'fat_dir_insert', 'fat_file', 'fat_table', 'fat_lock',
           'fat12', 'fat16', 'fat32']
# kind -> (image bytes, mkfs.fat options)
IMAGES = {
    12: (4 << 20, ['-F12', '-s4', '-r64']),
    16: (32 << 20, ['-F16', '-s4', '-r64']),
    32: (40 << 20, ['-F32', '-s1']),
}
SCENARIOS = {
    'slack': (12, 16, 32), 'eio_create': (12, 16, 32),
    'eio_rmdir': (12, 16, 32), 'endmark': (12, 16, 32),
    'caserename': (12, 16), 'caserename_ok': (12, 16, 32),
    'unicode': (12, 16, 32), 'longname': (12, 16, 32),
    'cycle': (12, 16, 32), 'enospc': (12, 16, 32),
    'eio_dirent': (12, 16, 32), 'eio_link': (16, 32),
    'grow': (12, 16, 32), 'stress': (12, 16, 32), 'closing': (12, 16, 32), 'activefat': (32,),
    'limit': (32,),
}
# fsck.fat reads the garbage these two leave in places the format says to skip.
NO_FSCK = {'endmark', 'activefat'}


def build(kernel, out):
    exe = out / 'fat_host_test'
    subprocess.run(
        ['cc', '-O1', '-g', '-w', '-fno-builtin', '-fsanitize=address,undefined',
         '-fno-sanitize=alignment',
         *(f'-I{kernel / d}' for d in ('include', 'src', 'src/include')),
         str(HERE / 'fat_host_test.c'),
         *(str(kernel / 'src/fs/fat' / f'{s}.c') for s in SOURCES),
         '-o', str(exe)], check=True)
    return exe


def run_one(exe, out, name, kind):
    size, options = IMAGES[kind]
    if name == 'limit':
        size, options = 5 << 30, ['-F32', '-s128']
    image = out / f'{name}{kind}.img'
    with image.open('wb') as f:
        f.truncate(size)
    subprocess.run(['mkfs.fat', *options, str(image)], check=True,
                   stdout=subprocess.DEVNULL)
    if name == 'activefat':
        with image.open('r+b') as f:
            f.seek(40)
            f.write(b'\x81\x00')  # BPB_ExtFlags: no mirroring, FAT 1 active
    try:
        test = subprocess.run([str(exe), str(image), name],
                              capture_output=True, text=True, timeout=600)
        problems = []
        if test.returncode:
            problems.append((test.stdout + test.stderr).strip()[:1500]
                            or f'exit status {test.returncode}')
        fsck = subprocess.run(['fsck.fat', '-n', str(image)],
                              capture_output=True, text=True)
        if fsck.returncode and name not in NO_FSCK:
            problems.append('fsck.fat: ' + ' | '.join(
                fsck.stdout.strip().splitlines()[1:9]))
    finally:
        image.unlink()
    print(f'{"FAIL" if problems else "ok  "} FAT{kind} {name}')
    for problem in problems:
        print('     ' + problem.replace('\n', '\n     '))
    return not problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path,
                        default=HERE.parents[2] / 'kernel')
    parser.add_argument('scenarios', nargs='*', default=list(SCENARIOS))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='fat-host-') as tmp:
        out = Path(tmp)
        exe = build(args.kernel, out)
        results = [run_one(exe, out, name, kind)
                   for name in args.scenarios for kind in SCENARIOS[name]]
    print(f'{sum(results)}/{len(results)} passed')
    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
