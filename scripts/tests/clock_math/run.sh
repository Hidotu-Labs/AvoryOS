#!/bin/sh
# The kernel clock and timer deadlines against plain division.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
t=$kernel/src/apic/lapic_timer.c
for f in 'static uint64_t monotonic_ms' 'static uint64_t monotonic_ns' \
         'static void lapic_timer_arm_local_ns'; do
  sed -n "/^$f(/,/^}/p" "$t"
done > "$out/real.inc"
gcc -O2 -Wall -Wextra -Werror -I"$out" -I"$kernel/src" \
  "$here/clock_math_host_test.c" -o "$out/test"
"$out/test"
