#include "thermal_zone_internal.h"
static bool tz_published;

/* ---- sysfs -------------------------------------------------------------- */

static int tz_type_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_thermal_zone *zone = ctx;
  return snprintf(buf, size, "%s\n", zone->name);
}

static int tz_temp_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_thermal_zone *zone = ctx;
  int32_t mc = __atomic_load_n(&zone->temp_mc, __ATOMIC_ACQUIRE);

  if (!__atomic_load_n(&zone->temp_valid, __ATOMIC_ACQUIRE))
    return -5; /* EIO: no successful _TMP read yet */
  return snprintf(buf, size, "%d\n", mc);
}

static int tz_trip_temp_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_tz_trip *trip = ctx;
  return snprintf(buf, size, "%d\n", trip->temp_mc);
}

static int tz_trip_type_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_tz_trip *trip = ctx;
  return snprintf(buf, size, "%s\n", trip->type);
}

/* No writable mode yet: zones are always enabled. A store callback
 * lands with trip enforcement. */
static int tz_mode_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "enabled\n");
}

/* ACPI trips carry no hysteresis; report 0 as Linux does. */
static int tz_trip_hyst_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "0\n");
}

static int tz_uevent_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_thermal_zone *zone = ctx;
  return snprintf(buf, size, "SUBSYSTEM=thermal\nNAME=%s\n", zone->name);
}

/* udev coldplug writes "add"/"change" to uevent files; accept and
 * ignore (we emit no asynchronous uevents) instead of returning a
 * 0-length write, which userspace reports as ENOSPC. */
static int tz_uevent_store(void *ctx, const char *buf, unsigned int size) {
  (void)ctx;
  (void)buf;
  return (int)size;
}

static int tz_hwmon_name_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "acpitz\n");
}

static int tz_hwmon_uevent_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "SUBSYSTEM=hwmon\n");
}

/* Bridge the zones into /sys/class/hwmon as an "acpitz" device, the
 * way Linux's ACPI thermal driver does. lm-sensors and much of the
 * desktop sensor stack discover temperatures here rather than under
 * /sys/class/thermal. tempN_input is the cached zone temperature
 * (tz_temp_show), tempN_label the AML segment name, tempN_crit the
 * _CRT trip and tempN_max the _PSV trip, when present. */
static void tz_publish_hwmon(void) {
  void *class_dir;
  void *dir;
  char dev_name[24];
  char path[48];
  char attr_name[24];
  uint32_t index;

  class_dir = asc_sysfs_class_dir("hwmon");
  if (!class_dir) {
    kprintf("[ACPI] thermal: /sys/class/hwmon unavailable, "
            "skipping hwmon bridge\n");
    return;
  }

  /* First free hwmonN slot (other sensor drivers may claim some). */
  for (index = 0; index < 32; index++) {
    snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%u", index);
    if (!asc_sysfs_dir_by_path(path))
      break;
  }
  if (index >= 32) {
    kprintf("[ACPI] thermal: no free hwmon slot, skipping hwmon bridge\n");
    return;
  }

  snprintf(dev_name, sizeof(dev_name), "hwmon%u", index);
  dir = asc_sysfs_device_dir(class_dir, dev_name);
  if (!dir) {
    kprintf("[ACPI] thermal: cannot create %s\n", dev_name);
    return;
  }
  asc_sysfs_attr_file(dir, "name", 0444, NULL, tz_hwmon_name_show, NULL,
                      NULL);
  asc_sysfs_attr_file(dir, "uevent", 0644, NULL, tz_hwmon_uevent_show,
                      tz_uevent_store, NULL);

  for (uint32_t i = 0; i < tz_zone_count; i++) {
    struct acpi_thermal_zone *zone = &tz_zones[i];
    uint32_t n = i + 1; /* hwmon numbering is 1-based */

    snprintf(attr_name, sizeof(attr_name), "temp%u_input", n);
    asc_sysfs_attr_file(dir, attr_name, 0444, zone, tz_temp_show, NULL, NULL);
    snprintf(attr_name, sizeof(attr_name), "temp%u_label", n);
    asc_sysfs_attr_file(dir, attr_name, 0444, zone, tz_type_show, NULL, NULL);
    for (uint32_t t = 0; t < zone->trip_count; t++) {
      const char *suffix = NULL;
      if (!strcmp(zone->trips[t].type, "critical"))
        suffix = "crit";
      else if (!strcmp(zone->trips[t].type, "passive"))
        suffix = "max";
      if (!suffix)
        continue;
      snprintf(attr_name, sizeof(attr_name), "temp%u_%s", n, suffix);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_temp_show, NULL, NULL);
    }
  }
  kprintf("[OK] ACPI thermal: hwmon bridge %s (acpitz, %u sensor(s))\n",
          dev_name, tz_zone_count);
}

