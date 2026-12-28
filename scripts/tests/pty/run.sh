#!/bin/sh
# Check that the real pty code announces every change of readiness.
# PTY_SRC can name another version of the pty sources.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -ffunction-sections -Wl,--gc-sections \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/src/drivers" -I"$kernel/limine-protocol/include" \
  "$here/pty_host_test.c" ${PTY_SRC:-"$kernel"/src/drivers/pty*.c} -o "$out/pty"
ASAN_OPTIONS=detect_leaks=0 timeout 60 "$out/pty"
