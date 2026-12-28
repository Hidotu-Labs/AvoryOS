#include "usb_kbd_internal.h"

// USB Descriptor Types for parsing

struct usb_config_descriptor {
  uint8_t length;
  uint8_t type;
  uint16_t total_length;
  uint8_t num_interfaces;
  uint8_t config_value;
  uint8_t config_string_idx;
  uint8_t attributes;
  uint8_t max_power;
} __attribute__((packed));

struct usb_interface_descriptor {
  uint8_t length;
  uint8_t type;
  uint8_t interface_number;
  uint8_t alternate_setting;
  uint8_t num_endpoints;
  uint8_t interface_class;
  uint8_t interface_subclass;
  uint8_t interface_protocol;
  uint8_t interface_string_idx;
} __attribute__((packed));

struct usb_endpoint_descriptor {
  uint8_t length;
  uint8_t type;
  uint8_t endpoint_address;
  uint8_t attributes;
  uint16_t max_packet_size;
  uint8_t interval;
} __attribute__((packed));

#define USB_CLASS_HID 0x03
#define USB_PROTOCOL_KEYBOARD 0x01

#define USB_REQ_SET_IDLE 0x0A
#define USB_KBD_REPEAT_PERIOD_MS 33

// Probe & Initialization

#define USB_KBD_MAX_CANDIDATES 8
#define USB_KBD_CONFIG_BUF_SIZE 1024

struct usb_kbd_candidate {
  uint8_t iface_num;
  uint8_t alt_setting;
  uint8_t subclass;
  uint8_t protocol;
  uint8_t ep_addr;
  uint16_t max_packet;
  uint8_t interval;
};

static bool usb_kbd_probe_slot(struct usb_device *dev, int state_index);

// Polling
// Called from the HCD IRQ handlers to check if any keyboard has new data.

static void usb_kbd_poll_locked(void);

static struct usb_kbd_state keyboards[MAX_USB_KEYBOARDS];
static int kbd_count = 0;
static volatile uint8_t usb_kbd_polling = 0;
/* A poll that loses the gate leaves this set so the holder polls again;
 * otherwise a completion seen only by the losing IRQ was never consumed and
 * the keyboard went silent (see usb_mouse_repoll). */
static volatile bool usb_kbd_repoll;

static void usb_kbd_handle_repeat(struct usb_kbd_state *kbd) {
  if (kbd->last_pressed_usage == 0)
    return;
  uint64_t now = lapic_timer_get_ms();
  if (now < kbd->repeat_deadline_ms)
    return;

  usb_kbd_inject_key(kbd, kbd->last_pressed_usage, &kbd->prev_report);
  kbd->repeat_deadline_ms = now + USB_KBD_REPEAT_PERIOD_MS;
}

static int usb_kbd_clear_halt(struct usb_device *dev, uint8_t ep_addr) {
  struct usb_control_request req;
  req.request_type = 0x02; // Host-to-device, standard, endpoint
  req.request = 0x01;      // CLEAR_FEATURE
  req.value = 0;           // ENDPOINT_HALT
  req.index = ep_addr;
  req.length = 0;
  return usb_control_transfer(dev, &req, NULL, 0);
}

/* EHCI and xHCI enumerate in parallel, so two probes can race for a slot.
 * A slot is reserved under a short lock until its probe finishes; a
 * successful probe has set `active` by then. */
static spinlock_t kbd_slot_lock = SPINLOCK_INIT;
static bool kbd_slot_claimed[MAX_USB_KEYBOARDS];

bool usb_kbd_probe(struct usb_device *dev) {
  int state_index = -1;
  uint64_t flags;
  spinlock_acquire_save(&kbd_slot_lock, &flags);
  for (int i = 0; i < kbd_count; i++)
    if (!kbd_slot_claimed[i] &&
        !__atomic_load_n(&keyboards[i].active, __ATOMIC_ACQUIRE)) {
      state_index = i;
      break;
    }
  if (state_index < 0 && kbd_count < MAX_USB_KEYBOARDS)
    state_index = kbd_count++;
  if (state_index >= 0)
    kbd_slot_claimed[state_index] = true;
  spinlock_release_restore(&kbd_slot_lock, flags);
  if (state_index < 0)
    return false;

  bool ok = usb_kbd_probe_slot(dev, state_index);
  spinlock_acquire_save(&kbd_slot_lock, &flags);
  kbd_slot_claimed[state_index] = false;
  spinlock_release_restore(&kbd_slot_lock, flags);
  return ok;
}

