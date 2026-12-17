#include "cpu_temp.h"

#include <linuxkpi/native_sysfs.h>
#include <ascension/fs/sysfs.h>
#include <ascension/mm/heap.h>
#include "../../lib/kprintf.h"
#include "../../lib/string.h"
#include <stddef.h>

#define CPU_TEMP_MAX_SENSORS 32u
#define CPU_TEMP_HWMON_SLOTS 64u

static int cpu_temp_input_show(void *ctx, char *buf, unsigned int size) {
  struct cpu_temp_sensor *sensor = ctx;
  int mc = 0;
  if (!sensor || !sensor->read_mc || !buf || !size)
    return 0;
  int rc = sensor->read_mc(sensor->ctx, &mc);
  if (rc)
    return rc;
  return snprintf(buf, size, "%d\n", mc);
}

static int cpu_temp_label_show(void *ctx, char *buf, unsigned int size) {
  struct cpu_temp_sensor *sensor = ctx;
  if (!sensor || !sensor->label || !buf || !size)
    return 0;
  return snprintf(buf, size, "%s\n", sensor->label);
}

static int cpu_temp_crit_show(void *ctx, char *buf, unsigned int size) {
  struct cpu_temp_sensor *sensor = ctx;
  if (!sensor || !buf || !size)
    return 0;
  return snprintf(buf, size, "%d\n", sensor->crit_mc);
}

static int cpu_temp_name_show(void *ctx, char *buf, unsigned int size) {
  struct cpu_temp_device *dev = ctx;
  if (!dev || !buf || !size)
    return 0;
  return snprintf(buf, size, "%s\n", dev->driver_name);
}

static int cpu_temp_uevent_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  if (!buf || !size)
    return 0;
  return snprintf(buf, size, "SUBSYSTEM=hwmon\n");
}

int cpu_temp_register_hwmon(struct cpu_temp_device *dev, const char *driver_name,
                            struct cpu_temp_sensor *sensors,
                            uint32_t sensor_count) {
  if (!dev || !driver_name || !*driver_name || !sensors || !sensor_count ||
      sensor_count > CPU_TEMP_MAX_SENSORS)
    return -22;

  memset(dev, 0, sizeof(*dev));
  strncpy(dev->driver_name, driver_name, sizeof(dev->driver_name) - 1);
  dev->driver_name[sizeof(dev->driver_name) - 1] = '\0';

  void *class_dir = asc_sysfs_class_dir("hwmon");
  if (!class_dir)
    return -19;

  uint32_t index = 0;
  char path[64];
  for (; index < CPU_TEMP_HWMON_SLOTS; index++) {
    snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%u", index);
    if (!asc_sysfs_dir_by_path(path))
      break;
  }
  if (index >= CPU_TEMP_HWMON_SLOTS)
    return -28; /* ENOSPC */

  snprintf(dev->dev_name, sizeof(dev->dev_name), "hwmon%u", index);
  void *dir = asc_sysfs_device_dir(class_dir, dev->dev_name);
  if (!dir)
    return -12;
  dev->class_dir = class_dir;

  int rc = asc_sysfs_attr_file(dir, "name", 0444, dev, cpu_temp_name_show,
                               NULL, NULL);
  if (!rc)
    rc = asc_sysfs_attr_file(dir, "uevent", 0444, NULL, cpu_temp_uevent_show,
                             NULL, NULL);
  for (uint32_t i = 0; !rc && i < sensor_count; i++) {
    char attr[32];
    uint32_t n = i + 1u;
    struct cpu_temp_sensor *sensor = &sensors[i];

    snprintf(attr, sizeof(attr), "temp%u_input", n);
    rc = asc_sysfs_attr_file(dir, attr, 0444, sensor, cpu_temp_input_show,
                             NULL, NULL);
    if (rc)
      break;
    snprintf(attr, sizeof(attr), "temp%u_label", n);
    rc = asc_sysfs_attr_file(dir, attr, 0444, sensor, cpu_temp_label_show,
                             NULL, NULL);
    if (rc)
      break;
    if (sensor->crit_mc > 0) {
      snprintf(attr, sizeof(attr), "temp%u_crit", n);
      rc = asc_sysfs_attr_file(dir, attr, 0444, sensor, cpu_temp_crit_show,
                               NULL, NULL);
    }
  }

  if (rc) {
    cpu_temp_unregister_hwmon(dev);
    return rc;
  }
  return 0;
}

void cpu_temp_unregister_hwmon(struct cpu_temp_device *dev) {
  if (!dev || !dev->class_dir || !dev->dev_name[0])
    return;
  asc_sysfs_remove(dev->class_dir, dev->dev_name);
  dev->class_dir = NULL;
  dev->dev_name[0] = '\0';
}

int coretemp_init(void);
int k10temp_init(void);

void cpu_temp_init(void) {
  (void)coretemp_init();
  (void)k10temp_init();
}
