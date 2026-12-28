#!/bin/sh
# Host test for the user memory access routines. See uaccess_test.c.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../../../kernel
dir=${1:-$root/src/arch/x86_64}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for name in uaccess.inc uaccess.asm uaccess_string.asm; do
  sed -e 's/^\( *\)stac$/\1inc dword [rel window]/' \
      -e 's/^\( *\)clac$/\1dec dword [rel window]/' \
      -e 's/^%define RFLAGS_AC .*/%define RFLAGS_AC 0x200000/' \
      -e 's/^extern cpu_has_smap_flag$/&\nextern window/' \
      -e "s#src/arch/x86_64/uaccess.inc#$out/uaccess.inc#" "$dir/$name" >"$out/$name"
done
nasm -f elf64 "$out/uaccess.asm" -o "$out/uaccess.o"
nasm -f elf64 "$out/uaccess_string.asm" -o "$out/uaccess_string.o"
${CC:-gcc} -O1 -Wall -Wextra -no-pie "$here/uaccess_test.c" "$out/uaccess.o" "$out/uaccess_string.o" -o "$out/test" 2>&1 |
  grep -v "GNU-stack\|deprecated\|relocation" || true
"$out/test"
