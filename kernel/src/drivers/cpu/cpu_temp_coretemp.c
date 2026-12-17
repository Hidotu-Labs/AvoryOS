#include <ascension/drivers/cpu/cpu_drivers.h>
#include <ascension/cpu/msr.h>
#include <ascension/cpu/smp_call.h>
#include "cpu_temp.h"
#include "smp/smp.h"
#include "../../console/klog.h"
#include "../../lib/string.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MSR_IA32_THERM_STATUS 0x19CU
#define MSR_IA32_TEMPERATURE_TARGET 0x1A2U
#define MSR_IA32_PACKAGE_THERM_STATUS 0x1B1U

struct coretemp_sensor_ctx {
  uint32_t cpu_id;
  uint32_t msr;
  int tjmax_c;
};

struct coretemp_sample {
  uint32_t msr;
  uint64_t value;
  bool ok;
};

struct coretemp_probe_ctx {
  bool target_ok;
  int tjmax_c;
  bool package_available;
  bool package_ok;
};

static struct coretemp_sensor_ctx coretemp_ctx[MAX_CPUS + 1u];
static struct cpu_temp_sensor coretemp_sensors[MAX_CPUS + 1u];
static char coretemp_labels[MAX_CPUS + 1u][24];
static struct cpu_temp_device coretemp_hwmon;

int coretemp_decode_temp_mc(uint64_t status_msr, int tjmax_c) {
  int reading = (int)((status_msr >> 16) & 0xFFU);
  return tjmax_c * 1000 - reading * 1000;
}

static void coretemp_read_msr_on_cpu(void *arg) {
  struct coretemp_sample *sample = arg;
  sample->ok = rdmsr_safe(sample->msr, &sample->value);
}

static void coretemp_probe_msrs(void *arg) {
  struct coretemp_probe_ctx *probe = arg;
  uint64_t value = 0;

  if (!rdmsr_safe(MSR_IA32_TEMPERATURE_TARGET, &value))
    return;
  int tjmax = (int)((value >> 16) & 0xFFU);
  if (tjmax < 40 || tjmax > 125)
    return;
  if (!rdmsr_safe(MSR_IA32_THERM_STATUS, &value))
    return;
  probe->tjmax_c = tjmax;
  probe->target_ok = true;

  if (probe->package_available) {
    uint64_t pkg = 0;
    if (rdmsr_safe(MSR_IA32_PACKAGE_THERM_STATUS, &pkg)) {
      probe->package_ok = true;
    }
  }
}

static int coretemp_read_mc(void *ctx, int *out_mc) {
  struct coretemp_sensor_ctx *sensor = ctx;
  if (!sensor || !out_mc)
    return -22;
  struct coretemp_sample sample = {.msr = sensor->msr};
  int rc = smp_call_single(sensor->cpu_id, coretemp_read_msr_on_cpu, &sample);
  if (rc)
    return rc;
  if (!sample.ok)
    return -5; /* EIO */
  *out_mc = coretemp_decode_temp_mc(sample.value, sensor->tjmax_c);
  return 0;
}

static void cpuid_leaf(uint32_t leaf, uint32_t *eax, uint32_t *ebx,
                       uint32_t *ecx, uint32_t *edx) {
  uint32_t a = leaf, b = 0, c = 0, d = 0;
  __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : : "memory");
  if (eax) *eax = a;
  if (ebx) *ebx = b;
  if (ecx) *ecx = c;
  if (edx) *edx = d;
}

static bool cpu_vendor_is_intel(void) {
  uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
  cpuid_leaf(0, &max_leaf, &ebx, &ecx, &edx);
  (void)max_leaf;
  char vendor[13];
  memcpy(vendor, &ebx, 4);
  memcpy(vendor + 4, &edx, 4);
  memcpy(vendor + 8, &ecx, 4);
  vendor[12] = '\0';
  return strcmp(vendor, "GenuineIntel") == 0;
}

static bool cpu_has_dtherm(bool *package_available) {
  uint32_t max_leaf = 0, eax = 0;
  cpuid_leaf(0, &max_leaf, NULL, NULL, NULL);
  if (max_leaf < 6) {
    *package_available = false;
    return false;
  }
  cpuid_leaf(6, &eax, NULL, NULL, NULL);
  *package_available = (eax & (1U << 6)) != 0;
  return (eax & (1U << 0)) != 0;
}

int coretemp_init(void) {
  if (!cpu_vendor_is_intel())
    return 0;
  bool package_available = false;
  if (!cpu_has_dtherm(&package_available))
    return 0;

  struct coretemp_probe_ctx probe = {
      .package_available = package_available,
  };
  int rc = smp_call_single(0, coretemp_probe_msrs, &probe);
  if (rc || !probe.target_ok)
    return 0;

  uint32_t count = 0;
  int tjmax = probe.tjmax_c;
  if (probe.package_ok && count < MAX_CPUS + 1u) {
    snprintf(coretemp_labels[count], sizeof(coretemp_labels[count]),
             "Package id 0");
    coretemp_ctx[count] = (struct coretemp_sensor_ctx){
        .cpu_id = 0,
        .msr = MSR_IA32_PACKAGE_THERM_STATUS,
        .tjmax_c = tjmax,
    };
    coretemp_sensors[count] = (struct cpu_temp_sensor){
        .label = coretemp_labels[count],
        .read_mc = coretemp_read_mc,
        .ctx = &coretemp_ctx[count],
        .crit_mc = tjmax * 1000,
    };
    count++;
  }

  uint32_t cpus = cpu_get_count();
  for (uint32_t i = 0; i < cpus && count < MAX_CPUS + 1u; i++) {
    struct cpu_info *info = cpu_get_info(i);
    uint8_t state = info ? __atomic_load_n(&info->status, __ATOMIC_ACQUIRE)
                         : CPU_STATUS_OFFLINE;
    if (state != CPU_STATUS_BSP && state != CPU_STATUS_ONLINE)
      continue;
    snprintf(coretemp_labels[count], sizeof(coretemp_labels[count]),
             "Core %u", i);
    coretemp_ctx[count] = (struct coretemp_sensor_ctx){
        .cpu_id = i,
        .msr = MSR_IA32_THERM_STATUS,
        .tjmax_c = tjmax,
    };
    coretemp_sensors[count] = (struct cpu_temp_sensor){
        .label = coretemp_labels[count],
        .read_mc = coretemp_read_mc,
        .ctx = &coretemp_ctx[count],
        .crit_mc = tjmax * 1000,
    };
    count++;
  }
  if (!count)
    return 0;

  rc = cpu_temp_register_hwmon(&coretemp_hwmon, "coretemp", coretemp_sensors,
                               count);
  if (rc) {
    kprintf("[WARN] coretemp: cannot publish hwmon (%d)\n", rc);
    return rc;
  }
  kprintf("[OK] coretemp: %s (%u sensor(s), TjMax %d C)\n",
          coretemp_hwmon.dev_name, count, tjmax);
  return 0;
}
