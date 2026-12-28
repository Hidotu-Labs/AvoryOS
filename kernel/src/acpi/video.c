/* ACPI video brightness keys. See video.h. */

#include <ascension/acpi/video.h>

#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include "drivers/input/evdev.h"
#include "lib/kprintf.h"

#define VIDEO_MAX_BUSES 4

/* _DOS: bits 1:0 = 0, the OS switches displays; bit 2 = the firmware must not
 * change the brightness by itself. */
#define VIDEO_DOS_OS_CONTROL 4

static uacpi_namespace_node *video_buses[VIDEO_MAX_BUSES];
static uint32_t video_bus_count, video_output_count;

static uacpi_status video_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                                 uacpi_u64 value) {
  uint16_t key;
  (void)ctx;
  (void)node;
  switch (value) {
  case 0x85: key = KEY_BRIGHTNESS_CYCLE; break;
  case 0x86: key = KEY_BRIGHTNESSUP; break;
  case 0x87: key = KEY_BRIGHTNESSDOWN; break;
  case 0x88: key = KEY_BRIGHTNESS_ZERO; break;
  case 0x89: key = KEY_DISPLAY_OFF; break;
  default: return UACPI_STATUS_OK;
  }

  static bool seen;
  if (!__atomic_exchange_n(&seen, true, __ATOMIC_RELAXED))
    kprintf("[ACPI] video: first brightness key event (0x%x)\n",
            (unsigned)value);

  evdev_tap_key(evdev_get_keyboard(), key); /* no keyboard early in boot */
  return UACPI_STATUS_OK;
}

static bool video_has(uacpi_namespace_node *node, const char *method) {
  uacpi_namespace_node *found;
  return uacpi_namespace_node_find(node, method, &found) == UACPI_STATUS_OK;
}

static uacpi_iteration_decision video_output_cb(void *user,
                                                uacpi_namespace_node *node,
                                                uacpi_u32 depth) {
  (void)user;
  (void)depth;
  if (!video_has(node, "_ADR"))
    return UACPI_ITERATION_DECISION_CONTINUE;
  if (uacpi_install_notify_handler(node, video_notify, NULL) !=
      UACPI_STATUS_OK)
    return UACPI_ITERATION_DECISION_CONTINUE;
  video_output_count++;

  /* Some firmware sends brightness events only once the OS has asked for the
   * list of levels. The list itself is not needed. */
  if (video_has(node, "_BCL") && video_has(node, "_BCM")) {
    uacpi_object *levels = NULL;
    if (uacpi_eval_simple_package(node, "_BCL", &levels) == UACPI_STATUS_OK)
      uacpi_object_unref(levels);
  }
  return UACPI_ITERATION_DECISION_CONTINUE;
}

static void video_take_control(uacpi_namespace_node *bus) {
  uacpi_object *arg = uacpi_object_create_integer(VIDEO_DOS_OS_CONTROL);
  if (!arg)
    return;
  uacpi_object_array args = {.objects = &arg, .count = 1};
  uacpi_status st = uacpi_execute(bus, "_DOS", &args);
  if (st != UACPI_STATUS_OK && st != UACPI_STATUS_NOT_FOUND)
    kprintf("[ACPI] video: _DOS failed: %s\n", uacpi_status_to_string(st));
  uacpi_object_unref(arg);
}

static uacpi_iteration_decision video_bus_cb(void *user,
                                             uacpi_namespace_node *node,
                                             uacpi_u32 depth) {
  uacpi_u64 sta;
  (void)user;
  (void)depth;
  if (!video_has(node, "_DOS") && !video_has(node, "_DOD"))
    return UACPI_ITERATION_DECISION_CONTINUE;
  /* No _STA means present. */
  if (uacpi_eval_simple_integer(node, "_STA", &sta) == UACPI_STATUS_OK &&
      !(sta & 1))
    return UACPI_ITERATION_DECISION_CONTINUE;
  video_buses[video_bus_count++] = node;
  return video_bus_count < VIDEO_MAX_BUSES ? UACPI_ITERATION_DECISION_CONTINUE
                                           : UACPI_ITERATION_DECISION_BREAK;
}

void acpi_video_init(void) {
  if (video_bus_count)
    return;
  (void)uacpi_namespace_for_each_child(uacpi_namespace_root(), video_bus_cb,
                                       NULL, UACPI_OBJECT_DEVICE_BIT,
                                       UACPI_MAX_DEPTH_ANY, NULL);
  for (uint32_t i = 0; i < video_bus_count; i++) {
    (void)uacpi_namespace_for_each_child(video_buses[i], video_output_cb, NULL,
                                         UACPI_OBJECT_DEVICE_BIT, 1, NULL);
    video_take_control(video_buses[i]);
  }
  if (video_bus_count)
    kprintf("[ACPI] video: %u adapter(s), %u output(s) for brightness keys\n",
            video_bus_count, video_output_count);
}

void acpi_video_resume(void) {
  for (uint32_t i = 0; i < video_bus_count; i++)
    video_take_control(video_buses[i]);
}
