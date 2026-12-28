#!/bin/sh
# Run the real mremap page mover over page tables built in user memory.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -I"$kernel/include" -I"$kernel/src" \
  -I"$kernel/src/include" -I"$kernel/limine-protocol/include" \
  "$here/mremap_host_test.c" "$kernel/src/mm/vmm/vmm_move.c" -o "$out/mremap"
ASAN_OPTIONS=detect_leaks=0 "$out/mremap"
