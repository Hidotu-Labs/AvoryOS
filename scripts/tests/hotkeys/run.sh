#!/bin/sh
# Host test: ACPI hotkeys (kernel/src/acpi/hotkeys.c) on the real uACPI
# interpreter, with the fake devices of test_acpi_hotkeys_boot.py.
set -e
here=$(cd "$(dirname "$0")" && pwd)
kernel=$(cd "$here/../../../kernel" && pwd)
uacpi=$kernel/uacpi
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
san="-O1 -g -fsanitize=address,undefined"

PYTHONDONTWRITEBYTECODE=1 python3 "$here/../test_acpi_hotkeys_boot.py" --table "$out/hotkeys.aml"
cc -std=gnu11 $san -Wall -Wextra -Werror -c -I"$kernel/include" -I"$kernel/src" \
  -I"$kernel/limine-protocol/include" -I"$uacpi/include" \
  "$kernel/src/acpi/hotkeys.c" -o "$out/hotkeys.o"
cc -std=gnu17 $san -w -D_GNU_SOURCE -DUACPI_SIZED_FREES -DUACPI_KERNEL_INITIALIZATION \
  -I"$uacpi/include" -I"$uacpi/tests/runner" \
  "$here/hotkeys_test.c" "$uacpi/tests/runner/helpers.c" \
  "$uacpi/tests/runner/interface_impl.c" "$uacpi"/source/*.c "$out/hotkeys.o" \
  -lpthread -o "$out/hotkeys"
"$out/hotkeys" "$out/hotkeys.aml"
