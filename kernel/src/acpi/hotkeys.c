/* ACPI hotkeys. See hotkeys.h. */

#include <ascension/acpi/hotkeys.h>

#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include "acpi/acpi_internal.h"
#include "drivers/input/evdev.h"
#include "lib/kprintf.h"

#define BUTTON_NOTIFY_PRESSED 0x80 /* 0x02 is "woke the system": no key */

/* VPC2004: a mailbox to the embedded controller. VPCW(1, cmd) starts a
 * command, VPCR(1) is nonzero while it runs, VPCR(0) is its result. */
#define VPC_REG_DATA 0
#define VPC_REG_CMD 1
#define VPC_CMD_EVENTS_LOW 0x10
#define VPC_CMD_NOVO 0x18
#define VPC_CMD_EVENTS_HIGH 0x19
#define VPC_CMD_TOUCHPAD 0x1A
#define VPC_CMD_SPECIAL_BUTTONS 0x31
#define VPC_TIMEOUT_MS 200

/* Event bits */
#define VPC_EV_SPECIAL_BUTTONS 0
#define VPC_EV_NOVO 3
#define VPC_EV_TOUCHPAD 5

static uacpi_namespace_node *vpc_node;

/* Notify handlers all run on kacpid, one at a time: no lock needed for the
 * mailbox or for these. */
static int vpc_touchpad = -1; /* last known state, -1 = unknown */
static uint32_t vpc_seen_events;
static bool vpc_failing;

static void hotkey_press(uint16_t key) {
  evdev_tap_key(evdev_get_keyboard(), key); /* no keyboard early in boot */
}

/* ── Power and sleep buttons ─────────────────────────────────────────────── */

static uacpi_status button_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                                  uacpi_u64 value) {
  uint16_t key = (uint16_t)(uintptr_t)ctx;
  (void)node;
  if (value != BUTTON_NOTIFY_PRESSED)
    return UACPI_STATUS_OK;
  kprintf("[ACPI] %s button pressed\n", key == KEY_SLEEP ? "sleep" : "power");
  hotkey_press(key);
  return UACPI_STATUS_OK;
}

static uacpi_interrupt_ret sleep_button_fixed(uacpi_handle ctx) {
  (void)ctx;
  kprintf("[ACPI] sleep button pressed\n");
  hotkey_press(KEY_SLEEP);
  return UACPI_INTERRUPT_HANDLED;
}

static bool device_present(uacpi_namespace_node *node) {
  uacpi_u64 sta;
  /* No _STA means present. */
  return uacpi_eval_simple_integer(node, "_STA", &sta) != UACPI_STATUS_OK ||
         (sta & 1);
}

static uacpi_iteration_decision button_found(void *user,
                                             uacpi_namespace_node *node,
                                             uacpi_u32 depth) {
  uint16_t key = (uint16_t)(uintptr_t)user;
  (void)depth;
  if (device_present(node) &&
      uacpi_install_notify_handler(node, button_notify, user) ==
          UACPI_STATUS_OK)
    kprintf("[ACPI] hotkeys: %s button\n",
            key == KEY_SLEEP ? "sleep" : "power");
  return UACPI_ITERATION_DECISION_CONTINUE;
}

/* ── Lenovo VPC2004 ──────────────────────────────────────────────────────── */

static uacpi_status vpc_get(uint32_t reg, uacpi_u64 *value) {
  uacpi_object *arg = uacpi_object_create_integer(reg);
  if (!arg)
    return UACPI_STATUS_OUT_OF_MEMORY;
  uacpi_object_array args = {.objects = &arg, .count = 1};
  uacpi_status st = uacpi_eval_integer(vpc_node, "VPCR", &args, value);
  uacpi_object_unref(arg);
  return st;
}

static uacpi_status vpc_set(uint32_t reg, uint32_t value) {
  uacpi_object *arg[2] = {uacpi_object_create_integer(reg),
                          uacpi_object_create_integer(value)};
  uacpi_status st = UACPI_STATUS_OUT_OF_MEMORY;
  if (arg[0] && arg[1]) {
    uacpi_object_array args = {.objects = arg, .count = 2};
    st = uacpi_execute(vpc_node, "VPCW", &args);
  }
  for (int i = 0; i < 2; i++)
    if (arg[i])
      uacpi_object_unref(arg[i]);
  return st;
}

static bool vpc_read(uint32_t cmd, uint32_t *result) {
  uacpi_u64 value = 0;
  uacpi_status st = vpc_set(VPC_REG_CMD, cmd);
  for (int ms = 0; st == UACPI_STATUS_OK; ms++) {
    if (ms == VPC_TIMEOUT_MS) {
      st = UACPI_STATUS_HARDWARE_TIMEOUT;
      break;
    }
    uacpi_kernel_sleep(1);
    st = vpc_get(VPC_REG_CMD, &value);
    if (st == UACPI_STATUS_OK && value == 0) {
      st = vpc_get(VPC_REG_DATA, &value);
      break;
    }
  }
  if (st != UACPI_STATUS_OK) {
    if (!vpc_failing)
      kprintf("[ACPI] hotkeys: VPC2004 command 0x%x failed: %s\n", cmd,
              uacpi_status_to_string(st));
    vpc_failing = true;
    return false;
  }
  vpc_failing = false;
  *result = (uint32_t)value;
  return true;
}

