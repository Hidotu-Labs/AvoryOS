/* Shared by usb_mouse.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_USB_MOUSE_INTERNAL_H
#define SRC_DRIVERS_USB_USB_MOUSE_INTERNAL_H

#include "usb_mouse.h"
#include "usb_kbd.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include "../input/mouse.h"
#include "ehci.h"
#include <ascension/sched/sched.h>
#include "usb.h"
#include "xhci.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* A Logitech Unifying receiver declares 16 buttons before X/Y/wheel/pan; a
 * 16-field cap silently drops the axes and the pointer never moves.  Keep
 * room for 24+ buttons plus all axes. */
#define HID_MAX_FIELDS 48
#define HID_MAX_REPORTS 4

enum hid_field_kind {
  HID_FIELD_NONE = 0,
  HID_FIELD_X,
  HID_FIELD_Y,
  HID_FIELD_WHEEL,
  HID_FIELD_PAN,
  HID_FIELD_BUTTON,
};

struct hid_mouse_field {
  uint8_t kind;         // enum hid_field_kind
  uint8_t button_index; // 0-based HID button number
  uint32_t bit_offset;  // Offset inside the report (after any report ID)
  uint8_t bit_size;     // Field width in bits
  bool is_signed;       // Logical minimum was negative
  bool is_absolute;     // X/Y are absolute (touchpad-style) values
  int32_t logical_min, logical_max;
};

struct hid_mouse_report {
  uint8_t id;          // Report ID (0 when the device uses none)
  bool used;           // Slot contains a report
  uint32_t bit_offset; // Running offset while parsing
  uint32_t total_bits; // Report size in bits
  uint8_t field_count;
  uint8_t dropped_fields; // Mouse fields that did not fit HID_MAX_FIELDS
  struct hid_mouse_field fields[HID_MAX_FIELDS];
};

struct hid_mouse_layout {
  bool valid;
  bool has_report_id; // Reports are prefixed with their report ID byte
  uint8_t report_count;
  uint8_t button_count;
  uint8_t dropped_fields; // Sum of per-report dropped fields
  struct hid_mouse_report reports[HID_MAX_REPORTS];
};

// Mouse state

#define MAX_USB_MICE 4
#define USB_MOUSE_EVENT_LOG 24

/* One raw interrupt completion (or recovery step) kept for /proc/usb_mouse.
 * A silent mouse has no reports to decode, so the completion record - code,
 * length and bytes - is the only evidence of what the endpoint is doing. */
struct usb_mouse_event {
  uint32_t ms;
  uint8_t code; // xHCI completion code, or 0xF0 + recovery stage
  uint8_t len;
  uint8_t data[12];
};

struct usb_mouse_state {
  bool absolute_pointer;
  struct usb_device *dev;
  uint8_t ep_addr;            // Endpoint address (direction bit + number)
  uint8_t ep_number;          // Endpoint number (0-15)
  uint16_t max_packet;        // Max packet size from endpoint descriptor
  uint8_t interval;           // Polling interval
  uint8_t interface_number;

  // DMA buffer for interrupt transfer data
  void *report_buf;
  uint64_t report_buf_phys;

  // Decoded HID layout (descriptor or boot fallback)
  struct hid_mouse_layout layout;
  struct hid_mouse_layout report_layout; // descriptor layout, kept for auto-detect
  bool have_report_layout;
  bool boot_capable;
  bool using_boot;       // active layout is the synthesized boot layout
  uint32_t reports_decoded;
  bool boot_layout;      // layout was synthesized from the boot protocol
  int8_t halt_result;    // CLEAR_FEATURE(ENDPOINT_HALT) result
  const char *transport; // "generic", "ehci" or "none"
  uint64_t attach_ms;
  int8_t get_report_result; // GET_REPORT(input) at probe time
  uint8_t get_report[8];

  // Last raw interrupt report, kept for /proc/usb.  When a device's reports
  // do not match the parsed layout this is the only way to see the real
  // format without a serial capture.
  uint8_t last_report[16];
  uint8_t last_report_len;
  uint32_t unknown_reports;

  // Verbose runtime counters (reported at /proc/usb).  A mouse with zero
  // reports needs to distinguish "pipe never completed" from "completed with
  // no payload" from "payload did not match the layout".
  uint32_t poll_calls;
  uint32_t pipe_completions;   // Generic-pipe transfers seen as completed
  uint32_t zero_len_completions;
  uint32_t resubmit_failures;
  uint32_t reports_logged;
  uint32_t parse_failures;
  uint64_t last_report_ms;
  bool control_poll_active;
  bool interrupt_proven;
  uint32_t control_polls;
  uint32_t control_poll_failures;
  int8_t last_control_result;
  uint64_t next_control_poll_ms;
  uint8_t last_control_report[16];
  uint8_t last_control_len;
  bool have_last_control_report;
  uint32_t get_protocol_result;
  uint8_t get_protocol_value;
  uint32_t set_idle_result;

  // Last completions / recovery steps, raw (see /proc/usb_mouse).
  struct usb_mouse_event event_log[USB_MOUSE_EVENT_LOG];
  uint8_t event_head;
  uint8_t event_count;

  // Absolute axis carry for touchpad-style devices
  int32_t abs_x;
  int32_t abs_y;
  bool abs_x_valid;
  bool abs_y_valid;

  // Interrupt transfer scheduling
  struct ehci_int_pipe *ehci_pipe;
  struct usb_interrupt_pipe *generic_pipe;

  bool active;
};

struct hid_mouse_delta {
  int32_t dx;
  int32_t dy;
  int32_t wheel;
  int32_t pan;
  uint32_t buttons;
  bool valid;
  bool absolute_x, absolute_y;
  int32_t x, y;
};

// Probe & initialization

struct mouse_candidate {
  uint8_t iface_num;
  uint8_t ep_addr;
  uint8_t ep_number;
  uint16_t max_packet;
  uint8_t interval;
  uint8_t protocol;
  uint8_t subclass;
  uint8_t alt_setting;           // interface alternate setting with the EP
  bool boot_capable;             // subclass 1 + protocol 2
  bool layout_ok;                // report descriptor parsed into layout
  struct hid_mouse_layout layout; // valid once layout_ok
};

bool hid_parse_mouse_layout(const uint8_t *desc, uint32_t len,
                                   struct hid_mouse_layout *out);
void hid_build_boot_layout(struct hid_mouse_layout *l,
                                  uint16_t max_packet);
const char *hid_field_name(uint8_t kind);
void hid_log_layout(const struct hid_mouse_layout *l);
extern struct usb_mouse_state usb_mouse_mice[MAX_USB_MICE];
extern int mouse_count;
extern struct thread *usb_mouse_worker_thread;
bool usb_mouse_parse_report(struct usb_mouse_state *ms,
                                   const uint8_t *buf, uint16_t len,
                                   struct hid_mouse_delta *out);
extern const char *mouse_last_probe_failure;

static inline void usb_mouse_wake_worker(void) {
  struct thread *worker =
      __atomic_load_n(&usb_mouse_worker_thread, __ATOMIC_ACQUIRE);
  if (worker && sched_get_current() != worker)
    sched_wakeup(worker);
}

static inline uint16_t usb_mouse_layout_report_id(const struct hid_mouse_layout *l) {
  for (uint8_t r = 0; r < HID_MAX_REPORTS; r++)
    if (l->reports[r].used)
      return l->reports[r].id;
  return 0;
}

#endif
