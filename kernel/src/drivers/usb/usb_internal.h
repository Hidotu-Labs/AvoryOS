/* Shared by usb.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_USB_INTERNAL_H
#define SRC_DRIVERS_USB_USB_INTERNAL_H

#include "usb.h"
#include "../../console/klog.h"
#include "../../apic/lapic_timer.h"
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include "uhci.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include "usb_audio.h"
#include "usb_video.h"
#include "usb_rust_glue.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_USB_DEVICES 128

/* Rust mass-storage class driver (drivers/usb/storage).  Declared here until
 * usb_rust_glue.h carries them.  The probe runs in enumeration context: it
 * reads the configuration descriptor, records the device and wakes the
 * worker, and returns true when the device has a BOT interface. */
bool rust_usb_storage_probe(void *handle);
void rust_usb_storage_removed(void *handle);

void usb_enumerate_device(struct usb_device *dev);

extern struct usb_device *usb_devices[MAX_USB_DEVICES];
extern int usb_device_count;
extern spinlock_t topo_lock;
const char *usb_speed_name(enum usb_speed speed);
uint8_t usb_bus_number_locked(const struct usb_hcd *hcd, bool assign);
int usb_topo_fill(struct usb_device *dev, struct usb_hcd *hcd,
                         struct usb_device *parent, uint8_t parent_port,
                         uint8_t root_port0, enum usb_speed speed);
void usb_enumerate_device(struct usb_device *dev);
void usb_hub_child_removed(struct usb_device *hub, uint8_t port);
void usb_topology_selftest(void);

/* "<bus>-<root>[.<hub port>...]".  The buffer is always large enough: the
 * longest form, "255-255.15.15.15.15.15", is 22 characters. */
static inline void usb_topo_format_path(char buf[32], uint8_t bus,
                                 const struct usb_device *dev) {
  int n = snprintf(buf, 32, "%u-%u", bus, dev->root_port);
  for (uint8_t k = 0; k < dev->depth; k++)
    n += snprintf(buf + n, 32 - n, ".%u", (dev->route >> (4 * k)) & 0xF);
}

#endif
