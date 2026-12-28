#include "usb_kbd_internal.h"
#define USB_SUBCLASS_BOOT 0x01
#define USB_REQ_SET_PROTOCOL 0x0B
#define HID_PROTOCOL_BOOT 0x00
#define USB_KBD_REPEAT_DELAY_MS 500

static void usb_kbd_update_leds(struct usb_kbd_state *kbd);

// HID Usage ID to PS/2 Scancode mapping
// USB HID uses "Usage IDs" (from the HID Usage Tables spec) for key codes.
// We translate these to PS/2 Set 1 scancodes so we can feed them into the
// existing keyboard.c infrastructure.
//
// Table covers Usage IDs 0x00–0x65 (standard keyboard keys).
// 0xFF = no mapping / unused.

static const uint8_t hid_to_scancode[256] = {
    // 0x00-0x03: No Event, Error Roll Over, POST Fail, Error Undefined
    [0x00] = 0x00,
    [0x01] = 0x00,
    [0x02] = 0x00,
    [0x03] = 0x00,

    // 0x04-0x1D: Letters a-z → PS/2 scancodes
    [0x04] = 0x1E, // a → 0x1E
    [0x05] = 0x30, // b → 0x30
    [0x06] = 0x2E, // c → 0x2E
    [0x07] = 0x20, // d → 0x20
    [0x08] = 0x12, // e → 0x12
    [0x09] = 0x21, // f → 0x21
    [0x0A] = 0x22, // g → 0x22
    [0x0B] = 0x23, // h → 0x23
    [0x0C] = 0x17, // i → 0x17
    [0x0D] = 0x24, // j → 0x24
    [0x0E] = 0x25, // k → 0x25
    [0x0F] = 0x26, // l → 0x26
    [0x10] = 0x32, // m → 0x32
    [0x11] = 0x31, // n → 0x31
    [0x12] = 0x18, // o → 0x18
    [0x13] = 0x19, // p → 0x19
    [0x14] = 0x10, // q → 0x10
    [0x15] = 0x13, // r → 0x13
    [0x16] = 0x1F, // s → 0x1F
    [0x17] = 0x14, // t → 0x14
    [0x18] = 0x16, // u → 0x16
    [0x19] = 0x2F, // v → 0x2F
    [0x1A] = 0x11, // w → 0x11
    [0x1B] = 0x2D, // x → 0x2D
    [0x1C] = 0x15, // y → 0x15
    [0x1D] = 0x2C, // z → 0x2C

    // 0x1E-0x27: Numbers 1-9, 0
    [0x1E] = 0x02, // 1
    [0x1F] = 0x03, // 2
    [0x20] = 0x04, // 3
    [0x21] = 0x05, // 4
    [0x22] = 0x06, // 5
    [0x23] = 0x07, // 6
    [0x24] = 0x08, // 7
    [0x25] = 0x09, // 8
    [0x26] = 0x0A, // 9
    [0x27] = 0x0B, // 0

    // 0x28-0x38: Special keys
    [0x28] = 0x1C, // Enter
    [0x29] = 0x01, // Escape
    [0x2A] = 0x0E, // Backspace
    [0x2B] = 0x0F, // Tab
    [0x2C] = 0x39, // Space
    [0x2D] = 0x0C, // - _
    [0x2E] = 0x0D, // = +
    [0x2F] = 0x1A, // [ {
    [0x30] = 0x1B, // ] }
    [0x31] = 0x2B, // \ |
    [0x32] = 0x2B, // Non-US # ~  (same as backslash on US layout)
    [0x33] = 0x27, // ; :
    [0x34] = 0x28, // ' "
    [0x35] = 0x29, // ` ~
    [0x36] = 0x33, // , <
    [0x37] = 0x34, // . >
    [0x38] = 0x35, // / ?

    // 0x39: Caps Lock
    [0x39] = 0x3A,

    // 0x3A-0x45: Function keys F1-F12
    [0x3A] = 0x3B, // F1
    [0x3B] = 0x3C, // F2
    [0x3C] = 0x3D, // F3
    [0x3D] = 0x3E, // F4
    [0x3E] = 0x3F, // F5
    [0x3F] = 0x40, // F6
    [0x40] = 0x41, // F7
    [0x41] = 0x42, // F8
    [0x42] = 0x43, // F9
    [0x43] = 0x44, // F10
    [0x44] = 0x57, // F11
    [0x45] = 0x58, // F12

    // 0x46-0x48: Print Screen, Scroll Lock, Pause
    [0x46] = 0x00, // Print Screen (complex scancode, skip)
    [0x47] = 0x46, // Scroll Lock
    [0x48] = 0x00, // Pause (complex scancode, skip)

    // 0x49-0x4E: Insert, Home, Page Up, Delete, End, Page Down
    [0x49] = 0x52, // Insert       (extended)
    [0x4A] = 0x47, // Home         (extended)
    [0x4B] = 0x49, // Page Up      (extended)
    [0x4C] = 0x53, // Delete       (extended)
    [0x4D] = 0x4F, // End          (extended)
    [0x4E] = 0x51, // Page Down    (extended)

    // 0x4F-0x52: Arrow keys (extended)
    [0x4F] = 0x4D, // Right Arrow  (extended)
    [0x50] = 0x4B, // Left Arrow   (extended)
    [0x51] = 0x50, // Down Arrow   (extended)
    [0x52] = 0x48, // Up Arrow     (extended)

    // 0x53-0x63: Keypad
    [0x53] = 0x45, // Num Lock
    [0x54] = 0x35, // KP /         (extended)
    [0x55] = 0x37, // KP *
    [0x56] = 0x4A, // KP -
    [0x57] = 0x4E, // KP +
    [0x58] = 0x1C, // KP Enter     (extended)
    [0x59] = 0x4F, // KP 1
    [0x5A] = 0x50, // KP 2
    [0x5B] = 0x51, // KP 3
    [0x5C] = 0x4B, // KP 4
    [0x5D] = 0x4C, // KP 5
    [0x5E] = 0x4D, // KP 6
    [0x5F] = 0x47, // KP 7
    [0x60] = 0x48, // KP 8
    [0x61] = 0x49, // KP 9
    [0x62] = 0x52, // KP 0
    [0x63] = 0x53, // KP .

    // 0x64-0x65: Non-US \, Application
    [0x64] = 0x56, // Non-US \ |
    [0x65] = 0x00, // Application (no PS/2 equivalent)
};

