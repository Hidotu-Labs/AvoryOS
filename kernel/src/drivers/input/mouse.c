#include "drivers/input/mouse.h"
#include "../../console/klog.h"
#include <ascension/cpu/irq.h>
#include <ascension/cpu/isr.h>
#include "../../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/heap.h>
#include "drivers/input/evdev.h"
#include <stdbool.h>
#include <stdint.h>

#define MOUSE_DATA_PORT 0x60
#define MOUSE_STATUS_PORT 0x64
#define MOUSE_COMMAND_PORT 0x64

#define MOUSE_ACK 0xFA

static mouse_state_t global_mouse_state = {0, 0, false, false, false};
static bool prev_left = false, prev_right = false, prev_middle = false;
static bool prev_side = false, prev_extra = false;

/* The PS/2 aux port (laptop touchpad) and USB mice all feed the one evdev
 * pointer.  Each report carries only its own device's buttons, so keep them
 * per source and report the union: otherwise a touchpad packet with no
 * buttons released a drag held on the USB mouse (and vice versa), and the
 * next USB report pressed it again under xfwm4's move grab. */
enum { MOUSE_SRC_PS2, MOUSE_SRC_USB, MOUSE_SRC_COUNT };
static uint32_t source_buttons[MOUSE_SRC_COUNT];
/* PS/2 IRQ12 and the USB HCD IRQ/watchdog can run on different CPUs; the
 * shared position and prev_* edge state must not interleave. */
static spinlock_t mouse_apply_lock = SPINLOCK_INIT;
static uint8_t mouse_cycle = 0;
static uint8_t mouse_packet[3];
static bool mouse_absolute;

void mouse_configure_absolute(bool enabled) { mouse_absolute = enabled; }
bool mouse_has_absolute_axes(void) { return mouse_absolute; }

static void mouse_apply_ps2(int32_t dx, int32_t dy, uint32_t buttons);

static int mouse_wait(uint8_t type) {
  uint32_t timeout = 100000;
  uint8_t status;
  if (type == 0) {
    while (!((status = inb(MOUSE_STATUS_PORT)) & 1) && timeout--) {
      if (status == 0xFF)
        return -1;
      io_wait();
    }
  } else {
    while (((status = inb(MOUSE_STATUS_PORT)) & 2) && timeout--) {
      if (status == 0xFF)
        return -1;
      io_wait();
    }
  }
  if (timeout == 0) {
    kprintf("%s", ("[MOUSE] Warning: mouse_wait timeout!\n"));
    return -2;
  }
  return 0;
}

static void mouse_write(uint8_t data) {
  mouse_wait(1);
  outb(MOUSE_COMMAND_PORT, 0xD4);
  mouse_wait(1);
  outb(MOUSE_DATA_PORT, data);
}

static uint8_t mouse_read(void) {
  mouse_wait(0);
  return inb(MOUSE_DATA_PORT);
}

static void mouse_callback(struct registers *regs) {
  (void)regs;

  // Read status to ensure it's actually mouse data
  uint8_t status = inb(MOUSE_STATUS_PORT);
  if (!(status & 1) || !(status & 0x20)) {
    return; // No data or not mouse data
  }

  uint8_t data = inb(MOUSE_DATA_PORT);

  switch (mouse_cycle) {
  case 0:
    mouse_packet[0] = data;
    // Byte 0 bit 3 must be 1 for a valid packet start
    if (data & 0x08) {
      mouse_cycle++;
    }
    break;
  case 1:
    mouse_packet[1] = data;
    mouse_cycle++;
    break;
  case 2:
    mouse_packet[2] = data;
    mouse_cycle = 0;

    // Decode buttons
    uint32_t buttons = 0;
    if (mouse_packet[0] & 0x01)
      buttons |= 0x01; // left
    if (mouse_packet[0] & 0x02)
      buttons |= 0x02; // right
    if (mouse_packet[0] & 0x04)
      buttons |= 0x04; // middle

    // Decode deltas
    int32_t dx = (int32_t)mouse_packet[1];
    int32_t dy = (int32_t)mouse_packet[2];

    // Sign extension
    if (mouse_packet[0] & 0x10)
      dx -= 256;
    if (mouse_packet[0] & 0x20)
      dy -= 256;

    // PS/2 mouse Y axis is inverted (up is positive)
    // Screen Y axis: down is positive
    dy = -dy;

    mouse_apply_ps2(dx, dy, buttons);
    break;
  }
}

