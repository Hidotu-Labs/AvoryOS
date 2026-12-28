#!/bin/sh
# The LinuxKPI preemption count, taken by every driver spinlock.
set -e
cd "$(dirname "$0")/../../.."
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
gcc -O2 -Wall -Wextra -Werror -iquote kernel/linuxkpi/include -idirafter kernel/linuxkpi/include \
  scripts/tests/preempt_count/preempt_count_host_test.c -o "$t/test" -lpthread
"$t/test"
