#!/bin/sh
# Run the real HDA driver against a controller model. The driver's register
# accessors are redirected to the model; everything else is compiled as is.
# Pass another copy of hda.c as the first argument to test it instead.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
driver=${1:-$kernel/src/drivers/audio/hda.c}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
sed -E \
  -e 's/return \*\(volatile uint([0-9]+)_t \*\)\(hda_base \+ (.*)\);/return model_read(\2, \1 \/ 8);/' \
  -e 's/\*\(volatile uint([0-9]+)_t \*\)\(hda_base \+ (.*)\) = val;/model_write(\2, val, \1 \/ 8);/' \
  "$driver" > "$out/hda_driver.c"
cc -O1 -g -w -fno-builtin -fsanitize=address,undefined \
  -fno-sanitize=alignment -I"$out" -I"$kernel/src/drivers/audio" \
  -I"$kernel/include" -I"$kernel/src" -I"$kernel/src/include" \
  -I"$kernel/limine-protocol/include" \
  "$here/hda_test.c" -o "$out/hda_test"
"$out/hda_test"
