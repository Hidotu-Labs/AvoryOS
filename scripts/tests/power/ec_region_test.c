/* EC region handler against a model of the EC's port protocol. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <uacpi/types.h>
#include <uacpi/status.h>
#include <uacpi/namespace.h>

static uint8_t ec_ram[256], ec_out, ec_cmd, ec_addr;
static bool ec_obf, ec_dead;
static int ec_phase;

static uint8_t inb(uint16_t port) {
  if (ec_dead)
    return 0xFF; /* nothing decodes the port */
  if (port == 0x66)
    return ec_obf ? 0x01 : 0;
  ec_obf = false;
  return ec_out;
}
static void outb(uint16_t port, uint8_t v) {
  if (port == 0x66) {
    ec_cmd = v;
    ec_phase = 0;
  } else if (ec_cmd == 0x80) {
    ec_out = ec_ram[v];
    ec_obf = true;
  } else if (ec_cmd == 0x81) {
    if (ec_phase++ == 0)
      ec_addr = v;
    else
      ec_ram[ec_addr] = v;
  }
}
static void *kmalloc(size_t n) { return malloc(n); }
static void kfree(void *p) { free(p); }
void uacpi_kernel_stall(uacpi_u8 us) { (void)us; }
static int lock_depth;
uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle h, uacpi_u16 t) {
  (void)h, (void)t;
  lock_depth++;
  return UACPI_STATUS_OK;
}
void uacpi_kernel_signal_semaphore(uacpi_handle h) { (void)h; lock_depth--; }

#include "ec_handler.inc"

static int failures;
#define CHECK(c) \
  do { if (!(c)) { failures++; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

static uacpi_status rw(void *region, uacpi_region_op op, uint64_t off,
                       uint64_t *value, uint8_t width) {
  struct uacpi_region_rw_data d = {.region_context = region, .offset = off,
                                   .value = *value, .byte_width = width};
  uacpi_status st = acpi_ec_region_handler(op, &d);
  *value = d.value;
  return st;
}

int main(void) {
  acpi_ec_lock = &lock_depth;
  for (int i = 0; i < 256; i++)
    ec_ram[i] = (uint8_t)(i ^ 0x5A);

  for (int base = 0; base <= 0x40; base += 0x40) {
    struct uacpi_region_attach_data a = {.handler_context = &acpi_ec_ports};
    a.generic_info.base = (uint64_t)base;
    a.generic_info.length = 0x40;
    CHECK(acpi_ec_region_handler(UACPI_REGION_OP_ATTACH, &a) == UACPI_STATUS_OK);

    /* Stale bits in the caller's variable must not reach the result. */
    uint64_t v = 0xFFFFFFFFFFFFFFFFull;
    CHECK(rw(a.out_region_context, UACPI_REGION_OP_READ, base + 0x10, &v, 1) ==
          UACPI_STATUS_OK);
    CHECK(v == ec_ram[base + 0x10]);
    v = 0xA5A5;
    CHECK(rw(a.out_region_context, UACPI_REGION_OP_READ, base + 0x20, &v, 2) ==
          UACPI_STATUS_OK);
    CHECK(v == (uint64_t)(ec_ram[base + 0x20] | ec_ram[base + 0x21] << 8));

    v = 0xBEEF;
    CHECK(rw(a.out_region_context, UACPI_REGION_OP_WRITE, base + 0x30, &v, 2) ==
          UACPI_STATUS_OK);
    CHECK(ec_ram[base + 0x30] == 0xEF && ec_ram[base + 0x31] == 0xBE);

    struct uacpi_region_detach_data d = {.region_context = a.out_region_context};
    CHECK(acpi_ec_region_handler(UACPI_REGION_OP_DETACH, &d) == UACPI_STATUS_OK);
  }

  struct uacpi_region_attach_data a = {.handler_context = &acpi_ec_ports};
  CHECK(acpi_ec_region_handler(UACPI_REGION_OP_ATTACH, &a) == UACPI_STATUS_OK);
  uint64_t v = 0;
  CHECK(rw(a.out_region_context, UACPI_REGION_OP_READ, 0x100, &v, 1) ==
        UACPI_STATUS_INVALID_ARGUMENT);
  ec_dead = true;
  CHECK(rw(a.out_region_context, UACPI_REGION_OP_READ, 0, &v, 1) ==
        UACPI_STATUS_HARDWARE_TIMEOUT);
  CHECK(lock_depth == 0);
  free(a.out_region_context);

  puts(failures ? "EC region: FAIL" : "EC region: PASS");
  return failures != 0;
}