// Which HID usage IDs are "extended" (E0-prefixed) in PS/2 scancode set 1.
// These need special treatment so evdev_ps2_to_keycode gets the right mapping.
static bool hid_is_extended(uint8_t usage) {
  switch (usage) {
  case 0x49: // Insert
  case 0x4A: // Home
  case 0x4B: // Page Up
  case 0x4C: // Delete
  case 0x4D: // End
  case 0x4E: // Page Down
  case 0x4F: // Right
  case 0x50: // Left
  case 0x51: // Down
  case 0x52: // Up
  case 0x54: // KP /
  case 0x58: // KP Enter
    return true;
  default:
    return false;
  }
}

// HID report → input events translation

// Modifier bit positions map to these pseudo-scancodes
static void process_modifier(uint8_t old_mods, uint8_t new_mods, uint8_t bit,
                             uint8_t scancode, bool is_extended) {
  bool was = (old_mods & bit) != 0;
  bool now = (new_mods & bit) != 0;
  if (was == now)
    return;

  // Push evdev event
  uint16_t kc = evdev_ps2_to_keycode(scancode, is_extended);
  if (kc) {
    evdev_device_t *kdev = evdev_get_keyboard();
    if (kdev) {
      if (evdev_report_key(kdev, kc, now))
        evdev_sync(kdev);
    }
  }

  // Push raw scancode events for applications that need keyboard details.
  keyboard_push_scancode(scancode, is_extended, !now);

  /* Also feed the hang-report trigger from the modifier transition itself.
   * Right-Ctrl three times is the trigger, and this is the one place a
   * modifier-only HID report is guaranteed to be noticed - measured in QEMU, a
   * report that changes only the modifier byte produced no scancode events at
   * all, so a trigger that relied on the scancode funnel alone would never
   * fire.  Idempotent with the other entry points: they share one tap counter
   * and one cooldown. */
  lockdiag_keyboard_scancode(scancode, is_extended, !now);
}

static void process_modifiers(uint8_t old_mods, uint8_t new_mods) {
  process_modifier(old_mods, new_mods, USB_KBD_MOD_LCTRL, 0x1D, false);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_LSHIFT, 0x2A, false);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_LALT, 0x38, false);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_RCTRL, 0x1D, true);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_RSHIFT, 0x36, false);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_RALT, 0x38, true);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_LGUI, 0x5B, true);
  process_modifier(old_mods, new_mods, USB_KBD_MOD_RGUI, 0x5C, true);
}

// Check if a usage code is present in a key array
static bool key_in_array(uint8_t usage, const uint8_t *keys, int count) {
  for (int i = 0; i < count; i++) {
    if (keys[i] == usage)
      return true;
  }
  return false;
}

