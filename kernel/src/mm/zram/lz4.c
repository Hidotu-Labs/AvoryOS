#include "lz4.h"
#include "lib/string.h"
#include <stdint.h>

static inline uint32_t word(const uint8_t *p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}
static int extension(uint8_t *out, size_t cap, size_t *at, size_t n) {
  while (n >= 255) {
    if (*at >= cap)
      return -1;
    out[(*at)++] = 255;
    n -= 255;
  }
  if (*at >= cap)
    return -1;
  out[(*at)++] = (uint8_t)n;
  return 0;
}
size_t zram_lz4_compress(const void *src, size_t n, void *dst, size_t cap) {
  if (!src || !dst || !n || n > 65535)
    return 0;
  const uint8_t *in = src;
  uint8_t *out = dst;
  uint16_t table[2048] = {0};
  size_t pos = 0, anchor = 0, at = 0, search = 1u << 6;
  while (pos + 12 <= n) {
    unsigned h = (word(in + pos) * 2654435761u) >> 21;
    uint16_t old = table[h];
    table[h] = (uint16_t)(pos + 1);
    size_t ref = old ? (size_t)old - 1 : pos;
    if (!old || ref >= pos || word(in + ref) != word(in + pos)) {
      pos += search++ >> 6;
      continue;
    }
    search = 1u << 6;
    size_t match = 4;
    while (pos + match + 8 <= n - 5) {
      uint64_t a, b;
      memcpy(&a, in + ref + match, 8);
      memcpy(&b, in + pos + match, 8);
      if (a != b)
        break;
      match += 8;
    }
    while (pos + match < n - 5 && in[ref + match] == in[pos + match])
      match++;
    size_t literal = pos - anchor, extra = match - 4;
    if (at >= cap)
      return 0;
    out[at++] = (uint8_t)((literal < 15 ? literal : 15) << 4) |
                (uint8_t)(extra < 15 ? extra : 15);
    if (literal >= 15 && extension(out, cap, &at, literal - 15))
      return 0;
    if (literal > cap - at)
      return 0;
    memcpy(out + at, in + anchor, literal);
    at += literal;
    if (cap - at < 2)
      return 0;
    size_t distance = pos - ref;
    out[at++] = (uint8_t)distance;
    out[at++] = (uint8_t)(distance >> 8);
    if (extra >= 15 && extension(out, cap, &at, extra - 15))
      return 0;
    pos += match;
    anchor = pos;
  }
  size_t literal = n - anchor;
  if (at >= cap)
    return 0;
  out[at++] = (uint8_t)((literal < 15 ? literal : 15) << 4);
  if (literal >= 15 && extension(out, cap, &at, literal - 15))
    return 0;
  if (literal > cap - at)
    return 0;
  memcpy(out + at, in + anchor, literal);
  return at + literal;
}
/* Copy a back-reference: `match` bytes at dp, sourced `distance` bytes
 * earlier.  Overlapping matches (distance < match) repeat a period of
 * `distance` bytes, so copy one period and then double the valid prefix with
 * non-overlapping memcpy calls.  The prefix length stays a multiple of
 * `distance`, which keeps the repeat aligned.  Byte-at-a-time copying here
 * dominated decode time on zero-filled and repetitive disk regions. */
static void match_copy(uint8_t *dp, size_t distance, size_t match) {
  if (distance >= match) {
    memcpy(dp, dp - distance, match);
    return;
  }
  memcpy(dp, dp - distance, distance);
  size_t len = distance;
  while (len < match) {
    size_t chunk = match - len < len ? match - len : len;
    memcpy(dp + len, dp, chunk);
    len += chunk;
  }
}

static int length(const uint8_t *in, size_t n, size_t *at, size_t *value) {
  uint8_t b;
  do {
    if (*at >= n)
      return -1;
    b = in[(*at)++];
    if (*value > (size_t)-1 - b)
      return -1;
    *value += b;
  } while (b == 255);
  return 0;
}
int zram_lz4_decompress_partial(const void *src, size_t n, void *dst,
                                size_t capacity, size_t *out_len) {
  if (!src || !dst || !n)
    return -1;
  const uint8_t *in = src;
  uint8_t *out = dst;
  size_t at = 0, done = 0;
  while (at < n) {
    uint8_t token = in[at++];
    size_t literal = token >> 4;
    if (literal == 15 && length(in, n, &at, &literal))
      return -1;
    if (literal > n - at || literal > capacity - done)
      return -1;
    memcpy(out + done, in + at, literal);
    done += literal;
    at += literal;
    if (at == n) {
      if (out_len)
        *out_len = done;
      return 0;
    }
    if (n - at < 2)
      return -1;
    size_t distance = in[at] | (size_t)in[at + 1] << 8;
    at += 2;
    if (!distance || distance > done)
      return -1;
    size_t match = (token & 15) + 4;
    if ((token & 15) == 15 && length(in, n, &at, &match))
      return -1;
    if (match > capacity - done)
      return -1;
    match_copy(out + done, distance, match);
    done += match;
  }
  return -1;
}

int zram_lz4_decompress(const void *src, size_t n, void *dst, size_t expected) {
  size_t done = 0;
  if (zram_lz4_decompress_partial(src, n, dst, expected, &done) != 0)
    return -1;
  return done == expected ? 0 : -1;
}
