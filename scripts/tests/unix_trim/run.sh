#!/bin/sh
# Run the real idle trim of AF_UNIX receive rings against senders and readers.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
io=$kernel/src/socket/unix
hdr=$kernel/include/ascension/socket/af_unix_internal.h
{
  sed -n '/^static inline size_t unix_round_pow2/,/^}/p' "$hdr"
  sed -n '/^static inline size_t unix_ring_append/,/^}/p' "$hdr"
  sed -n '/^static inline size_t unix_ring_consume/,/^}/p' "$hdr"
  sed -n '/^bool unix_ensure_recv_buf/,/^}/p' "$io/af_unix_io.c"
  sed -n '/^size_t unix_trim_idle_buffers/,/^}/p' "$io/af_unix_io.c"
} > "$out/real.inc"
for san in address,undefined thread; do
  cc -O1 -g -w -pthread -fsanitize=$san -I"$out" "$here/trim_host_test.c" -o "$out/test"
  "$out/test"
done
