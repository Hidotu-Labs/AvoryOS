#!/bin/sh
# Run the real zram/swap code over user-space page tables and a fake disk.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -pthread \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/swap_host_test.c" "$kernel/src/mm/zram/zram.c" \
  "$kernel/src/mm/zram/zram_swapoff.c" \
  "$kernel/src/mm/zram/store.c" "$kernel/src/mm/zram/lz4.c" -o "$out/swap"
for t in roundtrip diskonly fork protection nomem signal priority errors \
         sparse late header ioerror stress vdso reject_rw pcid_flush \
         lz4_roundtrip; do
  "$out/swap" "$t"
done
