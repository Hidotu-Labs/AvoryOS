/* Imported Linux callers share the native kernel random source. */
#include <linux/random.h>

extern void csprng_get_bytes(void *buffer, size_t length);

void get_random_bytes(void *buffer, size_t length) {
  csprng_get_bytes(buffer, length);
}

u16 get_random_u16(void) {
  u16 value;
  get_random_bytes(&value, sizeof(value));
  return value;
}

u32 get_random_u32(void) {
  u32 value;
  get_random_bytes(&value, sizeof(value));
  return value;
}

u64 get_random_u64(void) {
  u64 value;
  get_random_bytes(&value, sizeof(value));
  return value;
}

u32 __get_random_u32_below(u32 limit) {
  if (!limit)
    return 0;

  /* Reject the incomplete interval before reducing modulo the limit. */
  u32 threshold = -limit % limit;
  u32 value;
  do {
    value = get_random_u32();
  } while (value < threshold);
  return value % limit;
}