static int tz_cdev_type_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_cooling_device *cdev = ctx;
  return snprintf(buf, size, "%s\n", cdev->name);
}

static int tz_cdev_cur_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_cooling_device *cdev = ctx;
  return snprintf(buf, size, "%d\n",
                  __atomic_load_n(&cdev->cur_state, __ATOMIC_ACQUIRE));
}

static int tz_cdev_max_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_cooling_device *cdev = ctx;
  return snprintf(buf, size, "%u\n", cdev->max_state);
}

static void tz_publish_cooling(void) {
  void *class_dir;
  char dev_name[24];

  if (!tz_cdev_count)
    return;
  class_dir = asc_sysfs_class_dir("cooling_device");
  if (!class_dir) {
    kprintf("[ACPI] thermal: /sys/class/cooling_device unavailable, "
            "not publishing cooling devices\n");
    return;
  }
  for (uint32_t i = 0; i < tz_cdev_count; i++) {
    struct acpi_cooling_device *cdev = &tz_cdevs[i];
    void *dir;

    snprintf(dev_name, sizeof(dev_name), "cooling_device%u", i);
    dir = asc_sysfs_device_dir(class_dir, dev_name);
    if (!dir) {
      kprintf("[ACPI] thermal: cannot create %s\n", dev_name);
      continue;
    }
    /* Read-only: cur_state is firmware-driven (_FST). A writable
     * cur_state via _FSL arrives with the governor. */
    asc_sysfs_attr_file(dir, "type", 0444, cdev, tz_cdev_type_show, NULL,
                        NULL);
    asc_sysfs_attr_file(dir, "cur_state", 0444, cdev, tz_cdev_cur_show, NULL,
                        NULL);
    asc_sysfs_attr_file(dir, "max_state", 0444, cdev, tz_cdev_max_show, NULL,
                        NULL);
  }
  kprintf("[OK] ACPI thermal: %u cooling device(s) published under "
          "/sys/class/cooling_device\n",
          tz_cdev_count);
}

void acpi_thermal_publish_sysfs(void) {
  void *class_dir;
  char dev_name[24];
  char attr_name[24];

  if (tz_published || !tz_zone_count)
    return;
  class_dir = asc_sysfs_class_dir("thermal");
  if (!class_dir) {
    kprintf("[ACPI] thermal: /sys/class/thermal unavailable, "
            "not publishing zones\n");
    return;
  }

  for (uint32_t i = 0; i < tz_zone_count; i++) {
    struct acpi_thermal_zone *zone = &tz_zones[i];
    void *dir;

    snprintf(dev_name, sizeof(dev_name), "thermal_zone%u", i);
    dir = asc_sysfs_device_dir(class_dir, dev_name);
    if (!dir) {
      kprintf("[ACPI] thermal: cannot create %s\n", dev_name);
      continue;
    }
    /* Trip attribute contexts point into the zone's embedded trip
     * array and the temp context at the zone itself; both are static
     * storage that outlives the sysfs tree, so no release is needed. */
    asc_sysfs_attr_file(dir, "type", 0444, zone, tz_type_show, NULL, NULL);
    asc_sysfs_attr_file(dir, "temp", 0444, zone, tz_temp_show, NULL, NULL);
    asc_sysfs_attr_file(dir, "mode", 0444, zone, tz_mode_show, NULL, NULL);
    asc_sysfs_attr_file(dir, "uevent", 0644, zone, tz_uevent_show,
                        tz_uevent_store, NULL);
    for (uint32_t t = 0; t < zone->trip_count; t++) {
      snprintf(attr_name, sizeof(attr_name), "trip_point_%u_temp", t);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_temp_show, NULL, NULL);
      snprintf(attr_name, sizeof(attr_name), "trip_point_%u_type", t);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_type_show, NULL, NULL);
      snprintf(attr_name, sizeof(attr_name), "trip_point_%u_hyst", t);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_hyst_show, NULL, NULL);
    }
  }
  tz_publish_hwmon();
  tz_publish_cooling();
  tz_published = true;
  kprintf("[OK] ACPI thermal: %u zone(s) published under "
          "/sys/class/thermal\n",
          tz_zone_count);
}