static void mouse_apply_locked(int32_t dx, int32_t dy, int32_t wheel,
                               int32_t hwheel, uint32_t buttons,
                               bool absolute);

static void mouse_apply(int32_t dx, int32_t dy, int32_t wheel, int32_t hwheel,
                        uint32_t buttons, bool absolute, int source) {
  uint64_t flags;
  spinlock_acquire_save(&mouse_apply_lock, &flags);
  source_buttons[source] = buttons;
  uint32_t all = 0;
  for (int i = 0; i < MOUSE_SRC_COUNT; i++)
    all |= source_buttons[i];
  mouse_apply_locked(dx, dy, wheel, hwheel, all, absolute);
  spinlock_release_restore(&mouse_apply_lock, flags);
}

static void mouse_apply_locked(int32_t dx, int32_t dy, int32_t wheel,
                               int32_t hwheel, uint32_t buttons,
                               bool absolute) {
  // Update the shared absolute state (the PS/2 and USB paths both feed it).
  uint32_t width = fb_get_width();
  uint32_t height = fb_get_height();
  if (absolute) {
    global_mouse_state.x = (int64_t)dx * (width ? width - 1 : 0) / 32767;
    global_mouse_state.y = (int64_t)dy * (height ? height - 1 : 0) / 32767;
  } else if (!mouse_absolute) {
    global_mouse_state.x += dx;
    global_mouse_state.y += dy;
  }

  if (global_mouse_state.x < 0)
    global_mouse_state.x = 0;
  if (global_mouse_state.y < 0)
    global_mouse_state.y = 0;
  if (width > 0 && global_mouse_state.x >= (int32_t)width)
    global_mouse_state.x = (int32_t)width - 1;
  if (height > 0 && global_mouse_state.y >= (int32_t)height)
    global_mouse_state.y = (int32_t)height - 1;

  bool left = (buttons & 0x01) != 0;
  bool right = (buttons & 0x02) != 0;
  bool middle = (buttons & 0x04) != 0;
  bool side = (buttons & 0x08) != 0;
  bool extra = (buttons & 0x10) != 0;

  global_mouse_state.left_button = left;
  global_mouse_state.right_button = right;
  global_mouse_state.middle_button = middle;

  // Push evdev events for X11.  Xorg reads relative deltas and button state
  // transitions; SYN_REPORT terminates one report batch.
  evdev_device_t *mdev = evdev_get_mouse();
  if (mdev) {
    bool changed = absolute || wheel != 0 || hwheel != 0;

    if (absolute) {
      evdev_push_event(mdev, EV_ABS, ABS_X, dx);
      evdev_push_event(mdev, EV_ABS, ABS_Y, dy);
    } else if (!mouse_absolute) {
      changed |= dx != 0 || dy != 0;
      if (dx != 0)
        evdev_push_event(mdev, EV_REL, REL_X, dx);
      if (dy != 0)
        evdev_push_event(mdev, EV_REL, REL_Y, dy);
    }
    if (wheel != 0)
      evdev_push_event(mdev, EV_REL, REL_WHEEL, wheel);
    if (hwheel != 0)
      evdev_push_event(mdev, EV_REL, REL_HWHEEL, hwheel);

    if (left != prev_left)
      changed |= evdev_report_key(mdev, BTN_LEFT, left);
    if (right != prev_right)
      changed |= evdev_report_key(mdev, BTN_RIGHT, right);
    if (middle != prev_middle)
      changed |= evdev_report_key(mdev, BTN_MIDDLE, middle);
    if (side != prev_side)
      changed |= evdev_report_key(mdev, BTN_SIDE, side);
    if (extra != prev_extra)
      changed |= evdev_report_key(mdev, BTN_EXTRA, extra);

    prev_left = left;
    prev_right = right;
    prev_middle = middle;
    prev_side = side;
    prev_extra = extra;

    if (changed)
      evdev_sync(mdev);
  }
}

