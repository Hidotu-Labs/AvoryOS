#!/bin/sh
# Host tests: ACPI battery package decoding, and the EC region handler from
# uacpi_host.c run against a model controller. KERNEL_SRC selects another tree.
set -e
here=$(cd "$(dirname "$0")" && pwd)
kernel=$(cd "$here/../../../kernel" && pwd)
src=${KERNEL_SRC:-$kernel/src}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags="-std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined"

cc $flags -I"$kernel/include" -I"$kernel/src/acpi" \
  "$here/battery_parse_test.c" -o "$out/parse"
"$out/parse"

# The handler lives in a file full of kernel dependencies: test the exact text.
sed -n '/^#define ACPI_EC_CMD_READ /,/^static uacpi_iteration_decision acpi_ec_find_cb/p' \
  "$src/acpi/uacpi_host.c" | sed '$d' > "$out/ec_handler.inc"
grep -q acpi_ec_region_handler "$out/ec_handler.inc"
cc $flags -Wno-unused-variable -I"$out" -I"$kernel/uacpi/include" \
  "$here/ec_region_test.c" -o "$out/ec"
"$out/ec"
