/* Shared by usb_kbd.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_USB_KBD_INTERNAL_H
#define SRC_DRIVERS_USB_USB_KBD_INTERNAL_H

#include "usb_kbd.h"
#include "../../apic/lapic_timer.h"
#include "../../lock/lockdiag.h"
#include "../../lock/spinlock.h"
#include "../../console/console.h"
#include "../../console/klog.h"
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include "../input/evdev.h"
#include "../input/keyboard.h"
#include "ehci.h"
#include "usb.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Keyboard state

#define MAX_USB_KEYBOARDS 4

struct usb_kbd_state {
  struct usb_device *dev;
  uint8_t ep_addr;     // Endpoint address (direction bit + endpoint number)
  uint8_t ep_number;   // Endpoint number (0-15)
  uint16_t max_packet; // Max packet size from endpoint descriptor
  uint8_t interval;    // Polling interval (in ms frames)

  uint8_t interface_number;
  bool caps_lock;

  // DMA buffer for interrupt transfer data (8 bytes for boot protocol)
  void *report_buf;
  uint64_t report_buf_phys;

  // Previous report for detecting press/release transitions
  struct usb_kbd_report prev_report;

  // Interrupt transfer scheduling (EHCI path)
  struct ehci_int_pipe *ehci_pipe;
  struct usb_interrupt_pipe *generic_pipe;

  bool active;
  bool report_format_known;
  bool report_has_id;
  uint8_t last_pressed_usage;
  uint64_t repeat_deadline_ms;
};

// PS/2 scancode → character translation
// We reuse the existing scancode_to_char tables from keyboard.c.
// These are defined as extern because keyboard.c defines them.
extern const char scancode_to_char[];
extern const char scancode_to_char_shift[];

void usb_kbd_decode_report(struct usb_kbd_state *kbd,
                                  const uint8_t *buf, uint16_t available,
                                  struct usb_kbd_report *report);
void usb_kbd_inject_key(struct usb_kbd_state *kbd, uint8_t usage,
                               struct usb_kbd_report *report);
void usb_kbd_process_report(struct usb_kbd_state *kbd,
                                   struct usb_kbd_report *report);

#endif
