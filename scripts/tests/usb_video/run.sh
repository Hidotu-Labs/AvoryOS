#!/bin/sh
# Run the camera descriptor parser and frame assembler on made-up camera data,
# and compare the V4L2 structures with this machine's <linux/videodev2.h>.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
usb=$here/../../../kernel/src/drivers/usb
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
sed 's|#include "../../lib/string.h"|#include <string.h>|' "$usb/uvc.c" > "$out/uvc.c"
cc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-sanitize-recover=undefined -I"$usb" \
  "$here/uvc_test.c" "$out/uvc.c" -o "$out/uvc_test"
"$out/uvc_test"

kernel=$here/../../../kernel
for hc in xhci ehci; do
  cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
    -fno-sanitize=alignment -no-pie -DTEST_$hc -Wl,--unresolved-symbols=ignore-all \
    -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
    -I"$kernel/limine-protocol/include" -I"$kernel/src/drivers/usb" \
    "$here/stream_test.c" "$usb"/usb_video*.c "$usb/uvc.c" "$usb/usb.c" "$usb/usb_topology.c" \
    -o "$out/stream_$hc" &
done
wait
for hc in xhci ehci; do
  ASAN_OPTIONS=detect_stack_use_after_return=0:detect_leaks=0 "$out/stream_$hc"
done
