#!/bin/sh
# How often a memory-limited group is measured (fs/cgroup_mem_credit.h).
set -e
cd "$(dirname "$0")/../../.."
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
gcc -O1 -g -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all \
  -Ikernel/include scripts/tests/cgroup_mem/credit_host_test.c -o "$t/test"
"$t/test"
