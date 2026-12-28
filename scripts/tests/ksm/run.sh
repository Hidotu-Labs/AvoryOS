#!/bin/sh
# Run the real page merger over page tables in user memory.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
sed -n '/^bool vmm_pte_can_refault/,/^}/p' "$kernel/src/mm/vmm/vmm_clone.c" \
  > "$out/refault.inc"
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment \
  -I"$out" -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/ksm_host_test.c" "$kernel/src/mm/ksm/ksm.c" \
  "$kernel/src/mm/vmm/vmm_file_reclaim.c" -o "$out/test"
# The test never frees its fake processes.
ASAN_OPTIONS=detect_leaks=0 "$out/test"
