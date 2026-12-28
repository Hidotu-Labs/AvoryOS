#!/bin/sh
# Clock page of 32-bit programs: same answers as the 64-bit one, loadable by
# libc, and right against the host's clock. Needs 32-bit libc files.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
sys=$here/../../../kernel/src/syscalls
make -s -C "$here/../../../kernel" src/syscalls/vdso32.so
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
gcc -O2 -w -m64 -I"$sys" "$here/clock_math.c" -o "$out/math64"
gcc -O2 -w -m32 -mno-sse -I"$sys" "$here/clock_math.c" -o "$out/math32"
python3 - >"$out/in" <<'PY'
import random
random.seed(7)
for n in range(60000):
    khz = random.choice([2394000, random.randrange(800000, 6000000)])
    hz, boot = khz * 1000, random.getrandbits(random.choice([1, 33, 50]))
    mono = random.choice([0, random.getrandbits(50), 999999999])
    kind = n % 5
    if kind == 0: d = random.randrange(0, 5000)
    elif kind == 1: d = random.randrange(1, 10**6) * hz + random.randrange(-3, 4)
    elif kind == 2: d = -random.randrange(1, 1000)       # another CPU's TSC is behind
    elif kind == 3: d = random.randrange(0, hz * 86400 * 365)
    else: d = random.randrange(0, hz * 3600)
    print(boot, khz, random.randrange(0, 2**31 - 10**8), hz, 2**84 // hz + 1, 20,
          (10**9 << 32) // hz, (10**6 << 32) // hz, 1, mono, mono // 10**9,
          mono % 10**9, max(boot + d, 0))
PY
"$out/math64" <"$out/in" >"$out/64" & "$out/math32" <"$out/in" >"$out/32"
wait
cmp "$out/64" "$out/32"
python3 - "$out/in" "$out/32" <<'PY'
import sys
# Against the kernel's own monotonic_ns().
n = 0
for i, o in zip(open(sys.argv[1]), open(sys.argv[2])):
    v, o = list(map(int, i.split())), list(map(int, o.split()))
    e = max(v[12] - v[0], 0)
    want = v[9] + e // v[1] * 10**6 + e % v[1] * 10**6 // v[1]
    got = o[4] * 10**9 + o[5]
    assert abs(want - got) <= 2, (v, want, got)
    assert o[1] == o[4] + v[2] and o[2] == o[5]
    n += 1
print(f"PASS clock maths, {n} cases")
PY
gcc -O1 -w -m32 "$here/clock_page.c" -ldl -o "$out/page"
base=$(readelf -W --dyn-syms "$sys/vdso32.so" | awk '/__vdso_time/ {print $2}')
"$out/page" "$sys/vdso32.so" "$base"
