#ifndef ACPI_POWER_SUPPLY_PROPS_H
#define ACPI_POWER_SUPPLY_PROPS_H

/* Formatting of battery snapshots as Linux power_supply sysfs properties.
 * Like power_supply_parse.h, no kernel dependencies: the includer provides
 * snprintf, and scripts/tests/power/run.sh tests it on the host. */

#include <ascension/acpi/power_supply.h>

#define PSY_ENODATA 61

enum psy_prop {
  PSY_PROP_TYPE,
  PSY_PROP_SCOPE,
  PSY_PROP_STATUS,
  PSY_PROP_PRESENT,
  PSY_PROP_TECHNOLOGY,
  PSY_PROP_CYCLE_COUNT,
  PSY_PROP_VOLTAGE_MIN_DESIGN,
  PSY_PROP_VOLTAGE_NOW,
  PSY_PROP_POWER_NOW,
  PSY_PROP_ENERGY_FULL_DESIGN,
  PSY_PROP_ENERGY_FULL,
  PSY_PROP_ENERGY_NOW,
  PSY_PROP_CURRENT_NOW,
  PSY_PROP_CHARGE_FULL_DESIGN,
  PSY_PROP_CHARGE_FULL,
  PSY_PROP_CHARGE_NOW,
  PSY_PROP_CAPACITY,
  PSY_PROP_CAPACITY_LEVEL,
  PSY_PROP_MODEL_NAME,
  PSY_PROP_MANUFACTURER,
  PSY_PROP_SERIAL_NUMBER,
  PSY_PROP_COUNT,
};

static const char *const psy_prop_names[PSY_PROP_COUNT] = {
    [PSY_PROP_TYPE] = "type",
    [PSY_PROP_SCOPE] = "scope",
    [PSY_PROP_STATUS] = "status",
    [PSY_PROP_PRESENT] = "present",
    [PSY_PROP_TECHNOLOGY] = "technology",
    [PSY_PROP_CYCLE_COUNT] = "cycle_count",
    [PSY_PROP_VOLTAGE_MIN_DESIGN] = "voltage_min_design",
    [PSY_PROP_VOLTAGE_NOW] = "voltage_now",
    [PSY_PROP_POWER_NOW] = "power_now",
    [PSY_PROP_ENERGY_FULL_DESIGN] = "energy_full_design",
    [PSY_PROP_ENERGY_FULL] = "energy_full",
    [PSY_PROP_ENERGY_NOW] = "energy_now",
    [PSY_PROP_CURRENT_NOW] = "current_now",
    [PSY_PROP_CHARGE_FULL_DESIGN] = "charge_full_design",
    [PSY_PROP_CHARGE_FULL] = "charge_full",
    [PSY_PROP_CHARGE_NOW] = "charge_now",
    [PSY_PROP_CAPACITY] = "capacity",
    [PSY_PROP_CAPACITY_LEVEL] = "capacity_level",
    [PSY_PROP_MODEL_NAME] = "model_name",
    [PSY_PROP_MANUFACTURER] = "manufacturer",
    [PSY_PROP_SERIAL_NUMBER] = "serial_number",
};

/* Firmware reports milli-units, sysfs uses micro-units. */
static inline int psy_put_micro(char *buf, unsigned int size, bool applies,
                                uint32_t milli) {
  if (!applies || milli == ACPI_BATTERY_UNKNOWN)
    return -PSY_ENODATA;
  return snprintf(buf, size, "%llu\n", (unsigned long long)milli * 1000ULL);
}

static inline int psy_put_text(char *buf, unsigned int size, const char *s) {
  return *s ? snprintf(buf, size, "%s\n", s) : -PSY_ENODATA;
}

/* ACPI spells chemistries several ways; Linux exposes a fixed set. */
static inline const char *psy_technology(const char *c) {
  char u[5] = {0};
  for (int i = 0; i < 4 && c[i]; i++)
    u[i] = c[i] >= 'a' && c[i] <= 'z' ? (char)(c[i] - 32) : c[i];
  if (u[0] == 'N' && u[1] == 'I' && u[2] == 'C')
    return "NiCd";
  if (u[0] == 'N' && u[1] == 'I' && u[2] == 'M')
    return "NiMH";
  if (u[0] == 'L' && u[1] == 'I' && (u[2] == 'O' || (u[2] == '-' && u[3] == 'I')))
    return "Li-ion";
  if (u[0] == 'L' && u[1] == 'I' && u[2] == 'P')
    return "Li-poly";
  return "Unknown";
}

