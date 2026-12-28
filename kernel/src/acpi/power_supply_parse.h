#ifndef ACPI_POWER_SUPPLY_PARSE_H
#define ACPI_POWER_SUPPLY_PARSE_H

/* Decoding of _BIF/_BIX/_BST packages. No kernel or uACPI dependencies, so
 * scripts/tests/power/run.sh can test it on the host. Firmware is not
 * trusted: any element may be missing, mistyped, or out of range. */

#include <ascension/acpi/power_supply.h>
#include <stddef.h>

#define PSY_PKG_MAX 21

/* One package element: text non-NULL for strings and buffers. */
struct psy_elem {
  bool is_int;
  uint64_t integer;
  const char *text;
  size_t text_len;
};

struct psy_pkg {
  uint32_t count;
  struct psy_elem elem[PSY_PKG_MAX];
};

static inline uint32_t psy_u32(const struct psy_pkg *pkg, uint32_t i) {
  if (i >= pkg->count || !pkg->elem[i].is_int)
    return ACPI_BATTERY_UNKNOWN;
  /* A 64-bit table's Ones is all 64 bits set. */
  if (pkg->elem[i].integer >= ACPI_BATTERY_UNKNOWN)
    return ACPI_BATTERY_UNKNOWN;
  return (uint32_t)pkg->elem[i].integer;
}

/* Capacities and voltages: zero means "not filled in", never a real value. */
static inline uint32_t psy_nonzero(const struct psy_pkg *pkg, uint32_t i) {
  uint32_t v = psy_u32(pkg, i);
  return v ? v : ACPI_BATTERY_UNKNOWN;
}

/* Copy printable ASCII, trimming spaces from both ends. */
static inline void psy_text(const struct psy_pkg *pkg, uint32_t i, char *out,
                            size_t cap) {
  size_t n = 0;
  if (i < pkg->count && pkg->elem[i].text) {
    const struct psy_elem *e = &pkg->elem[i];
    for (size_t k = 0; k < e->text_len && e->text[k] && n + 1 < cap; k++) {
      char c = e->text[k];
      if (c < 0x20 || c > 0x7e || (c == ' ' && !n))
        continue;
      out[n++] = c;
    }
  }
  while (n && out[n - 1] == ' ')
    n--;
  out[n] = '\0';
}

/* @extended selects the _BIX layout: a revision first, and four words of
 * measurement data plus the cycle count in the middle. */
static inline bool psy_parse_info(const struct psy_pkg *pkg, bool extended,
                                  struct acpi_battery_info *out) {
  const uint32_t b = extended ? 1 : 0;
  const uint32_t text = extended ? 16 : 9;
  uint32_t unit;

  *out = (struct acpi_battery_info){0};
  /* Up to the design voltage is the minimum that is of any use. */
  if (pkg->count < b + 5)
    return false;
  unit = psy_u32(pkg, b);
  if (unit > 1)
    return false;
  out->in_ma = unit == 1;
  out->design_capacity = psy_nonzero(pkg, b + 1);
  out->full_capacity = psy_nonzero(pkg, b + 2);
  out->rechargeable = psy_u32(pkg, b + 3) == 1;
  out->design_mv = psy_nonzero(pkg, b + 4);
  out->warning_capacity = psy_u32(pkg, b + 5);
  out->low_capacity = psy_u32(pkg, b + 6);
  out->cycle_count = extended ? psy_u32(pkg, 8) : ACPI_BATTERY_UNKNOWN;
  psy_text(pkg, text, out->model, sizeof(out->model));
  psy_text(pkg, text + 1, out->serial, sizeof(out->serial));
  psy_text(pkg, text + 2, out->chemistry, sizeof(out->chemistry));
  psy_text(pkg, text + 3, out->oem, sizeof(out->oem));
  out->valid = true;
  return true;
}

static inline uint32_t psy_rate(uint32_t raw, bool in_ma) {
  if (raw == ACPI_BATTERY_UNKNOWN)
    return raw;
  /* Some firmware reports discharge as a negative number: sign-extended to
   * 32 bits, or (in mA, where 32 A is not plausible) as a bare 16-bit one. */
  if (raw >= 0x80000000u)
    return 0u - raw;
  if (in_ma && raw >= 0x8000u && raw <= 0xFFFFu)
    return 0x10000u - raw;
  return raw;
}

static inline bool psy_parse_state(const struct psy_pkg *pkg,
                                   const struct acpi_battery_info *info,
                                   struct acpi_battery_state *out) {
  uint32_t bits, full;

  *out = (struct acpi_battery_state){.percent = -1};
  if (pkg->count < 4)
    return false;
  bits = psy_u32(pkg, 0);
  if (bits == ACPI_BATTERY_UNKNOWN)
    return false;
  out->critical = (bits & 4) != 0;
  out->rate = psy_rate(psy_u32(pkg, 1), info->in_ma);
  out->remaining = psy_u32(pkg, 2);
  out->voltage_mv = psy_nonzero(pkg, 3);

  full = info->full_capacity != ACPI_BATTERY_UNKNOWN ? info->full_capacity
                                                      : info->design_capacity;
  if (info->valid && full && full != ACPI_BATTERY_UNKNOWN &&
      out->remaining != ACPI_BATTERY_UNKNOWN) {
    uint64_t pct = (uint64_t)out->remaining * 100 / full;
    out->percent = pct > 100 ? 100 : (int)pct;
  }

  /* Both bits at once is a firmware bug; the state is not knowable. */
  if ((bits & 3) == 3)
    out->status = ACPI_BATTERY_STATUS_UNKNOWN;
  else if (bits & 1)
    out->status = ACPI_BATTERY_STATUS_DISCHARGING;
  else if (bits & 2)
    out->status = ACPI_BATTERY_STATUS_CHARGING;
  else if (out->percent == 100)
    out->status = ACPI_BATTERY_STATUS_FULL;
  else
    out->status = ACPI_BATTERY_STATUS_NOT_CHARGING;
  out->valid = true;
  return true;
}

#endif
