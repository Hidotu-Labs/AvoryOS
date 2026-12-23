#!/bin/sh
# Build and run the CPU power policy test on the host.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I"$here/../../../kernel/src" "$here/cpu_power_policy_test.c" -o "$out/test"
"$out/test"