static bool usb_kbd_probe_slot(struct usb_device *dev, int state_index) {

  uint8_t *config_buf = kmalloc(USB_KBD_CONFIG_BUF_SIZE);
  if (!config_buf)
    return false;

  struct usb_control_request req;

  // 1. Read the Configuration Descriptor (first 9 bytes to get total length).
  //    Retry once on transient boot NAK/STALL.
  req.request_type = 0x80;
  req.request = USB_REQ_GET_DESCRIPTOR;
  req.value = (USB_DESC_CONFIGURATION << 8) | 0;
  req.index = 0;
  req.length = 9;

  int res = -1;
  for (int attempt = 0; attempt < 2 && res < 0; attempt++) {
    res = usb_control_transfer(dev, &req, config_buf, 9);
    if (res < 0) {
      for (int j = 0; j < 2000; j++)
        io_wait();
    }
  }
  if (res < 9) {
    kprintf("%s", ("[USB-KBD] Failed to get config descriptor header\n"));
    kfree(config_buf);
    return false;
  }

  struct usb_config_descriptor *cfg =
      (struct usb_config_descriptor *)config_buf;
  uint16_t total_len = cfg->total_length;
  if (total_len > USB_KBD_CONFIG_BUF_SIZE)
    total_len = USB_KBD_CONFIG_BUF_SIZE;

  // Read the full configuration descriptor bundle
  req.length = total_len;
  res = -1;
  for (int attempt = 0; attempt < 2 && res < 0; attempt++) {
    res = usb_control_transfer(dev, &req, config_buf, total_len);
    if (res < 0) {
      for (int j = 0; j < 2000; j++)
        io_wait();
    }
  }
  if (res < 0) {
    kprintf("%s", ("[USB-KBD] Failed to get full config descriptor\n"));
    kfree(config_buf);
    return false;
  }
  /* A short transfer leaves the tail of config_buf unfilled: only
   * parse what actually arrived. */
  if ((uint16_t)res < total_len)
    total_len = (uint16_t)res;

  uint8_t config_value = cfg->config_value;

  // 2. Collect HID interface candidates without issuing class requests yet:
  //    some devices STALL class requests before SET_CONFIGURATION.
  struct usb_kbd_candidate candidates[USB_KBD_MAX_CANDIDATES];
  int candidate_count = 0;
  struct usb_kbd_candidate *current = NULL;

  uint16_t offset = cfg->length;
  while (offset + 2 <= total_len) {
    uint8_t desc_len = config_buf[offset];
    uint8_t desc_type = config_buf[offset + 1];

    if (desc_len == 0)
      break;
    /* The claimed descriptor must fit in the bytes that arrived:
     * iface/ep structs cast at config_buf[offset] read up to
     * desc_len bytes from offset. */
    if (desc_len < 2 || offset + desc_len > total_len)
      break;

    if (desc_type == USB_DESC_INTERFACE && desc_len >= 9) {
      struct usb_interface_descriptor *iface =
          (struct usb_interface_descriptor *)&config_buf[offset];
      current = NULL;

      kprintf("%s", ("[USB-KBD] Interface: class="));
      kprintf("0x%08X", (unsigned)(iface->interface_class));
      kprintf("%s", (" subclass="));
      kprintf("0x%08X", (unsigned)(iface->interface_subclass));
      kprintf("%s", (" protocol="));
      kprintf("0x%08X", (unsigned)(iface->interface_protocol));
      kprintf("%s", ("\n"));

      if (iface->interface_class == USB_CLASS_HID &&
          (iface->interface_protocol == USB_PROTOCOL_KEYBOARD ||
           iface->interface_protocol == 0) &&
          candidate_count < USB_KBD_MAX_CANDIDATES) {
        struct usb_kbd_candidate *cand = &candidates[candidate_count++];
        memset(cand, 0, sizeof(*cand));
        cand->iface_num = iface->interface_number;
        cand->alt_setting = iface->alternate_setting;
        cand->subclass = iface->interface_subclass;
        cand->protocol = iface->interface_protocol;
        current = cand;
      }
    } else if (desc_type == USB_DESC_ENDPOINT && desc_len >= 7 && current &&
               current->ep_addr == 0) {
      struct usb_endpoint_descriptor *ep =
          (struct usb_endpoint_descriptor *)&config_buf[offset];

      // Only want Interrupt IN endpoints with valid max packet size
      if ((ep->attributes & 0x03) == 0x03 && (ep->endpoint_address & 0x80) &&
          ep->max_packet_size > 0) {
        current->ep_addr = ep->endpoint_address;
        current->max_packet = ep->max_packet_size;
        current->interval = ep->interval;

        kprintf("%s", ("[USB-KBD] Found Interrupt IN endpoint: addr="));
        kprintf("0x%08X", (unsigned)(current->ep_addr));
        kprintf("%s", (" maxpkt="));
        kprintf("%llu", (unsigned long long)(current->max_packet));
        kprintf("%s", (" interval="));
        kprintf("%llu", (unsigned long long)(current->interval));
        kprintf("%s", ("ms\n"));
      }
    }

    offset += desc_len;
  }

  kfree(config_buf);

  int usable = 0;
  for (int i = 0; i < candidate_count; i++) {
    if (candidates[i].ep_addr != 0 && candidates[i].max_packet > 0) {
      if (usable != i)
        candidates[usable] = candidates[i];
      usable++;
    }
  }
  candidate_count = usable;

  if (candidate_count == 0) {
    if (dev->desc.device_class == USB_CLASS_HID) {
      kprintf("%s", ("[USB-KBD] HID device found but not a boot keyboard\n"));
    }
    return false;
  }

  // 3. SET_CONFIGURATION before any class requests (report descriptor / SET_IDLE)
  if (!dev->configured || dev->configuration_value != config_value) {
    req.request_type = 0x00;
    req.request = USB_REQ_SET_CONFIGURATION;
    req.value = config_value;
    req.index = 0;
    req.length = 0;

    res = usb_control_transfer(dev, &req, NULL, 0);
    if (res < 0) {
      kprintf("%s", ("[USB-KBD] SET_CONFIGURATION failed\n"));
      return false;
    }
    dev->configuration_value = config_value;
    dev->configured = true;
  }

  // Small settle delay
  lapic_timer_sleep(1);

  // 4. Pick the best keyboard interface:
  //    Prefer explicit Boot Keyboard (protocol=1), with alt_setting=0 first.
  //    Only inspect protocol=0 report descriptors if no protocol=1 interface exists.
  struct usb_kbd_candidate *chosen = NULL;
  for (int i = 0; i < candidate_count; i++) {
    if (candidates[i].protocol != USB_PROTOCOL_KEYBOARD)
      continue;
    if (!chosen || (chosen->alt_setting != 0 && candidates[i].alt_setting == 0))
      chosen = &candidates[i];
  }

  if (!chosen) {
    for (int i = 0; i < candidate_count; i++) {
      if (candidates[i].protocol != 0)
        continue;
      bool match = false;
      for (int attempt = 0; attempt < 2 && !match; attempt++) {
        match = usb_hid_usage_matches(dev, candidates[i].iface_num, 0x06);
        if (!match && attempt == 0) {
          lapic_timer_sleep(1);
        }
      }
      kprintf("%s", (match
                    ? "[USB-KBD] protocol-0 interface matched by report descriptor\n"
                    : "[USB-KBD] protocol-0 interface has no keyboard usage in its report descriptor\n"));
      if (match) {
        if (!chosen || (chosen->alt_setting != 0 && candidates[i].alt_setting == 0))
          chosen = &candidates[i];
      }
    }
  }

  if (!chosen) {
    if (dev->desc.device_class == USB_CLASS_HID) {
      kprintf("%s", ("[USB-KBD] HID device found but not a boot keyboard\n"));
    }
    return false;
  }

  uint8_t iface_num = chosen->iface_num;
  uint8_t ep_addr = chosen->ep_addr;
  uint16_t ep_max_packet = chosen->max_packet;
  uint8_t ep_interval = chosen->interval;

  kprintf("%s", ("[USB-KBD] USB Boot Keyboard detected!\n"));

  if (chosen->alt_setting != 0) {
    struct usb_control_request alt_req;
    alt_req.request_type = 0x01; // Host-to-device, standard, interface
    alt_req.request = 0x0B;      // SET_INTERFACE
    alt_req.value = chosen->alt_setting;
    alt_req.index = iface_num;
    alt_req.length = 0;
    if (usb_control_transfer(dev, &alt_req, NULL, 0) < 0)
      kprintf("%s", ("[USB-KBD] SET_INTERFACE failed (non-fatal)\n"));
  }

  // 5. Do NOT send SET_PROTOCOL.  Linux's usbhid never sends it, and the
  //    Logitech Unifying receiver's mouse interface stops forwarding reports
  //    when a protocol request is issued on the device.  The bus reset during
  //    enumeration leaves the keyboard in report protocol; the report decoder
  //    below already handles both the plain 8-byte and Report-ID formats.
  //    (SET_IDLE stays: it drives the periodic reports used for key repeat.)

  // 6. SET_IDLE (duration=10 means reports continue every 40ms, which the
  //    repeat logic relies on)
  //    bmRequestType=0x21, bRequest=0x0A
  req.request_type = 0x21;
  req.request = USB_REQ_SET_IDLE;
  req.value = (10 << 8); // duration=10 (40ms), report_id=0
  req.index = iface_num;
  req.length = 0;

  res = usb_control_transfer(dev, &req, NULL, 0);
  if (res < 0) {
    kprintf("%s", ("[USB-KBD] SET_IDLE failed (non-fatal)\n"));
  }

  // 7. Allocate DMA buffer for interrupt transfer reports.  Keep it below
  // 4GB: some controllers (UHCI, OHCI) cannot address higher
  // memory, and a truncated 32-bit address silently DMAs to the wrong place.
  uint64_t phys;
  void *buf = dma_alloc_page_flags(DMA_FLAG_32BIT, &phys);
  if (!buf) {
    kprintf("%s", ("[USB-KBD] Failed to allocate DMA buffer\n"));
    return false;
  }

  memset(buf, 0, 4096);

  // 8. Set up keyboard state (keep active=false until pipe is ready)
  struct usb_kbd_state *kbd = &keyboards[state_index];
  memset(kbd, 0, sizeof(*kbd));
  kbd->dev = dev;
  kbd->ep_addr = ep_addr;
  kbd->ep_number = ep_addr & 0x0F;
  kbd->max_packet = ep_max_packet;
  kbd->interval = ep_interval;
  kbd->report_buf = buf;
  kbd->report_buf_phys = phys;
  kbd->interface_number = iface_num;
  kbd->caps_lock = false;
  kbd->report_format_known = false;
  kbd->report_has_id = false;
  kbd->last_pressed_usage = 0;
  kbd->repeat_deadline_ms = 0;

  // 9. Schedule the interrupt transfer (retry once after CLEAR_FEATURE(HALT)
  //    if firmware left the endpoint halted)
  bool pipe_ready = false;
  kbd->generic_pipe = usb_interrupt_open(
      dev, kbd->ep_addr, kbd->max_packet, kbd->interval, kbd->report_buf,
      kbd->report_buf_phys);
  if (!kbd->generic_pipe && dev->hcd->interrupt_open) {
    if (usb_kbd_clear_halt(dev, kbd->ep_addr) >= 0) {
      kbd->generic_pipe = usb_interrupt_open(
          dev, kbd->ep_addr, kbd->max_packet, kbd->interval, kbd->report_buf,
          kbd->report_buf_phys);
    }
  }
  if (kbd->generic_pipe) {
    pipe_ready = true;
    kprintf("%s", ("[USB-KBD] Generic HCD interrupt pipe active\n"));
  } else {
    // EHCI path — check if this device is on an EHCI controller
    for (int ci = 0; ci < ehci_get_controller_count(); ci++) {
      struct ehci_controller *ehc = ehci_get_controller(ci);
      if (ehc && dev->hcd->priv == ehc) {
        kbd->ehci_pipe = ehci_setup_int_in(
            ehc, dev->address, kbd->ep_number, kbd->max_packet, kbd->interval,
            usb_speed_is_low(dev->speed), kbd->report_buf, kbd->report_buf_phys);
        if (kbd->ehci_pipe)
          pipe_ready = true;
        else
          kprintf("%s", ("[USB-KBD] Failed to set up EHCI interrupt pipe\n"));
        break;
      }
    }
  }

  if (!pipe_ready) {
    kprintf("%s", ("[USB-KBD] No interrupt pipe available for keyboard\n"));
    dma_free_page(buf);
    kbd->report_buf = NULL;
    kbd->report_buf_phys = 0;
    kbd->dev = NULL;
    return false;
  }

  __atomic_store_n(&kbd->active, true, __ATOMIC_RELEASE);

  kprintf("%s", ("[USB-KBD] Keyboard driver attached (addr="));
  kprintf("%llu", (unsigned long long)(dev->address));
  kprintf("%s", (", ep="));
  kprintf("%llu", (unsigned long long)(kbd->ep_number));
  kprintf("%s", (")\n"));

  return true;
}

