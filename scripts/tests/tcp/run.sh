#!/bin/sh
# Run the real TCP code over a loopback queue whose order the test controls.
# TCP_SRC and IPV6_SRC can name other versions of the two files.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -ffunction-sections -Wl,--gc-sections \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/tcp_host_test.c" ${TCP_SRC:-"$kernel"/src/net/tcp*.c} \
  "${IPV6_SRC:-$kernel/src/net/ipv6.c}" "$kernel/src/lib/rbtree.c" -o "$out/tcp"
failed=0
for t in early_data early_fin backlog half_close time_wait refused ipv6 ipv6_refused timeouts announce; do
  ASAN_OPTIONS=detect_leaks=0 "$out/tcp" "$t" || failed=1
done
exit $failed