static void vpc_event(uint32_t bit) {
  uint32_t value;
  switch (bit) {
  case VPC_EV_SPECIAL_BUTTONS:
    if (!vpc_read(VPC_CMD_SPECIAL_BUTTONS, &value))
      return;
    if (value & (1u << 0 | 1u << 6)) /* thermal / performance mode */
      hotkey_press(KEY_PROG4);
    if (value & (1u << 1)) /* OneKey Theater */
      hotkey_press(KEY_PROG3);
    return;
  case VPC_EV_NOVO:
    if (vpc_read(VPC_CMD_NOVO, &value))
      hotkey_press(value ? KEY_PROG2 : KEY_PROG1); /* long : short press */
    return;
  case VPC_EV_TOUCHPAD:
    /* The controller has switched the touchpad already; reading the state
     * also updates its LED. Some models repeat the event after resume. */
    if (!vpc_read(VPC_CMD_TOUCHPAD, &value))
      return;
    if (vpc_touchpad != (value != 0))
      hotkey_press(value ? KEY_TOUCHPAD_ON : KEY_TOUCHPAD_OFF);
    vpc_touchpad = value != 0;
    return;
  case 6: hotkey_press(KEY_SWITCHVIDEOMODE); return;
  case 7: hotkey_press(KEY_CAMERA); return;
  case 8: hotkey_press(KEY_MICMUTE); return;
  case 11: hotkey_press(KEY_F16); return;
  case 13: hotkey_press(KEY_WLAN); return;
  default: return; /* backlight, radio switch and posture changes: no key */
  }
}

static uacpi_status vpc_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                               uacpi_u64 value) {
  uint32_t low, high;
  (void)ctx;
  (void)node;
  (void)value;
  if (!vpc_read(VPC_CMD_EVENTS_LOW, &low) ||
      !vpc_read(VPC_CMD_EVENTS_HIGH, &high))
    return UACPI_STATUS_OK;
  uint32_t events = (low | high << 8) & 0xFFFF;
  for (uint32_t bit = 0; bit < 16; bit++) {
    if (!(events & (1u << bit)))
      continue;
    if (!(vpc_seen_events & (1u << bit)))
      kprintf("[ACPI] hotkeys: first VPC2004 event %u\n", bit);
    vpc_seen_events |= 1u << bit;
    vpc_event(bit);
  }
  return UACPI_STATUS_OK;
}

static uacpi_iteration_decision vpc_found(void *user,
                                          uacpi_namespace_node *node,
                                          uacpi_u32 depth) {
  uacpi_u64 cfg;
  uint32_t touchpad;
  (void)user;
  (void)depth;
  if (!device_present(node) ||
      uacpi_eval_simple_integer(node, "_CFG", &cfg) != UACPI_STATUS_OK)
    return UACPI_ITERATION_DECISION_CONTINUE;
  vpc_node = node;
  if (vpc_read(VPC_CMD_TOUCHPAD, &touchpad))
    vpc_touchpad = touchpad != 0;
  if (uacpi_install_notify_handler(node, vpc_notify, NULL) != UACPI_STATUS_OK) {
    kprintf("[ACPI] hotkeys: no Notify handler for VPC2004\n");
    return UACPI_ITERATION_DECISION_BREAK;
  }
  kprintf("[ACPI] hotkeys: Lenovo VPC2004, config 0x%x\n", (unsigned)cfg);
  return UACPI_ITERATION_DECISION_BREAK;
}

void acpi_hotkeys_init(void) {
  static bool done;
  if (done)
    return;
  done = true;

  (void)uacpi_find_devices("PNP0C0C", button_found,
                           (void *)(uintptr_t)KEY_POWER);
  (void)uacpi_find_devices("PNP0C0E", button_found,
                           (void *)(uintptr_t)KEY_SLEEP);
  /* The flag means "no fixed sleep button". */
  struct acpi_fadt *fadt = acpi_get_fadt();
  if (fadt && !(fadt->flags & (ACPI_HW_REDUCED_ACPI | ACPI_SLP_BUTTON)) &&
      uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_SLEEP_BUTTON,
                                        sleep_button_fixed,
                                        UACPI_NULL) != UACPI_STATUS_OK)
    kprintf("[ACPI] hotkeys: no handler for the fixed sleep button\n");

  (void)uacpi_find_devices("VPC2004", vpc_found, NULL);
}
