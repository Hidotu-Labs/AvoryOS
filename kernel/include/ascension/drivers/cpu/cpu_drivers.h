#ifndef AVORY_CPU_DRIVERS_H
#define AVORY_CPU_DRIVERS_H

#include <stdbool.h>
#include <stdint.h>

/* /dev/cpu/N/{cpuid,msr}; call after devfs_init(). */
void cpu_devfs_init(void);

/* coretemp/k10temp hwmon publishers; call after sysfs_init(). */
void cpu_temp_init(void);

/* Frequency scaling and idle states; call after sysfs_init() with every CPU
 * online.  Until then cpu_power_idle() is a plain HLT. */
void cpu_power_init(void);

/* Body of the idle loops: sleep until an interrupt, return with interrupts
 * enabled. */
void cpu_power_idle(void);

/* Timer tick hook; runs with interrupts off. */
void cpufreq_update(uint32_t cpu_id);

/* Firmware reset the power MSRs (S3/S4): make every CPU program them again. */
void cpufreq_resume(void);

/* Last measured frequency, or 0 when unknown. */
uint32_t cpufreq_get_khz(uint32_t cpu_id);

/* Highest frequency including turbo, or 0 when unknown. */
uint32_t cpufreq_get_max_khz(uint32_t cpu_id);
unsigned long long cpufreq_max_or_tsc_khz(void);

/* Pure temperature decoding helpers exposed for the boot self-test. */
int coretemp_decode_temp_mc(uint64_t status_msr, int tjmax_c);
int k10temp_decode_temp_mc(uint32_t reg, bool zen_adjust);

/* Opt-in CPU driver self-test (boot_selftest=1 or cpu_driver_selftest=1). */
void test_cpu_drivers(void);

#endif
