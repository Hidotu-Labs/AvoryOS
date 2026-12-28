#!/bin/sh
# Run the kernel's memcpy/memmove on the host. Pass another string.c to test it.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
source=${1:-$kernel/src/lib/string.c}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cp "$source" "$out/string.c"
cp "$kernel/src/lib/string.h" "$kernel/src/lib/string_internal.h" "$out/"
cc -O2 -w -fno-pie -fno-stack-protector -ffreestanding -fno-builtin -I"$kernel/include" -I"$kernel/src" \
  -c "$out/string.c" -o "$out/string.o"
objcopy --redefine-sym memcpy=k_memcpy --redefine-sym memmove=k_memmove \
  --keep-global-symbol=k_memcpy --keep-global-symbol=k_memmove "$out/string.o"
cc -O1 -g -no-pie -static "$here/string_test.c" "$out/string.o" -o "$out/string_test" \
  -Wl,--unresolved-symbols=ignore-all
"$out/string_test"