void usb_kbd_disconnect(struct usb_device *dev) {
  bool gated = usb_hid_gate_acquire(&usb_kbd_polling);
  for (int i = 0; i < kbd_count; i++) {
    struct usb_kbd_state *kbd = &keyboards[i];
    if (!__atomic_load_n(&kbd->active, __ATOMIC_ACQUIRE) || kbd->dev != dev)
      continue;
    __atomic_store_n(&kbd->active, false, __ATOMIC_RELEASE);
    if (kbd->generic_pipe)
      usb_interrupt_cancel(kbd->generic_pipe);
    kbd->generic_pipe = NULL;
    /* A controller reset can detach the keyboard while a key is held. Emit
     * releases before the state slot is reused, so a remembered key cannot
     * start repeating against the new device's empty reports. */
    struct usb_kbd_report released = {0};
    usb_kbd_process_report(kbd, &released);
    kbd->last_pressed_usage = 0;
    kbd->repeat_deadline_ms = 0;
    if (kbd->report_buf) {
      dma_free_page(kbd->report_buf);
      kbd->report_buf = NULL;
      kbd->report_buf_phys = 0;
    }
    kbd->dev = NULL;
    kprintf("%s", ("[USB-KBD] Keyboard detached\n"));
  }
  if (gated) {
    __atomic_clear(&usb_kbd_polling, __ATOMIC_RELEASE);
    if (__atomic_load_n(&usb_kbd_repoll, __ATOMIC_ACQUIRE))
      usb_kbd_poll();
  }
}