/* Write "value\n" and return its length, or -PSY_ENODATA when unknown. */
static inline int psy_prop_format(const struct acpi_battery_snapshot *s,
                                  enum psy_prop prop, char *buf,
                                  unsigned int size) {
  static const char *const status[] = {
      [ACPI_BATTERY_STATUS_UNKNOWN] = "Unknown",
      [ACPI_BATTERY_STATUS_CHARGING] = "Charging",
      [ACPI_BATTERY_STATUS_DISCHARGING] = "Discharging",
      [ACPI_BATTERY_STATUS_NOT_CHARGING] = "Not charging",
      [ACPI_BATTERY_STATUS_FULL] = "Full",
  };
  const struct acpi_battery_info *i = &s->info;
  const struct acpi_battery_state *b = &s->state;

  switch (prop) {
  case PSY_PROP_TYPE:
    return snprintf(buf, size, "Battery\n");
  case PSY_PROP_SCOPE:
    return snprintf(buf, size, "System\n");
  case PSY_PROP_PRESENT:
    return snprintf(buf, size, "%d\n", s->present ? 1 : 0);
  case PSY_PROP_STATUS:
    return snprintf(buf, size, "%s\n",
                    b->valid ? status[b->status] : "Unknown");
  default:
    break;
  }

  if (prop == PSY_PROP_VOLTAGE_NOW)
    return psy_put_micro(buf, size, b->valid, b->voltage_mv);
  /* Everything below needs the static data, if only for the unit. */
  if (!i->valid)
    return -PSY_ENODATA;

  switch (prop) {
  case PSY_PROP_TECHNOLOGY:
    return snprintf(buf, size, "%s\n", psy_technology(i->chemistry));
  case PSY_PROP_CYCLE_COUNT:
    if (i->cycle_count == ACPI_BATTERY_UNKNOWN)
      return -PSY_ENODATA;
    return snprintf(buf, size, "%u\n", i->cycle_count);
  case PSY_PROP_VOLTAGE_MIN_DESIGN:
    return psy_put_micro(buf, size, true, i->design_mv);
  case PSY_PROP_ENERGY_FULL_DESIGN:
    return psy_put_micro(buf, size, !i->in_ma, i->design_capacity);
  case PSY_PROP_ENERGY_FULL:
    return psy_put_micro(buf, size, !i->in_ma, i->full_capacity);
  case PSY_PROP_ENERGY_NOW:
    return psy_put_micro(buf, size, !i->in_ma && b->valid, b->remaining);
  case PSY_PROP_POWER_NOW:
    return psy_put_micro(buf, size, !i->in_ma && b->valid, b->rate);
  case PSY_PROP_CHARGE_FULL_DESIGN:
    return psy_put_micro(buf, size, i->in_ma, i->design_capacity);
  case PSY_PROP_CHARGE_FULL:
    return psy_put_micro(buf, size, i->in_ma, i->full_capacity);
  case PSY_PROP_CHARGE_NOW:
    return psy_put_micro(buf, size, i->in_ma && b->valid, b->remaining);
  case PSY_PROP_CURRENT_NOW:
    return psy_put_micro(buf, size, i->in_ma && b->valid, b->rate);
  case PSY_PROP_CAPACITY:
    if (!b->valid || b->percent < 0)
      return -PSY_ENODATA;
    return snprintf(buf, size, "%d\n", b->percent);
  case PSY_PROP_CAPACITY_LEVEL: {
    const char *level = "Normal";
    if (!b->valid || b->percent < 0)
      level = "Unknown";
    else if (b->critical)
      level = "Critical";
    else if (b->status == ACPI_BATTERY_STATUS_FULL)
      level = "Full";
    else if (i->warning_capacity != ACPI_BATTERY_UNKNOWN &&
             b->remaining <= i->warning_capacity)
      level = "Low";
    return snprintf(buf, size, "%s\n", level);
  }
  case PSY_PROP_MODEL_NAME:
    return psy_put_text(buf, size, i->model);
  case PSY_PROP_MANUFACTURER:
    return psy_put_text(buf, size, i->oem);
  case PSY_PROP_SERIAL_NUMBER:
    return psy_put_text(buf, size, i->serial);
  default:
    return -PSY_ENODATA;
  }
}

/* The uevent file: POWER_SUPPLY_<NAME>=value for every known property. */
static inline int psy_uevent_format(const struct acpi_battery_snapshot *s,
                                    char *buf, unsigned int size) {
  int used = snprintf(buf, size, "POWER_SUPPLY_NAME=%s\n", s->name);
  for (int p = 0; p < PSY_PROP_COUNT; p++) {
    char value[64], key[32];
    int len = psy_prop_format(s, (enum psy_prop)p, value, sizeof(value));
    int k = 0;
    if (len < 0)
      continue;
    for (const char *n = psy_prop_names[p]; *n && k < 31; n++)
      key[k++] = *n >= 'a' && *n <= 'z' ? (char)(*n - 32) : *n;
    key[k] = '\0';
    if (used + 13 + k + 1 + len >= (int)size)
      break;
    used += snprintf(buf + used, size - (unsigned int)used,
                     "POWER_SUPPLY_%s=%s", key, value);
  }
  return used;
}

#endif