static void mouse_apply_ps2(int32_t dx, int32_t dy, uint32_t buttons) {
  mouse_apply(dx, dy, 0, 0, buttons, false, MOUSE_SRC_PS2);
}

/* Public entry points are the USB HID path. */
void mouse_apply_report(int32_t dx, int32_t dy, int32_t wheel, int32_t hwheel,
                        uint32_t buttons) {
  mouse_apply(dx, dy, wheel, hwheel, buttons, false, MOUSE_SRC_USB);
}

void mouse_apply_absolute_report(int32_t x, int32_t y, int32_t wheel,
                                 int32_t hwheel, uint32_t buttons) {
  mouse_apply(x, y, wheel, hwheel, buttons, true, MOUSE_SRC_USB);
}

void mouse_init(void) {
  // Check if PS/2 controller exists at all
  if (inb(MOUSE_STATUS_PORT) == 0xFF) {
    kprintf("%s", ("[MOUSE] PS/2 controller not found or floating bus. Skipping.\n"));
    return;
  }

  kprintf("%s", ("[INFO] Initializing PS/2 Mouse...\n"));

  // Enable the auxiliary mouse device
  if (mouse_wait(1) != 0)
    return;
  outb(MOUSE_COMMAND_PORT, 0xA8);

  // Enable interrupts
  if (mouse_wait(1) != 0)
    return;
  outb(MOUSE_COMMAND_PORT, 0x20); // Get Compaq Status Byte
  if (mouse_wait(0) != 0)
    return;
  uint8_t status = inb(MOUSE_DATA_PORT) | 2; // Set IRQ12 bit
  status &= ~0x20;                           // Clear "disable mouse" bit

  mouse_wait(1);
  outb(MOUSE_COMMAND_PORT, 0x60); // Set Compaq Status Byte
  mouse_wait(1);
  outb(MOUSE_DATA_PORT, status);

  // Set default settings
  mouse_write(0xF6);
  mouse_read(); // ACK

  // Enable data reporting
  mouse_write(0xF4);
  mouse_read(); // ACK

  // Register interrupt handler
  irq_install_handler(12, mouse_callback, 0);

  kprintf("%s", ("[OK] PS/2 Mouse Initialized.\n"));
}

mouse_state_t mouse_get_state(void) { return global_mouse_state; }

// VFS Integration

static uint32_t mouse_vfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                               uint8_t *buffer) {
  (void)node;
  (void)offset;
  if (size < sizeof(mouse_device_packet_t))
    return 0;

  mouse_device_packet_t packet;
  packet.x = global_mouse_state.x;
  packet.y = global_mouse_state.y;
  packet.buttons = 0;
  if (global_mouse_state.left_button)
    packet.buttons |= 1;
  if (global_mouse_state.right_button)
    packet.buttons |= 2;
  if (global_mouse_state.middle_button)
    packet.buttons |= 4;

  memcpy(buffer, &packet, sizeof(mouse_device_packet_t));
  return sizeof(mouse_device_packet_t);
}

void mouse_register_vfs(void) {
  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node)
    return;

  vfs_node_init(node);
  strcpy(node->name, "mouse");
  node->flags = FS_CHARDEV;
  node->mask = 0666;
  node->read = mouse_vfs_read;

  fb_register_device_node("mouse", node);
}
