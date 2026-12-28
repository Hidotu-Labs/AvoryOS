/* Checks the kernel's own memcpy/memmove against a byte-wise model for every
 * short length and overlap, plus the sizes around the bulk-copy switch. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

void *k_memcpy(void *d, const void *s, size_t n);
void *k_memmove(void *d, const void *s, size_t n);

#define BUF 9000
static uint8_t got[BUF], want[BUF], temp[BUF];
static unsigned long checks, failures;

static void check(int move, size_t to, size_t from, size_t n) {
  for (size_t i = 0; i < BUF; i++)
    got[i] = want[i] = (uint8_t)(i * 167 + (i >> 8) * 31 + 13);
  for (size_t i = 0; i < n; i++) temp[i] = want[from + i];
  for (size_t i = 0; i < n; i++) want[to + i] = temp[i];
  void *r = move ? k_memmove(got + to, got + from, n)
                 : k_memcpy(got + to, got + from, n);
  size_t bad = r == got + to ? BUF : 0;
  for (size_t i = 0; i < BUF && bad == BUF; i++)
    if (got[i] != want[i]) bad = i;
  checks++;
  if (r != got + to || bad != BUF) {
    if (failures++ < 5)
      printf("FAIL %s to=%zu from=%zu n=%zu at %zu\n",
             move ? "memmove" : "memcpy", to, from, n, bad);
  }
}

int main(void) {
  static const size_t large[] = {255, 511, 1024, 2047, 2048, 2049, 4095, 4096};
  static const size_t gaps[] = {1, 2, 7, 8, 9, 15, 16, 31, 32, 33, 63, 64, 65, 2047};
  for (size_t n = 0; n <= 140; n++)
    for (size_t gap = 0; gap <= n + 1; gap++) {
      check(1, 200, 200 + gap, n);
      check(1, 200 + gap, 200, n);
    }
  for (size_t i = 0; i < sizeof(large) / sizeof(*large); i++)
    for (size_t g = 0; g < sizeof(gaps) / sizeof(*gaps); g++) {
      check(1, 100, 100 + gaps[g], large[i]);
      check(1, 100 + gaps[g], 100, large[i]);
    }
  for (size_t n = 0; n <= 4200; n += n < 300 ? 1 : 37)
    check(0, 1 + n % 16, 4300 + n % 7, n);
  printf("%lu checks, %lu failures\n", checks, failures);
  return failures != 0;
}
