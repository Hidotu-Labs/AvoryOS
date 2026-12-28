#ifndef ACPI_POWER_SUPPLY_H
#define ACPI_POWER_SUPPLY_H

/* ACPI control-method batteries (PNP0C0A) and AC adapters (ACPI0003),
 * ACPI 6.5 chapter 10.
 *
 * acpi_power_supply_init() finds the devices, installs their Notify handlers
 * and starts "kpower", the only thread that evaluates their AML. It refreshes
 * every 30 s and on Notify. Everything else reads the cached snapshots below,
 * which never touch AML or the embedded controller. */

#include <stdbool.h>
#include <stdint.h>

#define ACPI_BATTERY_MAX 2
#define ACPI_AC_MAX 2
#define ACPI_PSY_STRING_MAX 32

/* A quantity the firmware does not know or reports nonsensically. */
#define ACPI_BATTERY_UNKNOWN 0xFFFFFFFFu

enum acpi_battery_status {
  ACPI_BATTERY_STATUS_UNKNOWN,
  ACPI_BATTERY_STATUS_CHARGING,
  ACPI_BATTERY_STATUS_DISCHARGING,
  ACPI_BATTERY_STATUS_NOT_CHARGING,
  ACPI_BATTERY_STATUS_FULL,
};

/* Static data, from _BIX or _BIF. */
struct acpi_battery_info {
  bool valid;
  bool in_ma;             /* capacities in mAh and rate in mA, else mWh/mW */
  bool rechargeable;
  uint32_t design_capacity;
  uint32_t full_capacity; /* last full charge */
  uint32_t design_mv;
  uint32_t warning_capacity;
  uint32_t low_capacity;
  uint32_t cycle_count;   /* _BIX only */
  char model[ACPI_PSY_STRING_MAX];
  char serial[ACPI_PSY_STRING_MAX];
  char chemistry[ACPI_PSY_STRING_MAX];
  char oem[ACPI_PSY_STRING_MAX];
};

/* Live data, from _BST. */
struct acpi_battery_state {
  bool valid;
  bool critical;
  enum acpi_battery_status status;
  uint32_t rate;
  uint32_t remaining;
  uint32_t voltage_mv;
  int percent; /* 0..100, or -1 when unknown */
};

struct acpi_battery_snapshot {
  char name[8]; /* AML segment, e.g. "BAT0" */
  bool probed;  /* false until the first refresh */
  bool present;
  struct acpi_battery_info info;
  struct acpi_battery_state state;
};

struct acpi_ac_snapshot {
  char name[8]; /* AML segment, e.g. "ADP0" */
  bool valid;   /* false until _PSR has been read once */
  bool online;
};

void acpi_power_supply_init(void);

/* Call once after sysfs_init(). kpower then publishes
 * /sys/class/power_supply/<name>, for batteries while they are present, and
 * broadcasts add, change, and remove uevents. */
void acpi_power_supply_publish_sysfs(void);

/* Copy the cached state of device @index; false when there is none. */
bool acpi_battery_get(uint32_t index, struct acpi_battery_snapshot *out);
bool acpi_ac_get(uint32_t index, struct acpi_ac_snapshot *out);

/* 1 when the system runs on external power, else 0. A machine with neither an
 * adapter nor a battery counts as powered, and so does one whose adapter has
 * not been read yet. */
int acpi_power_system_supplied(void);

#endif
