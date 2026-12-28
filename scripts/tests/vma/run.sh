#!/bin/sh
# Compare the real mapping tree with a plain page array over random operations.
# VMA_SRC can name another version of the vma sources.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -ffunction-sections -Wl,--gc-sections \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/src/mm" -I"$kernel/limine-protocol/include" \
  "$here/vma_host_test.c" ${VMA_SRC:-"$kernel"/src/mm/vma/vma.c "$kernel"/src/mm/vma/vma_query.c} -o "$out/vma"
timeout 120 "$out/vma"
