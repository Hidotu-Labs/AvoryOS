#ifndef AVORY_CPU_TEMP_H
#define AVORY_CPU_TEMP_H

#include <stdint.h>

/* A single read-only hwmon temperature channel.  read_mc fills millidegrees
 * Celsius and may run an interrupt-safe callback on another CPU. */
struct cpu_temp_sensor {
  const char *label;
  int (*read_mc)(void *ctx, int *out_mc);
  void *ctx;
  int crit_mc; /* 0 when no critical limit should be published */
};

struct cpu_temp_device {
  void *class_dir;
  char dev_name[16];
  char driver_name[24];
};

/* Publish up to CPU_TEMP_MAX_SENSORS channels as /sys/class/hwmon/hwmonN
 * named after driver_name, with tempM_{input,label[,crit]} files. */
int cpu_temp_register_hwmon(struct cpu_temp_device *dev, const char *driver_name,
                            struct cpu_temp_sensor *sensors,
                            uint32_t sensor_count);

void cpu_temp_unregister_hwmon(struct cpu_temp_device *dev);

#endif
