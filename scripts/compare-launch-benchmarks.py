#!/usr/bin/env python3
"""Compare two bench_launch logs (baseline vs candidate).

Typical uses:
  * Linux (same laptop, same rootfs) vs AvoryOS: how far behind is each piece?
  * AvoryOS before vs after a kernel change: did it get faster?

Reads LATENCY / COLD / LDSO lines, prints a table sorted by the biggest
absolute loss, and flags tests that only exist (or only failed) on one side.
Metric is p50 by default; --metric mean|p90|cold picks another one.
"""
import argparse
import sys
from pathlib import Path


def fields(line):
    return dict(p.split('=', 1) for p in line.split()[1:] if '=' in p)


def read(path):
    lat, ldso, status, header = {}, {}, {}, ''
    for line in Path(path).read_text(errors='replace').splitlines():
        if line.startswith('LATENCY '):
            f = fields(line)
            lat.setdefault(f['name'], {}).update(f)
        elif line.startswith('COLD '):
            f = fields(line)
            lat.setdefault(f['name'], {})['cold'] = f['value']
        elif line.startswith('LDSO '):
            f = fields(line)
            ldso[f['name']] = f
        elif line.startswith('RESULT '):
            f = fields(line)
            status[f['name']] = f.get('status', '?')
        elif line.startswith('BENCH '):
            header = line
    return lat, ldso, status, header


def fmt(us):
    if us is None:
        return '-'
    return f'{us / 1000:.2f} ms' if us >= 1000 else f'{us:.2f} us'


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('baseline', type=Path)
    ap.add_argument('candidate', type=Path)
    ap.add_argument('--metric', default='p50', choices=['p50', 'mean', 'p90', 'p99', 'min', 'cold'])
    ap.add_argument('--section', help='only tests whose name starts with this (e.g. apps, ldso)')
    ap.add_argument('--sort', default='delta', choices=['delta', 'ratio', 'name'])
    args = ap.parse_args()

    a_lat, a_ldso, a_st, a_hdr = read(args.baseline)
    b_lat, b_ldso, b_st, b_hdr = read(args.candidate)
    print(f'baseline : {args.baseline}\n  {a_hdr}')
    print(f'candidate: {args.candidate}\n  {b_hdr}')
    print(f'metric   : {args.metric}  (ratio = candidate / baseline; >1 means candidate is slower)\n')

    rows, only = [], []
    for name in sorted(set(a_lat) | set(b_lat)):
        if args.section and not name.startswith(args.section):
            continue
        a = a_lat.get(name, {}).get(args.metric)
        b = b_lat.get(name, {}).get(args.metric)
        if a is None or b is None:
            side = 'candidate' if b is None else 'baseline'
            why = (b_st if b is None else a_st).get(name, 'not_run')
            only.append((name, side, why))
            continue
        a, b = float(a), float(b)
        rows.append((name, a, b, b - a, b / a if a > 0 else float('inf')))

    key = {'delta': lambda r: -r[3], 'ratio': lambda r: -r[4], 'name': lambda r: r[0]}[args.sort]
    rows.sort(key=key)
    w = max([len(r[0]) for r in rows] + [10])
    print(f'{"test":<{w}} {"baseline":>12} {"candidate":>12} {"delta":>12} {"ratio":>8}')
    for name, a, b, d, r in rows:
        sign = '+' if d >= 0 else '-'
        mark = '  <<' if r >= 1.5 and d >= 100 else ('  ok' if r <= 0.9 else '')
        print(f'{name:<{w}} {fmt(a):>12} {fmt(b):>12} {sign + fmt(abs(d)):>12} {r:>7.2f}x{mark}')

    common = sorted(set(a_ldso) & set(b_ldso))
    if common and (not args.section or 'ldso'.startswith(args.section) or args.section.startswith('ldso')):
        print('\nld.so self-reported (LD_DEBUG=statistics), ms:')
        print(f'{"binary":<34} {"startup":>15} {"relocation":>15} {"load objects":>15}')
        for n in common:
            x, y = a_ldso[n], b_ldso[n]
            cell = lambda k: f'{float(x[k]):.2f}->{float(y[k]):.2f}'
            print(f'{n:<34} {cell("startup_ms"):>15} {cell("reloc_ms"):>15} {cell("load_ms"):>15}')

    if only:
        print('\nonly comparable on one side:')
        for name, side, why in only:
            print(f'  {name}: no {args.metric} on {side} ({why})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
