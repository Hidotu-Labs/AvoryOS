#!/bin/sh
# Run the real UHCI and OHCI drivers against controller and device models.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for hc in uhci ohci; do
  cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
    -fno-sanitize=alignment -DUSB_HC_HOST_TEST -DTEST_$hc \
    -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
    -I"$kernel/limine-protocol/include" \
    "$here/usb_hc_test.c" -o "$out/$hc"
  "$out/$hc"
done
