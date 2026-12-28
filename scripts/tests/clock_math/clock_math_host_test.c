#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>
#include "lib/recip.h"

struct cpu_info { uint64_t timer_deadline_ns, timer_deadline_ms; };
static uint64_t tsc_freq_khz, tsc_khz_recip, boot_tsc, boot_mono_ms, boot_mono_ns;
static uint64_t fake_tsc, armed;
static bool use_tsc_deadline = true;
static uint32_t ticks_per_ms;
static uint64_t rdtsc(void) { return fake_tsc; }
static uint64_t tsc_get_freq_khz(void) { return tsc_freq_khz; }
#define IA32_TSC_DEADLINE 0
#define LAPIC_LVT_TIMER 0
#define LAPIC_TIMER_INIT 0
#define LAPIC_TIMER_ONESHOT 0
#define LAPIC_TIMER_VECTOR 0
#define wrmsr(r, v) ((void)(r), armed = (v))
#define lapic_write(r, v) ((void)(r), (void)(v))
#include "real.inc"

static uint64_t seed = 88172645463325252ULL;
static uint64_t rnd(void) {
  seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
  return seed;
}
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: khz %lu tsc %lu\n", \
    __LINE__, tsc_freq_khz, fake_tsc); exit(1); } } while (0)

int main(void) {
  static const uint32_t rates[] = {1, 1000, 100000, 2394560, 2400000, 3800000, 100000000};
  for (unsigned i = 0; i < 40000000; i++) {
    uint64_t khz = i & 1 ? rates[rnd() % 7] : 100000 + rnd() % 99900000;
    uint64_t n = rnd() >> (rnd() % 64), rem;
    if (i % 5 == 0) /* next to a multiple */
      n = n / khz * khz + rnd() % 3 - 1;
    /* Every fourth reciprocal is from before a recalibration. */
    uint64_t made_for = i % 4 ? khz : khz + khz / 50 + 1;
    uint64_t q = recip_div(n, khz, recip_make((uint32_t)made_for), &rem);
    tsc_freq_khz = khz; fake_tsc = n;
    CHECK(q == n / khz && rem == n % khz);
  }
  for (unsigned i = 0; i < 20000000; i++) {
    uint64_t khz = tsc_freq_khz = 100000 + rnd() % 99900000;
    tsc_khz_recip = recip_make((uint32_t)khz);
    boot_tsc = rnd() >> 20; boot_mono_ms = rnd() >> 34;
    boot_mono_ns = boot_mono_ms * 1000000;
    uint64_t up = rnd() >> (10 + rnd() % 40);
    fake_tsc = boot_tsc + up;
    CHECK(monotonic_ms() == boot_mono_ms + up / khz);
    CHECK(monotonic_ns() == boot_mono_ns + up / khz * 1000000 + up % khz * 1000000 / khz);
    uint64_t ns = rnd() >> (12 + rnd() % 40);
    struct cpu_info cpu;
    lapic_timer_arm_local_ns(&cpu, boot_mono_ns + ns);
    CHECK(armed == boot_tsc + (uint64_t)(((unsigned __int128)ns * khz + 999999) / 1000000));
  }
  boot_tsc = 100; fake_tsc = 50; /* another CPU's TSC slightly behind */
  CHECK(monotonic_ns() == boot_mono_ns && monotonic_ms() == boot_mono_ms);

  tsc_freq_khz = 2394560; tsc_khz_recip = recip_make(2394560);
  boot_tsc = 0;
  uint64_t sum = 0, t0 = __rdtsc();
  for (unsigned i = 0; i < 20000000; i++) { fake_tsc = (sum & 1) + i * 90000ULL; sum += monotonic_ns(); }
  uint64_t t1 = __rdtsc();
  volatile uint64_t vk = 2394560;
  for (unsigned i = 0; i < 20000000; i++) {
    uint64_t k = vk, e = (sum & 1) + i * 90000ULL;
    sum += e / k * 1000000 + e % k * 1000000 / k;
  }
  uint64_t t2 = __rdtsc();
  printf("clock conversion: %.1f cycles, with DIV %.1f (this CPU, %d)\n",
         (t1 - t0) / 2e7, (t2 - t1) / 2e7, (int)(sum & 1));
  puts("PASS");
}
