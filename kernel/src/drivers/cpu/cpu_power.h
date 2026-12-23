#ifndef AVORY_CPU_POWER_H
#define AVORY_CPU_POWER_H

#include <stdbool.h>
#include <stdint.h>

struct cpu_power_id {
  bool intel, amd, hypervisor, eist, monitor;
  uint32_t family, model, max_leaf;
};

void cpu_power_cpuid(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b,
                     uint32_t *c, uint32_t *d);
void cpu_power_identify(struct cpu_power_id *id);

/* True when `name` is on the kernel command line as a whole word.  With
 * `value`, `name` is a prefix ("max_cstate=") followed by a number. */
bool cpu_power_option(const char *name, uint32_t *value);

/* Called on the CPU concerned with interrupts off. */
void cpufreq_update(uint32_t cpu_id);

void cpufreq_init(void);
void cpuidle_init(void);

#endif
