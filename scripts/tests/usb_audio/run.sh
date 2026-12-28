#!/bin/sh
# Run the real USB audio driver against a host controller model that plays one
# packet per millisecond. Pass another copy of the usb directory to test it instead.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
driver=${1:-$kernel/src/drivers/usb}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for f in usb_audio_internal.h usb_audio.c usb_audio_stream.c; do
  sed -E 's|#include "(usb_audio\|usb\|xhci)\.h"|#include "drivers/usb/\1.h"|; s|#include "\.\./\.\./|#include "|; s|#include "\.\./|#include "drivers/|' \
    "$driver/$f" > "$out/$f"
done
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -I"$out" \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/usb_audio_test.c" -o "$out/usb_audio_test"
"$out/usb_audio_test"
