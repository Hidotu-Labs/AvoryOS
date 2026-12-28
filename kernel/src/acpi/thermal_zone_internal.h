/* Shared by thermal_zone.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_ACPI_THERMAL_ZONE_INTERNAL_H
#define SRC_ACPI_THERMAL_ZONE_INTERNAL_H

#include <ascension/acpi/thermal_zone.h>
#include <ascension/acpi/acpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <ascension/sched/sched.h>
#include <linuxkpi/native_sysfs.h>
#include "lib/kprintf.h"
#include "lib/string.h"
#include "smp/smp.h"

#define ACPI_TZ_MAX_ZONES 16
#define ACPI_TZ_MAX_TRIPS 12 /* _CRT + _PSV + _AC0.._AC9 */

struct acpi_tz_trip {
  int32_t temp_mc;      /* millidegrees Celsius */
  const char *type;     /* "critical", "passive", "active" */
};

struct acpi_thermal_zone {
  uacpi_namespace_node *node;
  char name[8];     /* AML segment, e.g. "TZ0", space/NUL trimmed */
  volatile int32_t temp_mc;
  volatile int temp_valid;
  uint32_t poll_ms; /* _TSP, clamped */
  uint32_t trip_count;
  struct acpi_tz_trip trips[ACPI_TZ_MAX_TRIPS];
  int32_t crit_mc;     /* _CRT in millidegrees C, valid if has_crit */
  bool has_crit;
  uint32_t crit_streak; /* poll-thread owned: consecutive >= _CRT polls */
};

#define ACPI_CDEV_MAX 16
#define ACPI_FAN_MAX_LEVELS 16

/* A fan cooling device discovered via a zone's _ALx packages.
 * Read-only for now: cur_state tracks the firmware's own fan level
 * from _FST; writing _FSL lands with the governor. */
struct acpi_cooling_device {
  uacpi_namespace_node *node;
  char name[8]; /* AML segment, e.g. "FAN0" */
  uint32_t max_state;
  volatile int32_t cur_state;
  /* _FPS speeds (percent), ascending. level_count == 0 means the
   * firmware exposes no discrete levels and states are raw percents
   * 0..100. */
  uint8_t level_pct[ACPI_FAN_MAX_LEVELS];
  uint32_t level_count;
};

extern struct acpi_thermal_zone tz_zones[ACPI_TZ_MAX_ZONES];
extern uint32_t tz_zone_count;
extern struct acpi_cooling_device tz_cdevs[ACPI_CDEV_MAX];
extern uint32_t tz_cdev_count;

#endif
