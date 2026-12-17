#include "boot_prof.h"

#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/cpu/tsc.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include <stdbool.h>
#include <stddef.h>

extern const char *kernel_boot_cmdline;

#define BOOT_PROF_MAX 96

struct boot_prof_entry {
  const char *label;
  uint64_t tsc;
};

static struct boot_prof_entry prof_entries[BOOT_PROF_MAX];
static uint32_t prof_count = 0;

void boot_prof_mark(const char *label) {
  uint32_t idx = __atomic_fetch_add(&prof_count, 1, __ATOMIC_RELAXED);
  if (idx < BOOT_PROF_MAX) {
    prof_entries[idx].label = label;
    prof_entries[idx].tsc = rdtsc();
  }
}

static bool bootprof_enabled(void) {
  return kernel_boot_cmdline && strstr(kernel_boot_cmdline, "bootprof=1") != NULL;
}

void boot_prof_dump(void) {
  static bool dumped = false;
  if (__atomic_exchange_n(&dumped, true, __ATOMIC_ACQ_REL))
    return;
  if (!bootprof_enabled())
    return;

  uint32_t count = prof_count;
  if (count > BOOT_PROF_MAX)
    count = BOOT_PROF_MAX;
  if (count == 0)
    return;

  uint64_t khz = tsc_get_freq_khz();
  if (khz == 0)
    khz = 1000000; /* fallback 1 GHz if uncalibrated */

  uint64_t t_start = prof_entries[0].tsc;
  uint64_t boot_tsc = lapic_timer_get_boot_tsc();

  kprintf("\n=== BOOTPROF (%u marks, tsc=%llu kHz) ===\n", count,
          (unsigned long long)khz);
  for (uint32_t i = 0; i < count; i++) {
    uint64_t cur = prof_entries[i].tsc;
    uint64_t prev = (i == 0) ? cur : prof_entries[i - 1].tsc;
    uint64_t delta_us = ((cur - prev) * 1000ULL) / khz;
    uint64_t total_us = ((cur - t_start) * 1000ULL) / khz;
    int64_t mono_us = 0;
    if (boot_tsc != 0) {
      if (cur >= boot_tsc)
        mono_us = (int64_t)(((cur - boot_tsc) * 1000ULL) / khz);
      else
        mono_us = -(int64_t)(((boot_tsc - cur) * 1000ULL) / khz);
    }
    kprintf("[BOOTPROF] %-32s +%6llu.%03llu ms  total=%6llu.%03llu ms  mono=%lld.%03lld ms\n",
            prof_entries[i].label,
            (unsigned long long)(delta_us / 1000),
            (unsigned long long)(delta_us % 1000),
            (unsigned long long)(total_us / 1000),
            (unsigned long long)(total_us % 1000),
            (long long)(mono_us / 1000),
            (long long)((mono_us < 0 ? -mono_us : mono_us) % 1000));
  }
  kprintf("=== END BOOTPROF ===\n");
}
