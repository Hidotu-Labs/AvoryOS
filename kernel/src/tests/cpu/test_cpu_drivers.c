#include <ascension/drivers/cpu/cpu_drivers.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/msr.h>
#include <ascension/cpu/smp_call.h>
#include <ascension/fs/vfs.h>
#include "console/klog.h"
#include "lib/string.h"
#include "smp/smp.h"
#include "../../drivers/cpu/cpu_temp.h"
#include <stdbool.h>
#include <stdint.h>

struct selftest_call {
  uint32_t cpu_id;
  bool called;
  bool msr_ok;
  uint64_t tsc_aux;
};

static void selftest_remote_cb(void *arg) {
  struct selftest_call *call = arg;
  call->called = true;
  struct cpu_info *info = cpu_get_current();
  if (info)
    call->cpu_id = info->cpu_id;
  call->msr_ok = rdmsr_safe(0xC0000103U, &call->tsc_aux); /* IA32_TSC_AUX */
}

static int selftest_fake_read_mc(void *ctx, int *out_mc) {
  (void)ctx;
  if (!out_mc)
    return -22;
  *out_mc = 42500;
  return 0;
}

static bool sysfs_read_eq(const char *path, const char *expect) {
  vfs_node_t *node = vfs_resolve_path(path);
  if (!node)
    return false;
  char buf[64];
  uint32_t n = vfs_read(node, 0, sizeof(buf) - 1, (uint8_t *)buf);
  vfs_close(node);
  if (n == 0 || n >= sizeof(buf))
    return false;
  buf[n] = '\0';
  return strcmp(buf, expect) == 0;
}

static bool selftest_temperatures(void) {
  if (coretemp_decode_temp_mc((30ULL << 16), 100) != 70000)
    return false;
  if (coretemp_decode_temp_mc(0, 105) != 105000)
    return false;
  if (k10temp_decode_temp_mc(400U << 21, true) != 50000)
    return false;
  if (k10temp_decode_temp_mc((400U << 21) | (1U << 19), true) != 1000)
    return false;
  if (k10temp_decode_temp_mc((400U << 21) | (3U << 16), false) != 1000)
    return false;
  return true;
}

static bool selftest_smp_call(void) {
  uint32_t count = cpu_get_count();
  bool check_tsc_aux = cpu_has_rdtscp() || cpu_has_rdpid();
  for (uint32_t i = 0; i < count; i++) {
    struct selftest_call call = {0};
    int rc = smp_call_single(i, selftest_remote_cb, &call);
    if (rc || !call.called || call.cpu_id != i)
      return false;
    if (check_tsc_aux &&
        (!call.msr_ok || (uint32_t)(call.tsc_aux & 0xFFFU) != i))
      return false;
  }
  return true;
}

static bool selftest_hwmon(void) {
  struct cpu_temp_sensor sensor = {
      .label = "Fake CPU",
      .read_mc = selftest_fake_read_mc,
      .ctx = NULL,
      .crit_mc = 85000,
  };
  struct cpu_temp_device dev;
  int rc = cpu_temp_register_hwmon(&dev, "cpu_driver_test", &sensor, 1);
  if (rc)
    return false;

  char path[96];
  bool ok = true;
  snprintf(path, sizeof(path), "/sys/class/hwmon/%s/name", dev.dev_name);
  ok = ok && sysfs_read_eq(path, "cpu_driver_test\n");
  snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp1_input",
           dev.dev_name);
  ok = ok && sysfs_read_eq(path, "42500\n");
  snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp1_label",
           dev.dev_name);
  ok = ok && sysfs_read_eq(path, "Fake CPU\n");
  snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp1_crit",
           dev.dev_name);
  ok = ok && sysfs_read_eq(path, "85000\n");
  cpu_temp_unregister_hwmon(&dev);
  return ok;
}

void test_cpu_drivers(void) {
  kprintf("%s", "[TEST] Running CPU driver self-test...\n");
  if (!selftest_temperatures()) {
    kprintf("%s", "[TEST] CPU drivers: FAIL (temperature decode)\n");
    return;
  }
  if (!selftest_smp_call()) {
    kprintf("%s", "[TEST] CPU drivers: FAIL (smp_call_single)\n");
    return;
  }
  if (!selftest_hwmon()) {
    kprintf("%s", "[TEST] CPU drivers: FAIL (hwmon sysfs)\n");
    return;
  }
  kprintf("%s", "[TEST] CPU drivers: PASS\n");
}