void usb_kbd_decode_report(struct usb_kbd_state *kbd,
                                  const uint8_t *buf, uint16_t available,
                                  struct usb_kbd_report *report) {
  uint8_t offset = 0;

  /* A 9-byte packet is an 8-byte boot report prefixed by a Report ID.
     xHCI now supplies the actual transfer length, so this is unambiguous. */
  if (!kbd->report_format_known && available == 9) {
    kbd->report_has_id = true;
    kbd->report_format_known = true;
    kprintf("%s", ("[USB-KBD] 9-byte HID report has a leading Report ID\n"));
    console_puts("[USB-KBD] 9-byte HID report has a leading Report ID\n");
  }

  /* Boot reports are normally eight bytes, but some otherwise boot-compatible
     keyboards keep a leading Report ID even after SET_PROTOCOL. If interpreted
     as modifiers, Report ID 1 makes every letter a Ctrl character while Enter
     appears to work normally. An idle or ordinary key report distinguishes
     the two layouts unambiguously.
     Note: on an 8-byte report, (buf[0] != 0 && buf[1] == 0 && buf[2] == 0) is
     also produced when a modifier key (Shift/Ctrl/Alt/Super) is pressed alone!
     Only treat that pattern as a leading Report ID when available > 8. */
  if (!kbd->report_format_known && available >= 3) {
    if (available > 8 && buf[0] != 0 && buf[1] == 0 && buf[2] == 0) {
      kbd->report_has_id = true;
      kbd->report_format_known = true;
      kprintf("%s", ("[USB-KBD] HID report has leading Report ID="));
      kprintf("0x%08X", (unsigned)(buf[0]));
      kprintf("%s", ("\n"));
    } else if (buf[1] == 0 && buf[2] >= 4) {
      kbd->report_has_id = false;
      kbd->report_format_known = true;
      kprintf("%s", ("[USB-KBD] HID report uses standard 8-byte boot format\n"));
      console_puts("[USB-KBD] HID report uses standard 8-byte boot format\n");
    }
  }

  if (kbd->report_has_id)
    offset = 1;
  report->modifiers = offset < available ? buf[offset] : 0;
  report->reserved = offset + 1 < available ? buf[offset + 1] : 0;
  for (int j = 0; j < 6; j++)
    report->keys[j] = offset + j + 2 < available ? buf[offset + j + 2] : 0;
}

void usb_kbd_inject_key(struct usb_kbd_state *kbd, uint8_t usage,
                               struct usb_kbd_report *report) {
  uint8_t sc = hid_to_scancode[usage];
  if (sc == 0)
    return;

  bool extended = hid_is_extended(usage);

  // Push evdev event (for X11 / scancode mode)
  uint16_t kc = evdev_ps2_to_keycode(sc, extended);
  if (kc) {
    evdev_device_t *kdev = evdev_get_keyboard();
    if (kdev) {
      if (evdev_report_key(kdev, kc, true))
        evdev_sync(kdev);
    }
  }

  // Push ASCII character into keyboard ring buffer (for console)
  bool shift =
      (report->modifiers & (USB_KBD_MOD_LSHIFT | USB_KBD_MOD_RSHIFT)) != 0;
  bool ctrl =
      (report->modifiers & (USB_KBD_MOD_LCTRL | USB_KBD_MOD_RCTRL)) != 0;

  // Handle extended keys → escape sequences
  if (extended) {
    /* Linux VT scrollback bindings, matching the PS/2 path in keyboard.c:
     *   Shift+PgUp/PgDn  page up/down
     *   Shift+Up/Down    one line
     *   Shift+Home/End   top/bottom
     * These must be intercepted before the keys become escape sequences. */
    if (shift) {
      switch (usage) {
      case 0x4B: // Page Up
        console_scroll_view_try((int)console_get_rows() - 1);
        return;
      case 0x4E: // Page Down
        console_scroll_view_try(-(int)(console_get_rows() - 1));
        return;
      case 0x52: // Up
        console_scroll_view_try(1);
        return;
      case 0x51: // Down
        console_scroll_view_try(-1);
        return;
      case 0x4A: // Home
        console_scroll_view_try(1000000);
        return;
      case 0x4D: // End
        console_scroll_view_try(-1000000);
        return;
      default:
        break;
      }
    }
    switch (usage) {
    case 0x52: { // Up
      const char seq[] = {'\x1B', '[', 'A'};
      keyboard_push_bytes(seq, 3);
      break;
    }
    case 0x51: { // Down
      const char seq[] = {'\x1B', '[', 'B'};
      keyboard_push_bytes(seq, 3);
      break;
    }
    case 0x4F: { // Right
      const char seq[] = {'\x1B', '[', 'C'};
      keyboard_push_bytes(seq, 3);
      break;
    }
    case 0x50: { // Left
      const char seq[] = {'\x1B', '[', 'D'};
      keyboard_push_bytes(seq, 3);
      break;
    }
    case 0x4A: { // Home
      const char seq[] = {'\x1B', '[', 'H'};
      keyboard_push_bytes(seq, 3);
      break;
    }
    case 0x4D: { // End
      const char seq[] = {'\x1B', '[', 'F'};
      keyboard_push_bytes(seq, 3);
      break;
    }
    case 0x4B: { // Page Up
      const char seq[] = {'\x1B', '[', '5', '~'};
      keyboard_push_bytes(seq, 4);
      break;
    }
    case 0x4E: { // Page Down
      const char seq[] = {'\x1B', '[', '6', '~'};
      keyboard_push_bytes(seq, 4);
      break;
    }
    case 0x4C: { // Delete
      const char seq[] = {'\x1B', '[', '3', '~'};
      keyboard_push_bytes(seq, 4);
      break;
    }
    case 0x49: { // Insert
      const char seq[] = {'\x1B', '[', '2', '~'};
      keyboard_push_bytes(seq, 4);
      break;
    }
    default:
      break;
    }
  } else if (sc < 88) {
    // Regular key — translate through scancode_to_char
    char c;
    if (shift) {
      c = scancode_to_char_shift[sc];
    } else {
      c = scancode_to_char[sc];
    }

    if (kbd->caps_lock) {
      if (c >= 'a' && c <= 'z')
        c -= 32;
      else if (c >= 'A' && c <= 'Z')
        c += 32;
    }

    if (ctrl && c >= 'a' && c <= 'z') {
      c = c - 'a' + 1;
    } else if (ctrl && c >= 'A' && c <= 'Z') {
      c = c - 'A' + 1;
    }

    if (c != 0) {
      keyboard_push_bytes(&c, 1);
    }
  }
}

