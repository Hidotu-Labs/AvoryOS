#ifndef ACPI_THERMAL_ZONE_H
#define ACPI_THERMAL_ZONE_H

/* ACPI thermal zones (ACPI 6.6 section 5.6): reporting, plus _CRT
 * critical-trip shutdown.
 *
 * acpi_thermal_init() runs at the end of acpi_subsystem_init(): it
 * enumerates ThermalZone objects in the namespace, probes _TMP and the
 * trip-point objects (_CRT/_PSV/_ACn), installs a Notify(0x80) handler
 * per zone and starts the polling thread that keeps the cached
 * temperature fresh. No AML is ever evaluated on a sysfs read path:
 * _TMP evaluations take the EC semaphore and uACPI's global lock, so
 * userspace reads must not be able to drive them.
 *
 * acpi_thermal_publish_sysfs() runs after sysfs_init() (from
 * kinit_root_services) and exposes the zones as
 * /sys/class/thermal/thermal_zoneN/{type,temp,mode,uevent,
 * trip_point_N_temp,trip_point_N_type,trip_point_N_hyst} in
 * millidegrees Celsius, like Linux, plus an "acpitz" hwmon bridge
 * under /sys/class/hwmon/hwmonN/{name,tempN_input,tempN_label,
 * tempN_crit,tempN_max} for lm-sensors and desktop sensor stacks.
 *
 * _CRT is enforced in the poll thread: sustained at/above-critical
 * readings (3 consecutive polls) power the system off, since firmware
 * cooling has evidently failed.
 *
 * Cooling devices linked from active trips via _ALx are discovered
 * and published read-only as /sys/class/cooling_device/cooling_deviceN
 * {type,cur_state,max_state}: fan levels come from _FPS (discrete
 * states) or raw percents, refreshed from _FST by the poll thread.
 * Passive throttling via _TPC/_PSV and active fan control via _FSL
 * are deliberately not implemented yet; most EC firmwares run an
 * autonomous fan curve, and getting fan/throttle levels wrong
 * per-vendor is a much riskier change. */

void acpi_thermal_init(void);
void acpi_thermal_publish_sysfs(void);

#endif