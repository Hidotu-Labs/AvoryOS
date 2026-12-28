#!/bin/sh
# Run the real cold file page sweep over page tables in user memory.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
# The rule for droppable entries is the kernel's own, cut out of vmm_clone.c.
sed -n '/^bool vmm_pte_can_refault/,/^}/p' "$kernel/src/mm/vmm/vmm_clone.c" \
  > "$out/refault.inc"
grep -q vmm_pte_can_refault "$out/refault.inc"
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -pthread \
  -I"$out" -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/file_reclaim_host_test.c" "$kernel/src/mm/vmm/vmm_file_reclaim.c" \
  -o "$out/test"
# The test never frees its fake processes.
ASAN_OPTIONS=detect_leaks=0 "$out/test"
