/* Runs kernel/src/acpi/hotkeys.c on the real uACPI interpreter with the fake
 * devices from test_acpi_hotkeys_boot.py. */
#include "helpers.h"

#include <stdarg.h>
#include <string.h>
#include <uacpi/context.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/tables.h>

void acpi_hotkeys_init(void);

static int kbd, keys[32], count, bad;

/* ---- what hotkeys.c needs from the kernel ---- */
void *evdev_get_keyboard(void) { return &kbd; }
void evdev_tap_key(void *dev, uint16_t code) {
  if (dev == &kbd && count < 32)
    keys[count++] = code;
}
struct acpi_fadt *acpi_get_fadt(void) {
  struct acpi_fadt *fadt;
  return uacpi_table_fadt(&fadt) == UACPI_STATUS_OK ? fadt : NULL;
}
void kprintf(const char *format, ...) {
  va_list args;
  va_start(args, format);
  vprintf(format, args);
  va_end(args);
}

static void ok(uacpi_status st, const char *what) {
  if (st != UACPI_STATUS_OK)
    error("%s: %s", what, uacpi_status_to_string(st));
}

static void expect(const char *what, int n, const int *want) {
  if (count != n || (n && memcmp(keys, want, (size_t)n * sizeof(*want)))) {
    printf("FAIL %s: got", what);
    for (int i = 0; i < count; i++)
      printf(" %d", keys[i]);
    printf(", want");
    for (int i = 0; i < n; i++)
      printf(" %d", want[i]);
    printf("\n");
    bad++;
  }
  count = 0;
}

static void fire(unsigned step) {
  uacpi_object *arg = uacpi_object_create_integer(step);
  uacpi_object_array args = {.objects = &arg, .count = 1};
  ok(uacpi_execute(NULL, "\\_SB_.FIRE", &args), "FIRE");
  uacpi_object_unref(arg);
}

int main(int argc, char **argv) {
  static const struct {
    unsigned step;
    int n, keys[2];
  } cases[] = {
      {1, 1, {227}},  {2, 1, {212}},  {3, 1, {248}}, {4, 1, {186}},
      {5, 1, {238}},  {6, 1, {148}},  {7, 1, {149}}, {8, 1, {532}},
      {8, 0, {0}}, /* repeated event, same touchpad state */
      {9, 1, {531}},  {10, 0, {0}},   {11, 1, {203}}, {12, 1, {202}},
      {13, 2, {116, 142}}, /* and nothing for the wake-up notification */
      {14, 0, {0}},        /* the controller hangs: bounded, no key */
      {1, 1, {227}},       /* and it works again afterwards */
      {0, 0, {0}},         /* no event bit set */
  };
  struct acpi_rsdp rsdp = {0};
  vector_t ssdts = {0};
  if (argc != 2)
    return 2;
  vector_add(&ssdts, argv[1], 0);
  struct full_xsdt *xsdt = make_xsdt(&rsdp, NULL, &ssdts);
  g_rsdp = (uacpi_phys_addr)(uintptr_t)&rsdp;
  uacpi_context_set_log_level(UACPI_LOG_WARN);
  ok(uacpi_initialize(0), "initialize");
  ok(uacpi_namespace_load(), "namespace load");
  ok(uacpi_namespace_initialize(), "namespace initialize");
  acpi_hotkeys_init();
  expect("init", 0, NULL);

  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    char what[32];
    snprintf(what, sizeof(what), "step %u", cases[i].step);
    fire(cases[i].step);
    expect(what, cases[i].n, cases[i].keys);
  }

  uacpi_state_reset();
  delete_xsdt(xsdt, 1);
  vector_cleanup(&ssdts);
  interface_cleanup();
  printf(bad ? "hotkeys: %d FAILED\n" : "hotkeys: PASS\n", bad);
  return bad != 0;
}
