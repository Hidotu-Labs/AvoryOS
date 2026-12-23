/* Host test for the cpufreq/cpuidle decisions in cpu_power_policy.h. */
#include <stdio.h>
#include "drivers/cpu/cpu_power_policy.h"

static int failures;
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      printf("FAIL line %d: %s\n", __LINE__, #x);                              \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static const struct cpuidle_state table[] = {
    {"C1", 0x00, 2, 2},      {"C1E", 0x01, 10, 20},   {"C3", 0x10, 40, 100},
    {"C6", 0x20, 133, 400},  {"C7s", 0x32, 166, 500},
};

int main(void) {
  /* Frequency: always in range, full load reaches the top in one window. */
  for (uint32_t min = 1; min < 60; min += 7)
    for (uint32_t max = min; max < 256; max += 13)
      for (uint32_t cur = 0; cur < 256; cur += 5)
        for (uint32_t busy = 0; busy <= 1100; busy += 50) {
          uint32_t n = cpufreq_next_level(cur, min, max, busy);
          CHECK(n >= min && n <= max);
          if (busy >= 1000)
            CHECK(n == max);
        }
  CHECK(cpufreq_next_level(8, 8, 32, 800) == 32);
  uint32_t level = 32, windows = 0;
  while (level > 8 && windows < 100) {
    uint32_t next = cpufreq_next_level(level, 8, 32, 0);
    CHECK(next < level);
    level = next;
    windows++;
  }
  CHECK(level == 8 && windows > 1 && windows < 10);

  /* Sub-state counts: C1=2, C3=1 (field 2), C6=1 (field 3), C7=0. */
  uint32_t edx = 0x00001120u;
  CHECK(cpuidle_hint_supported(edx, 0x00));
  CHECK(cpuidle_hint_supported(edx, 0x01));
  CHECK(cpuidle_hint_supported(edx, 0x10));
  CHECK(cpuidle_hint_supported(edx, 0x20));
  CHECK(!cpuidle_hint_supported(edx, 0x32));
  CHECK(!cpuidle_hint_supported(0x10, 0x01));
  CHECK(!cpuidle_hint_supported(0xFFFFFFFFu, 0x70));

  struct cpuidle_state out[CPUIDLE_MAX_STATES];
  CHECK(cpuidle_filter(table, 5, 0x00011120u, true, ~0u, out) == 5);
  CHECK(cpuidle_filter(table, 5, edx, true, ~0u, out) == 4);
  /* Stopping timers allow nothing below C1E. */
  CHECK(cpuidle_filter(table, 5, 0x00011120u, false, ~0u, out) == 2);
  CHECK(cpuidle_filter(table, 5, 0x00011120u, true, 1, out) == 2);
  CHECK(cpuidle_filter(table, 5, 0x00011120u, true, 3, out) == 3);
  CHECK(cpuidle_filter(table, 5, 0x00011120u, true, 6, out) == 4);
  CHECK(cpuidle_filter(table, 5, 0x00011120u, true, 0, out) == 0);

  CHECK(cpuidle_select(table, 5, 0, 0) == 0);
  CHECK(cpuidle_select(table, 5, 0, 99) == 1);
  CHECK(cpuidle_select(table, 5, 0, 100) == 2);
  CHECK(cpuidle_select(table, 5, 0, UINT64_MAX) == 4);
  CHECK(cpuidle_select(table, 5, 1u << 4, UINT64_MAX) == 3);
  CHECK(cpuidle_select(table, 5, ~0u, UINT64_MAX) == 0);

  /* A near timer wins over a long average; no timer uses the average. */
  CHECK(cpuidle_predict_us(50, 10000) == 50);
  CHECK(cpuidle_predict_us(UINT64_MAX, 300) == 600);
  /* One long sleep is enough to leave C1; a burst returns to it. */
  uint32_t avg = cpuidle_avg_update(0, 2000000);
  CHECK(cpuidle_select(table, 5, 0, cpuidle_predict_us(2000000, avg)) == 4);
  uint32_t n = 0;
  while (cpuidle_select(table, 5, 0, cpuidle_predict_us(2000000, avg)) == 4 &&
         n < 100) {
    avg = cpuidle_avg_update(avg, 20);
    n++;
  }
  CHECK(n < 12);
  while (avg > 25 && n++ < 100)
    avg = cpuidle_avg_update(avg, 20);
  CHECK(avg <= 25);

  puts(failures ? "cpupower: FAIL" : "cpupower: PASS");
  return failures != 0;
}
