#!/bin/sh
# Compare the batched range unmap of vmm_unmap.c with a page-by-page model.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../../kernel/src/mm/vmm/vmm_unmap.c
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for f in 'static void unmap_range_keep_frames' 'void vmm_unmap_kernel_range' \
         'void vmm_unmap_user_range'; do
  sed -n "/^$f(/,/^}/p" "$src"
done > "$out/real.inc"
grep -q unmap_range_keep_frames "$out/real.inc"
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I"$out" "$here/range_unmap_host_test.c" -o "$out/test"
timeout 60 "$out/test"
