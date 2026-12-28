#ifndef LIB_RECIP_H
#define LIB_RECIP_H

/* 64-bit division by a value that rarely changes, without the DIV
 * instruction. DIV takes up to 95 cycles on CPUs before Ice Lake, and the
 * kernel clock used to run it twice for each reading. */

#include <stdint.h>

/* A reciprocal made for a slightly different divisor is fine: recip_div()
 * notices and divides. */
static inline uint64_t recip_make(uint32_t divisor) {
  return divisor ? UINT64_MAX / divisor : 0;
}

/* n / divisor. The remainder goes to `rem`. */
static inline uint64_t recip_div(uint64_t n, uint64_t divisor, uint64_t recip,
                                 uint64_t *rem) {
  uint64_t q = (uint64_t)(((__uint128_t)n * recip) >> 64);
  uint64_t r = n - q * divisor;
  /* The estimate is right or one too low. */
  if (r >= divisor) {
    q++;
    r -= divisor;
  }
  /* The hint was made for another divisor: the clock was recalibrated. */
  if (__builtin_expect(r >= divisor, 0)) {
    q = n / divisor;
    r = n % divisor;
  }
  *rem = r;
  return q;
}

#endif
