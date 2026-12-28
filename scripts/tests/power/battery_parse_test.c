#include <stdio.h>
#include <string.h>
#include "power_supply_parse.h"
#include "power_supply_props.h"

#define UNK ACPI_BATTERY_UNKNOWN
static int failures;
#define CHECK(c) \
  do { if (!(c)) { failures++; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

static void num(struct psy_pkg *p, uint64_t v) {
  p->elem[p->count++] = (struct psy_elem){.is_int = true, .integer = v};
}
static void str(struct psy_pkg *p, const char *s, size_t n) {
  p->elem[p->count++] = (struct psy_elem){.text = s, .text_len = n};
}
#define STR(p, s) str(p, s, sizeof(s))

static struct psy_pkg bif(uint64_t unit, uint64_t design, uint64_t full) {
  struct psy_pkg p = {0};
  num(&p, unit); num(&p, design); num(&p, full); num(&p, 1); num(&p, 10800);
  num(&p, 2400); num(&p, 1000); num(&p, 1); num(&p, 1);
  STR(&p, " L11S6Y01 "); STR(&p, "12\x01\xff" "34"); STR(&p, "LION");
  STR(&p, "LENOVO");
  return p;
}
static struct psy_pkg bst(uint64_t s, uint64_t rate, uint64_t rem, uint64_t mv) {
  struct psy_pkg p = {0};
  num(&p, s); num(&p, rate); num(&p, rem); num(&p, mv);
  return p;
}

static const char *prop(const struct acpi_battery_snapshot *s, enum psy_prop p) {
  static char buf[64];
  int n = psy_prop_format(s, p, buf, sizeof(buf));
  if (n < 0)
    return n == -PSY_ENODATA ? "ENODATA" : "?";
  if (!n || buf[n - 1] != '\n')
    return "no newline";
  buf[n - 1] = 0;
  return buf;
}
#define PROP(p, want) CHECK(!strcmp(prop(&n, PSY_PROP_##p), want))

static void test_props(void) {
  struct acpi_battery_snapshot n = {.name = "BAT0", .present = true};
  struct psy_pkg p = bif(0, 48000, 40000);
  PROP(STATUS, "Unknown"); PROP(CAPACITY, "ENODATA"); PROP(ENERGY_NOW, "ENODATA");
  psy_parse_info(&p, false, &n.info);
  p = bst(1, 12000, 10000, 11000);
  psy_parse_state(&p, &n.info, &n.state);
  PROP(TYPE, "Battery"); PROP(PRESENT, "1"); PROP(STATUS, "Discharging");
  PROP(TECHNOLOGY, "Li-ion"); PROP(CAPACITY, "25"); PROP(CAPACITY_LEVEL, "Normal");
  PROP(ENERGY_NOW, "10000000"); PROP(ENERGY_FULL, "40000000");
  PROP(ENERGY_FULL_DESIGN, "48000000"); PROP(POWER_NOW, "12000000");
  PROP(VOLTAGE_NOW, "11000000"); PROP(VOLTAGE_MIN_DESIGN, "10800000");
  PROP(CHARGE_NOW, "ENODATA"); PROP(CURRENT_NOW, "ENODATA");
  PROP(CYCLE_COUNT, "ENODATA"); PROP(MODEL_NAME, "L11S6Y01");
  n.state.remaining = 2400;
  PROP(CAPACITY_LEVEL, "Low");
  n.state.critical = true;
  PROP(CAPACITY_LEVEL, "Critical");
  /* Larger than 32 bits in micro-units. */
  n.state.remaining = 5000000;
  PROP(ENERGY_NOW, "5000000000");

  char ev[2048];
  int len = psy_uevent_format(&n, ev, sizeof(ev));
  CHECK(len == (int)strlen(ev) && ev[len - 1] == '\n');
  CHECK(!strncmp(ev, "POWER_SUPPLY_NAME=BAT0\n", 23));
  CHECK(strstr(ev, "\nPOWER_SUPPLY_ENERGY_FULL_DESIGN=48000000\n"));
  CHECK(!strstr(ev, "CHARGE_NOW"));
  char tiny[40];
  len = psy_uevent_format(&n, tiny, sizeof(tiny));
  CHECK(len < (int)sizeof(tiny) && tiny[len - 1] == '\n');

  n.info.in_ma = true;
  PROP(ENERGY_NOW, "ENODATA"); PROP(CHARGE_NOW, "5000000000");
  PROP(CURRENT_NOW, "12000000");
}

int main(void) {
  test_props();
  struct acpi_battery_info i;
  struct acpi_battery_state s;
  struct psy_pkg p = bif(0, 48000, 40000);

  CHECK(psy_parse_info(&p, false, &i) && i.valid && !i.in_ma && i.rechargeable);
  CHECK(i.design_capacity == 48000 && i.full_capacity == 40000);
  CHECK(i.design_mv == 10800 && i.warning_capacity == 2400 &&
        i.low_capacity == 1000 && i.cycle_count == UNK);
  CHECK(!strcmp(i.model, "L11S6Y01") && !strcmp(i.serial, "1234"));
  CHECK(!strcmp(i.chemistry, "LION") && !strcmp(i.oem, "LENOVO"));

  p = bst(1, 12000, 10000, 11000);
  CHECK(psy_parse_state(&p, &i, &s) && s.percent == 25 && s.rate == 12000 &&
        s.status == ACPI_BATTERY_STATUS_DISCHARGING && !s.critical);
  p = bst(2, 0xFFFFFFFF, 41000, 12500);
  CHECK(psy_parse_state(&p, &i, &s) && s.percent == 100 && s.rate == UNK &&
        s.status == ACPI_BATTERY_STATUS_CHARGING);
  p = bst(0, 0, 40000, 12500);
  CHECK(psy_parse_state(&p, &i, &s) && s.status == ACPI_BATTERY_STATUS_FULL);
  p = bst(0, 0, 30000, 0);
  CHECK(psy_parse_state(&p, &i, &s) && s.voltage_mv == UNK &&
        s.status == ACPI_BATTERY_STATUS_NOT_CHARGING);
  p = bst(3, 0, 30000, 12000);
  CHECK(psy_parse_state(&p, &i, &s) && s.status == ACPI_BATTERY_STATUS_UNKNOWN);
  p = bst(5, 0, 0, 9000);
  CHECK(psy_parse_state(&p, &i, &s) && s.critical && s.percent == 0);
  p = bst(1, 0, ~0ull, 9000);
  CHECK(psy_parse_state(&p, &i, &s) && s.remaining == UNK && s.percent == -1);
  /* Negative rates; a 40 W discharge in mW is not one. */
  p = bst(1, 0xFFFFD8F0, 1, 1);
  CHECK(psy_parse_state(&p, &i, &s) && s.rate == 10000);
  p = bst(1, 40000, 1, 1);
  CHECK(psy_parse_state(&p, &i, &s) && s.rate == 40000);
  p.count = 3;
  CHECK(!psy_parse_state(&p, &i, &s) && !s.valid && s.percent == -1);
  p = bst(~0ull, 0, 0, 0);
  CHECK(!psy_parse_state(&p, &i, &s));

  /* mAh, with the full capacity missing: percent falls back to design. */
  p = bif(1, 4400, 0);
  CHECK(psy_parse_info(&p, false, &i) && i.in_ma && i.full_capacity == UNK);
  p = bst(1, 0xFC18, 2200, 11000);
  CHECK(psy_parse_state(&p, &i, &s) && s.percent == 50 && s.rate == 1000);
  p = bif(0, 0, 0xFFFFFFFF);
  CHECK(psy_parse_info(&p, false, &i));
  p = bst(1, 0, 2200, 11000);
  CHECK(psy_parse_state(&p, &i, &s) && s.percent == -1);

  /* Unknown unit, wrong types, short packages. */
  p = bif(7, 1, 1);
  CHECK(!psy_parse_info(&p, false, &i) && !i.valid);
  p = bif(0, 1, 1);
  p.elem[0] = p.elem[9];
  CHECK(!psy_parse_info(&p, false, &i));
  p = bif(0, 48000, 40000);
  p.count = 5;
  CHECK(psy_parse_info(&p, false, &i) && !i.model[0] && i.low_capacity == UNK);
  p.count = 4;
  CHECK(!psy_parse_info(&p, false, &i));

  /* _BIX */
  p = (struct psy_pkg){0};
  num(&p, 1); num(&p, 0); num(&p, 50000); num(&p, 45000); num(&p, 1);
  num(&p, 11100); num(&p, 3000); num(&p, 1500); num(&p, 321);
  for (int k = 0; k < 7; k++)
    num(&p, 7);
  STR(&p, "MODEL"); STR(&p, "SER"); STR(&p, "LiP"); STR(&p, "OEM");
  num(&p, 0);
  CHECK(p.count == PSY_PKG_MAX && psy_parse_info(&p, true, &i));
  CHECK(i.design_capacity == 50000 && i.full_capacity == 45000 &&
        i.cycle_count == 321 && i.design_mv == 11100 && i.low_capacity == 1500);
  CHECK(!strcmp(i.model, "MODEL") && !strcmp(i.oem, "OEM"));

  /* Over-long and unterminated text. */
  char big[100];
  memset(big, 'x', sizeof(big));
  p = bif(0, 1, 1);
  p.elem[9] = (struct psy_elem){.text = big, .text_len = sizeof(big)};
  CHECK(psy_parse_info(&p, false, &i) &&
        strlen(i.model) == ACPI_PSY_STRING_MAX - 1);

  puts(failures ? "battery parse: FAIL" : "battery parse: PASS");
  return failures != 0;
}
