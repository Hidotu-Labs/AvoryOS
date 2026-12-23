#ifndef AVORY_CPU_POWER_POLICY_H
#define AVORY_CPU_POWER_POLICY_H

/* Hardware-free decisions of the cpufreq and cpuidle drivers, kept apart so
 * scripts/tests/cpupower can run them on the host. */

#include <stdbool.h>
#include <stdint.h>

struct cpuidle_state {
  const char *name;
  uint8_t hint;          /* MWAIT EAX */
  uint16_t latency_us;   /* worst-case exit latency */
  uint16_t residency_us; /* shortest sleep that saves energy */
};

#define CPUIDLE_MAX_STATES 5

/* Longest sleep that counts towards the average.  Without a cap, one 2 s
 * sleep would keep the prediction high through a long burst of short ones. */
#define CPUIDLE_AVG_CAP_US 10000u

static inline uint32_t policy_clamp(uint32_t v, uint32_t lo, uint32_t hi) {
  if (v > hi)
    v = hi;
  return v < lo ? lo : v;
}

/* Next performance level from the busy share of the last window (permille).
 * Rises at once with 25% headroom, falls by half the distance per window so a
 * short pause does not throw away the speed an interactive burst needs. */
static inline uint32_t cpufreq_next_level(uint32_t cur, uint32_t min,
                                          uint32_t max, uint32_t busy) {
  if (busy > 1000)
    busy = 1000;
  cur = policy_clamp(cur, min, max);
  uint32_t target = policy_clamp((max * busy * 5 + 3999) / 4000, min, max);
  if (target >= cur)
    return target;
  return cur - (cur - target + 1) / 2;
}

static inline uint32_t cpuidle_avg_update(uint32_t avg_us, uint64_t slept_us) {
  uint32_t s = slept_us > CPUIDLE_AVG_CAP_US ? CPUIDLE_AVG_CAP_US
                                             : (uint32_t)slept_us;
  return (avg_us * 3 + s) / 4;
}

/* The next timer bounds the sleep; the average accounts for device interrupts,
 * which no timer predicts. */
static inline uint64_t cpuidle_predict_us(uint64_t next_timer_us,
                                          uint32_t avg_us) {
  uint64_t typical = (uint64_t)avg_us * 2;
  return next_timer_us < typical ? next_timer_us : typical;
}

/* Deepest enabled state worth entering.  State 0 is always allowed. */
static inline uint32_t cpuidle_select(const struct cpuidle_state *states,
                                      uint32_t count, uint32_t disabled,
                                      uint64_t predicted_us) {
  uint32_t best = 0;
  for (uint32_t i = 1; i < count; i++)
    if (!(disabled & (1u << i)) && states[i].residency_us <= predicted_us)
      best = i;
  return best;
}

/* CPUID.05H:EDX has a 4-bit sub-state count per C-state; hint 0x20 (C6) is
 * MWAIT C-state 3, sub-state 0. */
static inline bool cpuidle_hint_supported(uint32_t cpuid5_edx, uint8_t hint) {
  uint32_t cstate = ((hint >> 4) + 1u) & 0xFu;
  if (cstate > 7)
    return false;
  uint32_t substates = (cpuid5_edx >> (cstate * 4)) & 0xFu;
  /* C1E is a sub-state of C1.  Deeper hints only need the C-state to exist:
   * sub-state numbers there are not contiguous (C7s is 0x32). */
  return cstate == 1 ? substates > (hint & 0xFu) : substates != 0;
}

/* Copy the usable states of `table` to `out`, returning how many.  Below C1
 * the local APIC timer and the TSC may stop; both have to be known good. */
static inline uint32_t cpuidle_filter(const struct cpuidle_state *table,
                                      uint32_t count, uint32_t cpuid5_edx,
                                      bool timers_keep_running,
                                      uint32_t max_cstate,
                                      struct cpuidle_state *out) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < count && n < CPUIDLE_MAX_STATES; i++) {
    uint8_t hint = table[i].hint;
    if (!cpuidle_hint_supported(cpuid5_edx, hint))
      continue;
    if (hint >= 0x10 && !timers_keep_running)
      continue;
    /* C3 is hint 0x1x, C6 0x2x, C7 0x3x. */
    uint32_t cnum = hint < 0x10 ? 1 : hint < 0x20 ? 3 : (hint >> 4) + 4u;
    if (cnum > max_cstate)
      continue;
    out[n++] = table[i];
  }
  return n;
}

#endif