uint32_t usb_kbd_active_count(void) {
  uint32_t active = 0;
  for (int i = 0; i < kbd_count; i++) {
    if (keyboards[i].active)
      active++;
  }
  return active;
}

const char *usb_kbd_report_format(void) {
  for (int i = 0; i < kbd_count; i++) {
    struct usb_kbd_state *kbd = &keyboards[i];
    if (!kbd->active)
      continue;
    if (!kbd->report_format_known)
      return "waiting for first key report";
    return kbd->report_has_id ? "9-byte report with Report ID"
                              : "standard 8-byte boot format";
  }
  return "no keyboard detected";
}

void usb_kbd_poll(void) {
  __atomic_store_n(&usb_kbd_repoll, true, __ATOMIC_RELEASE);
  if (__atomic_test_and_set(&usb_kbd_polling, __ATOMIC_ACQUIRE))
    return;
  for (;;) {
    usb_kbd_poll_locked();
    __atomic_clear(&usb_kbd_polling, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&usb_kbd_repoll, __ATOMIC_ACQUIRE))
      return;
    if (__atomic_test_and_set(&usb_kbd_polling, __ATOMIC_ACQUIRE))
      return; // The new holder sees the request.
  }
}

static void usb_kbd_poll_locked(void) {
  __atomic_store_n(&usb_kbd_repoll, false, __ATOMIC_SEQ_CST);
  for (int i = 0; i < kbd_count; i++) {
    struct usb_kbd_state *kbd = &keyboards[i];
    if (!__atomic_load_n(&kbd->active, __ATOMIC_ACQUIRE))
      continue;
    if (!kbd->dev || !kbd->dev->connected)
      continue;

    if (kbd->generic_pipe) {
      if (!usb_interrupt_completed(kbd->generic_pipe)) {
        if (!kbd->generic_pipe->failing) {
          usb_kbd_handle_repeat(kbd);
        } else if (kbd->last_pressed_usage || kbd->prev_report.modifiers) {
          /* Probably unplugged with a key held: release it. */
          struct usb_kbd_report released = {0};
          usb_kbd_process_report(kbd, &released);
          kbd->last_pressed_usage = 0;
          kbd->repeat_deadline_ms = 0;
        }
        continue;
      }
      uint8_t *buf = kbd->generic_pipe->buffer;
      struct usb_kbd_report report;
      uint16_t report_len = kbd->generic_pipe->actual_length
                                ? kbd->generic_pipe->actual_length
                                : kbd->generic_pipe->buffer_len;
      usb_kbd_decode_report(kbd, buf, report_len, &report);
      bool changed = report.modifiers != kbd->prev_report.modifiers;
      for (int j = 0; !changed && j < 6; j++)
        changed = report.keys[j] != kbd->prev_report.keys[j];
      if (changed)
        usb_kbd_process_report(kbd, &report);
      else
        usb_kbd_handle_repeat(kbd);
      usb_interrupt_resubmit(kbd->generic_pipe);
      continue;
    }

    // EHCI path
    if (kbd->ehci_pipe) {
      if (!ehci_int_pipe_completed(kbd->ehci_pipe)) {
        usb_kbd_handle_repeat(kbd);
        continue;
      }

      uint8_t *buf = (uint8_t *)kbd->ehci_pipe->data_buf;
      struct usb_kbd_report report;
      usb_kbd_decode_report(kbd, buf, kbd->max_packet, &report);

      bool changed = (report.modifiers != kbd->prev_report.modifiers);
      if (!changed) {
        for (int j = 0; j < 6; j++) {
          if (report.keys[j] != kbd->prev_report.keys[j]) {
            changed = true;
            break;
          }
        }
      }

      if (changed)
        usb_kbd_process_report(kbd, &report);
      else
        usb_kbd_handle_repeat(kbd);

      ehci_int_pipe_resubmit(kbd->ehci_pipe);
      continue;
    }
  }
}

// Diagnostics (/proc/usb)

void usb_kbd_diag(struct usb_diag *d) {
  usb_diag_printf(d, "USB keyboard driver:\n");
  int active = 0;
  for (int i = 0; i < kbd_count; i++) {
    struct usb_kbd_state *kbd = &keyboards[i];
    if (!kbd->active)
      continue;
    active++;
    usb_diag_printf(d,
                    "  kbd%d: addr=%u iface=%u ep=0x%02X maxpkt=%u "
                    "interval=%u pipe=%s report=%s\n",
                    i, kbd->dev ? kbd->dev->address : 0, kbd->interface_number,
                    kbd->ep_addr, kbd->max_packet, kbd->interval,
                    kbd->generic_pipe ? "generic" :
                    (kbd->ehci_pipe ? "ehci" : "none"),
                    !kbd->report_format_known ? "unknown" :
                    (kbd->report_has_id ? "9-byte+report-id"
                                        : "8-byte boot"));
  }
  if (!active)
    usb_diag_printf(d, "  none active\n");
}
