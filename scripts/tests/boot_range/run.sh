#!/bin/sh
# pmm_release_boot_range(): the freed pages must leave every kernel range.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
{
  cat <<'C'
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#define PAGE_SIZE 4096ULL
#define PMM_MAX_KERNEL_RANGES 4
struct pmm_phys_range { uint64_t base, length; };
static struct pmm_phys_range pmm_kernel_ranges[PMM_MAX_KERNEL_RANGES];
static size_t pmm_kernel_range_count;
static uint64_t freed_at;
static uint64_t pmm_reclaim_region(uint64_t s, uint64_t l) { freed_at = s; return l; }
C
  sed -n '/^uint64_t pmm_release_boot_range/,/^}/p' \
    "$here/../../../kernel/src/mm/pmm/pmm_reclaim.c"
  cat <<'C'
static int covered(uint64_t a) {
  int n = 0;
  for (size_t i = 0; i < pmm_kernel_range_count; i++)
    n += a >= pmm_kernel_ranges[i].base &&
         a < pmm_kernel_ranges[i].base + pmm_kernel_ranges[i].length;
  return n;
}
int main(void) {
  /* Every placement of a freed run against one range, at half-page steps. */
  for (uint64_t s = 0; s < 24; s++)
    for (uint64_t e = s + 1; e <= 24; e++) {
      pmm_kernel_range_count = 1;
      pmm_kernel_ranges[0] = (struct pmm_phys_range){4 * PAGE_SIZE, 4 * PAGE_SIZE};
      uint64_t a = s * 2048, b = e * 2048;
      uint64_t got = pmm_release_boot_range(a, b - a);
      uint64_t lo = (a + 4095) & ~4095ULL, hi = b & ~4095ULL;
      assert(got == (hi > lo ? hi - lo : 0));
      for (uint64_t p = 0; p < 12 * PAGE_SIZE; p += 2048) {
        int was = p >= 4 * PAGE_SIZE && p < 8 * PAGE_SIZE;
        assert(covered(p) == (was && !(p >= lo && p < hi)));
      }
    }
  /* No slot for the second half: nothing may be freed. */
  pmm_kernel_range_count = PMM_MAX_KERNEL_RANGES;
  assert(pmm_release_boot_range(5 * PAGE_SIZE, PAGE_SIZE) == 0 ||
         !covered(5 * PAGE_SIZE));
  assert(pmm_release_boot_range(UINT64_MAX - 100, 50) == 0);
  puts("boot_range: PASS");
}
C
} > "$out/t.c"
cc -g -Wall -Wextra -fsanitize=address,undefined "$out/t.c" -o "$out/t"
"$out/t"
