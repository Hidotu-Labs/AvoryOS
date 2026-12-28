#!/bin/sh
# Race the batched wait-queue calls of poll() with wake-ups in threads.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
w=$kernel/src/sched/wait/wait.c
{
  sed -n '/^static inline void wq_unlink_entry/,/^}/p' "$w"
  for f in wait_queue_add wait_queue_remove wait_queue_add_batch \
           wait_queue_remove_batch wait_queue_wake_all wait_queue_wake_one; do
    sed -n "/^void $f(/,/^}/p" "$w"
  done
} > "$out/real.inc"
for san in thread address,undefined; do
  cc -O1 -g -w -pthread -fsanitize=$san -I"$out" "$here/wait_batch_host_test.c" -o "$out/test"
  timeout 60 "$out/test"
done
