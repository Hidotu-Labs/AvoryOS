#!/bin/sh
# Host test: the timerfd section of kernel/src/syscalls/io/sys_aio.c, with a
# fake clock, against a plain list of timers.
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../../kernel/src
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
sed -n '/^static inline bool aio_is_nonblock/,/^}/p' "$src/syscalls/io/sys_aio_internal.h" > "$out/timerfd.inc"
grep -q aio_is_nonblock "$out/timerfd.inc"
awk '/^\/\/ timerfd$/{p=1} p' "$src/syscalls/io/sys_aio.c" >> "$out/timerfd.inc"
grep -q 'void timerfd_tick' "$out/timerfd.inc"
cc -std=gnu11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -I"$out" -I"$src/lib" \
  "$here/timerfd_test.c" "$src/lib/rbtree.c" -o "$out/test"
"$out/test"
