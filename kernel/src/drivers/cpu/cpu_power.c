#include <ascension/drivers/cpu/cpu_drivers.h>
#include "cpu_power.h"
#include "../../lib/string.h"
#include <stddef.h>

extern const char *kernel_boot_cmdline;

void cpu_power_cpuid(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b,
                     uint32_t *c, uint32_t *d) {
  __asm__ volatile("cpuid"
                   : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                   : "a"(leaf), "c"(sub));
}

void cpu_power_identify(struct cpu_power_id *id) {
  uint32_t a, b, c, d;
  memset(id, 0, sizeof(*id));
  cpu_power_cpuid(0, 0, &id->max_leaf, &b, &c, &d);
  id->intel = b == 0x756E6547u && d == 0x49656E69u && c == 0x6C65746Eu;
  id->amd = b == 0x68747541u && d == 0x69746E65u && c == 0x444D4163u;
  cpu_power_cpuid(1, 0, &a, &b, &c, &d);
  id->monitor = (c & (1u << 3)) != 0;
  id->eist = (c & (1u << 7)) != 0;
  id->hypervisor = (c & (1u << 31)) != 0;
  id->family = (a >> 8) & 0xF;
  id->model = (a >> 4) & 0xF;
  if (id->family == 6 || id->family == 0xF)
    id->model |= ((a >> 16) & 0xF) << 4;
  if (id->family == 0xF)
    id->family += (a >> 20) & 0xFF;
}

static bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool cpu_power_option(const char *name, uint32_t *value) {
  size_t len = strlen(name);
  for (const char *p = kernel_boot_cmdline; p && *p;) {
    while (is_space(*p))
      p++;
    if (!strncmp(p, name, len)) {
      const char *v = p + len;
      if (!value && (!*v || is_space(*v)))
        return true;
      if (value && *v >= '0' && *v <= '9') {
        uint32_t n = 0;
        while (*v >= '0' && *v <= '9' && n < 1000000)
          n = n * 10 + (uint32_t)(*v++ - '0');
        *value = n;
        return true;
      }
    }
    while (*p && !is_space(*p))
      p++;
  }
  return false;
}

void cpu_power_init(void) {
  cpufreq_init();
  cpuidle_init();
}
