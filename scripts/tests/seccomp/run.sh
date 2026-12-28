#!/bin/sh
# Run the real system call filter code against an uncached reference.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/seccomp_host_test.c" \
  -o "$out/test"
ASAN_OPTIONS=detect_leaks=0 "$out/test"
