#ifndef AVORY_CPU_DRIVERS_H
#define AVORY_CPU_DRIVERS_H

#include <stdbool.h>
#include <stdint.h>

/* /dev/cpu/N/{cpuid,msr}; call after devfs_init(). */
void cpu_devfs_init(void);

/* coretemp/k10temp hwmon publishers; call after sysfs_init(). */
void cpu_temp_init(void);

/* Pure temperature decoding helpers exposed for the boot self-test. */
int coretemp_decode_temp_mc(uint64_t status_msr, int tjmax_c);
int k10temp_decode_temp_mc(uint32_t reg, bool zen_adjust);

/* Opt-in CPU driver self-test (boot_selftest=1 or cpu_driver_selftest=1). */
void test_cpu_drivers(void);

#endif