void usb_kbd_process_report(struct usb_kbd_state *kbd,
                                   struct usb_kbd_report *report) {
  struct usb_kbd_report *prev = &kbd->prev_report;

  // 1. Process modifier changes
  process_modifiers(prev->modifiers, report->modifiers);

  // 2. Detect newly released keys (were in prev, not in current)
  for (int i = 0; i < 6; i++) {
    uint8_t usage = prev->keys[i];
    if (usage < 4)
      continue; // skip No Event / Error codes
    if (key_in_array(usage, report->keys, 6))
      continue; // still pressed

    // Key was released
    if (usage == kbd->last_pressed_usage) {
      kbd->last_pressed_usage = 0;
      kbd->repeat_deadline_ms = 0;
    }

    uint8_t sc = hid_to_scancode[usage];
    if (sc != 0) {
      keyboard_push_scancode(sc, hid_is_extended(usage), true);
    }

    if (sc == 0)
      continue;

    bool extended = hid_is_extended(usage);
    uint16_t kc = evdev_ps2_to_keycode(sc, extended);
    if (kc) {
      evdev_device_t *kdev = evdev_get_keyboard();
      if (kdev) {
        if (evdev_report_key(kdev, kc, false))
          evdev_sync(kdev);
      }
    }
  }

  // 3. Detect newly pressed keys (in current, not in prev)
  for (int i = 0; i < 6; i++) {
    uint8_t usage = report->keys[i];
    if (usage < 4)
      continue;
    if (key_in_array(usage, prev->keys, 6))
      continue; // was already pressed

    // Key was just pressed
    if (usage >= 0x04 && usage < 0xE0 && usage != 0x39) {
      kbd->last_pressed_usage = usage;
      kbd->repeat_deadline_ms =
          lapic_timer_get_ms() + USB_KBD_REPEAT_DELAY_MS;
    }

    uint8_t sc_press = hid_to_scancode[usage];
    if (sc_press != 0) {
      keyboard_push_scancode(sc_press, hid_is_extended(usage), false);
    }

    usb_kbd_inject_key(kbd, usage, report);

    if (usage == 0x39) { // Caps Lock
      kbd->caps_lock = !kbd->caps_lock;
      usb_kbd_update_leds(kbd);
    }
  }

  // 4. Save current report as previous
  *prev = *report;
}

// LED Updates

static void usb_kbd_update_leds(struct usb_kbd_state *kbd) {
  struct usb_control_request req;
  uint8_t report = 0;

  if (kbd->caps_lock)
    report |= (1 << 1);

  // bmRequestType: 0x21 (Host-to-device, Class, Interface)
  // bRequest: 0x09 (SET_REPORT)
  // wValue: 0x0200 (Report Type: Output (0x02), Report ID: 0)
  // wIndex: Interface number
  // wLength: 1
  req.request_type = 0x21;
  req.request = 0x09;
  req.value = 0x0200;
  req.index = kbd->interface_number;
  req.length = 1;

  usb_control_transfer(kbd->dev, &req, &report, 1);
}
