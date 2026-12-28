#include "usb_mouse_internal.h"

// USB Descriptor Types (shared with usb_kbd.c)

struct usb_config_descriptor_m {
  uint8_t length;
  uint8_t type;
  uint16_t total_length;
  uint8_t num_interfaces;
  uint8_t config_value;
  uint8_t config_string_idx;
  uint8_t attributes;
  uint8_t max_power;
} __attribute__((packed));

struct usb_interface_descriptor_m {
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

struct usb_endpoint_descriptor_m {
  uint8_t length;
  uint8_t type;
  uint8_t endpoint_address;
  uint8_t attributes;
  uint16_t max_packet_size;
  uint8_t interval;
} __attribute__((packed));

#define USB_CLASS_HID 0x03
#define USB_SUBCLASS_BOOT 0x01
#define USB_PROTOCOL_KEYBOARD 0x01
#define USB_PROTOCOL_MOUSE 0x02

#define USB_REQ_SET_IDLE_M 0x0A
#define HID_MAX_CANDIDATES 4

/* The candidate array holds one full HID layout per interface (several KB
 * each).  Probing runs on 16 KB kernel stacks, including the hub worker's,
 * where it used to overflow into neighbouring pages, so it lives on the
 * heap. */
static bool usb_mouse_probe_with(struct usb_device *dev,
                                 struct mouse_candidate *candidates);

void hid_log_layout(const struct hid_mouse_layout *l) {
  kprintf("%s", ("[USB-MOUSE] Layout: "));
  kprintf("%s", (l->has_report_id ? "report-id, " : "no report-id, "));
  kprintf("%llu", (unsigned long long)(l->report_count));
  kprintf("%s", (" report(s), "));
  kprintf("%llu", (unsigned long long)(l->button_count));
  kprintf("%s", (" button(s)\n"));
  if (l->dropped_fields) {
    kprintf("%s", ("[USB-MOUSE] WARNING: dropped "));
    kprintf("%llu", (unsigned long long)(l->dropped_fields));
    kprintf("%s", (" mouse field(s): raise HID_MAX_FIELDS\n"));
  }

  for (uint8_t r = 0; r < HID_MAX_REPORTS; r++) {
    const struct hid_mouse_report *rep = &l->reports[r];
    if (!rep->used)
      continue;
    kprintf("%s", ("[USB-MOUSE]   report id="));
    kprintf("%llu", (unsigned long long)(rep->id));
    kprintf("%s", (" size="));
    kprintf("%llu", (unsigned long long)((rep->total_bits + 7) / 8));
    kprintf("%s", (" bytes, fields:"));
    for (uint8_t f = 0; f < rep->field_count; f++) {
      const struct hid_mouse_field *field = &rep->fields[f];
      kprintf("%s", (" "));
      kprintf("%s", (hid_field_name(field->kind)));
      if (field->kind == HID_FIELD_BUTTON) {
        kprintf("%s", ("#"));
        kprintf("%llu", (unsigned long long)(field->button_index + 1));
      }
      kprintf("%s", ("@"));
      kprintf("%llu", (unsigned long long)(field->bit_offset));
      kprintf("%s", ("+"));
      kprintf("%llu", (unsigned long long)(field->bit_size));
      if (field->is_signed)
        kprintf("%s", ("s"));
    }
    kprintf("%s", ("\n"));
  }
}
#define USB_MOUSE_REPORT_LOGS 8

struct usb_mouse_state usb_mouse_mice[MAX_USB_MICE];
int mouse_count = 0;
struct thread *usb_mouse_worker_thread;

// Report decoding

static uint32_t hid_extract_bits(const uint8_t *buf, uint32_t bit_offset,
                                 uint8_t bit_size) {
  uint32_t value = 0;
  for (uint8_t i = 0; i < bit_size && i < 32; i++) {
    uint32_t bit = bit_offset + i;
    if (buf[bit >> 3] & (1u << (bit & 7)))
      value |= 1u << i;
  }
  return value;
}

static int32_t hid_field_value(const uint8_t *buf,
                               const struct hid_mouse_field *f,
                               uint32_t base_bits) {
  uint32_t raw =
      hid_extract_bits(buf, base_bits + f->bit_offset, f->bit_size);
  if (f->is_signed && f->bit_size > 0 && f->bit_size < 32) {
    uint32_t sign = 1u << (f->bit_size - 1);
    if (raw & sign)
      raw |= ~((1u << f->bit_size) - 1);
  }
  return (int32_t)raw;
}

static int32_t hid_absolute_coord(int32_t value,
                                  const struct hid_mouse_field *field) {
  int64_t range = (int64_t)field->logical_max - field->logical_min;
  if (range <= 0)
    return 0;
  int64_t offset = (int64_t)value - field->logical_min;
  if (offset < 0) offset = 0;
  if (offset > range) offset = range;
  return (int32_t)(offset * 32767 / range);
}

// Extract one report's fields into a delta.  Returns false when the transfer
// is not the mouse report (unknown report ID) or is too short to hold it.
// True when a packet matches a layout's report ID and is long enough for that
// report.  Used to detect a device that ignored SET_PROTOCOL(boot) and kept
// sending its report-protocol format.
static bool hid_report_matches(const struct hid_mouse_layout *l,
                               const uint8_t *buf, uint16_t len) {
  if (!l || !l->valid || !buf || len == 0)
    return false;
  uint8_t id = 0;
  uint32_t base_bits = 0;
  if (l->has_report_id) {
    id = buf[0];
    base_bits = 8;
  }
  for (uint8_t i = 0; i < HID_MAX_REPORTS; i++) {
    if (!l->reports[i].used || l->reports[i].id != id)
      continue;
    return (uint32_t)len * 8 >= base_bits + l->reports[i].total_bits;
  }
  return false;
}

bool usb_mouse_parse_report(struct usb_mouse_state *ms,
                                   const uint8_t *buf, uint16_t len,
                                   struct hid_mouse_delta *out) {
  memset(out, 0, sizeof(*out));
  if (!buf || len == 0)
    return false;

  /* Adapt to the format the device actually sends.  A boot-capable device
   * left in boot protocol by firmware sends 3/4-byte reports; one in report
   * protocol sends its leading report ID.  Detect both directions from the
   * packet instead of trusting a protocol request. */
  if (ms->using_boot) {
    if (ms->have_report_layout &&
        hid_report_matches(&ms->report_layout, buf, len)) {
      ms->layout = ms->report_layout;
      ms->using_boot = false;
      ms->boot_layout = false;
      kprintf("%s", ("[USB-MOUSE] Switching to report layout\n"));
    }
  } else if (ms->boot_capable && len <= 4 &&
             !hid_report_matches(&ms->layout, buf, len)) {
    hid_build_boot_layout(&ms->layout, ms->max_packet);
    ms->using_boot = true;
    ms->boot_layout = true;
    kprintf("%s", ("[USB-MOUSE] Short reports: using boot layout\n"));
  }

  const struct hid_mouse_layout *layout = &ms->layout;
  if (!layout->valid) {
    ms->parse_failures++;
    return false;
  }

  /* Remember the raw report for /proc/usb before any interpretation. */
  ms->last_report_len = len > sizeof(ms->last_report)
                            ? (uint8_t)sizeof(ms->last_report)
                            : (uint8_t)len;
  memcpy(ms->last_report, buf, ms->last_report_len);

  uint8_t report_id = 0;
  uint32_t base_bits = 0;
  if (layout->has_report_id) {
    report_id = buf[0];
    base_bits = 8;
  }

  const struct hid_mouse_report *rep = NULL;
  for (uint8_t i = 0; i < HID_MAX_REPORTS; i++) {
    if (layout->reports[i].used && layout->reports[i].id == report_id) {
      rep = &layout->reports[i];
      break;
    }
  }
  if (!rep || (uint32_t)len * 8 < base_bits + rep->total_bits) {
    ms->unknown_reports++;
    ms->parse_failures++;
    if (ms->unknown_reports <= 16) {
      kprintf("[USB-MOUSE] Unrecognized report len=%u id=%u expected_id=%u "
            "expected_bits=%u has_report_id=%u\n",
            len, report_id,
            rep ? rep->id : usb_mouse_layout_report_id(layout),
            rep ? rep->total_bits : 0, layout->has_report_id ? 1 : 0);
    }
    return false; // Not the mouse report, or a truncated transfer
  }

  for (uint8_t i = 0; i < rep->field_count; i++) {
    const struct hid_mouse_field *f = &rep->fields[i];
    /* Optional trailing fields (a wheel byte absent from a 3-byte boot
     * report) are skipped rather than read past the transfer. */
    if (base_bits + f->bit_offset + f->bit_size > (uint32_t)len * 8)
      continue;
    int32_t value = hid_field_value(buf, f, base_bits);
    switch (f->kind) {
    case HID_FIELD_X:
      if (f->is_absolute) {
        out->absolute_x = true;
        out->x = hid_absolute_coord(value, f);
        if (ms->abs_x_valid)
          out->dx += value - ms->abs_x;
        ms->abs_x = value;
        ms->abs_x_valid = true;
      } else {
        out->dx += value;
      }
      break;
    case HID_FIELD_Y:
      if (f->is_absolute) {
        out->absolute_y = true;
        out->y = hid_absolute_coord(value, f);
        if (ms->abs_y_valid)
          out->dy += value - ms->abs_y;
        ms->abs_y = value;
        ms->abs_y_valid = true;
      } else {
        out->dy += value;
      }
      break;
    case HID_FIELD_WHEEL:
      out->wheel += value;
      break;
    case HID_FIELD_PAN:
      out->pan += value;
      break;
    case HID_FIELD_BUTTON:
      if (value)
        out->buttons |= 1u << f->button_index;
      break;
    default:
      break;
    }
  }

  out->valid = true;
  return true;
}

// Last probe failure, reported at /proc/usb.  Real hardware has no serial
// capture by default, so the reason a mouse was not claimed must survive boot.
const char *mouse_last_probe_failure = "not probed";

// SET_IDLE(0,0): report only on change.  Linux's usbhid sends this right
// before reading the report descriptor; the device's interrupt reporting is
// unchanged without it, but matching the proven sequence removes a variable.
static int usb_mouse_set_idle(struct usb_device *dev, uint8_t iface) {
  struct usb_control_request req;
  req.request_type = 0x21; // Host-to-device, class, interface
  req.request = USB_REQ_SET_IDLE_M;
  req.value = 0; // duration 0, report ID 0
  req.index = iface;
  req.length = 0;
  return usb_control_transfer(dev, &req, NULL, 0);
}

// GET_PROTOCOL (HID 7.2.4) is optional; the parsed report descriptor remains
// available when a device stalls this request.
static int usb_mouse_get_protocol(struct usb_device *dev, uint8_t iface,
                                  uint8_t *value) {
  uint8_t buf[2];
  memset(buf, 0, sizeof(buf));
  struct usb_control_request req;
  req.request_type = 0xA1; // Device-to-host, class, interface
  req.request = 0x03;      // GET_PROTOCOL
  req.value = 0;
  req.index = iface;
  req.length = 1;
  int result = usb_control_transfer(dev, &req, buf, 1);
  if (value)
    *value = buf[0];
  kprintf("[USB-MOUSE] GET_PROTOCOL iface=%u -> res=%d value=%u\n", iface,
        result, buf[0]);
  return result;
}

// CLEAR_FEATURE(ENDPOINT_HALT).  Firmware or a previous OS hand-off can leave
// the interrupt endpoint halted; without this the pipe never completes.
static int usb_mouse_clear_halt(struct usb_device *dev, uint8_t ep_addr) {
  struct usb_control_request req;
  req.request_type = 0x02; // Host-to-device, standard, endpoint
  req.request = USB_REQ_CLEAR_FEATURE;
  req.value = 0; // ENDPOINT_HALT
  req.index = ep_addr;
  req.length = 0;
  return usb_control_transfer(dev, &req, NULL, 0);
}

bool usb_mouse_probe(struct usb_device *dev) {
  if (!dev || !dev->hcd)
    return false;
  struct mouse_candidate *candidates =
      kmalloc(sizeof(*candidates) * HID_MAX_CANDIDATES);
  if (!candidates)
    return false;
  bool claimed = usb_mouse_probe_with(dev, candidates);
  kfree(candidates);
  return claimed;
}

static bool usb_mouse_probe_with(struct usb_device *dev,
                                 struct mouse_candidate *candidates) {

  kprintf("[USB-MOUSE] probe begin addr=%u port=%u speed=%s hcd=%s vid=0x%04X "
        "pid=0x%04X class=0x%02X\n",
        dev->address, dev->port + 1, usb_speed_name(dev->speed),
        dev->hcd->name ? dev->hcd->name : "?", dev->desc.vendor_id,
        dev->desc.product_id, dev->desc.device_class);

  int state_index = -1;
  for (int i = 0; i < mouse_count; i++)
    if (!usb_mouse_mice[i].active) {
      state_index = i;
      break;
    }
  if (state_index < 0 && mouse_count < MAX_USB_MICE)
    state_index = mouse_count++;
  if (state_index < 0)
    return false;
  kprintf("[USB-MOUSE] using state slot %d (mouse_count=%d)\n", state_index,
        mouse_count);

  // 1. Read the Configuration Descriptor
  uint8_t config_buf[256];
  struct usb_control_request req;
  req.request_type = 0x80;
  req.request = USB_REQ_GET_DESCRIPTOR;
  req.value = (USB_DESC_CONFIGURATION << 8) | 0;
  req.index = 0;
  req.length = 9;

  int header_res = usb_control_transfer(dev, &req, config_buf, 9);
  if (header_res < 9) {
    kprintf("%s", ("[USB-MOUSE] Failed to get config descriptor header\n"));
    return false;
  }

  struct usb_config_descriptor_m *cfg =
      (struct usb_config_descriptor_m *)config_buf;
  uint16_t total_len = cfg->total_length;
  if (total_len > sizeof(config_buf))
    total_len = sizeof(config_buf);
  kprintf("[USB-MOUSE] config total_len=%u num_interfaces=%u config_value=%u "
        "attributes=0x%02X max_power=%u\n",
        cfg->total_length, cfg->num_interfaces, cfg->config_value,
        cfg->attributes, cfg->max_power);

  req.length = total_len;
  int full_res = usb_control_transfer(dev, &req, config_buf, total_len);
  if (full_res < 0) {
    kprintf("%s", ("[USB-MOUSE] Failed to get full config descriptor\n"));
    return false;
  }
  if ((uint16_t)full_res < total_len)
    total_len = (uint16_t)full_res;

  // 2. Walk interfaces and collect HID mouse candidates with their interrupt
  //    IN endpoints.  The report descriptor is deliberately NOT fetched here:
  //    class requests to an unconfigured device STALL on some real hardware
  //    (Linux fetches report descriptors only after SET_CONFIGURATION).
  int candidate_count = 0;
  struct mouse_candidate *current = NULL;

  uint16_t offset = cfg->length;
  while (offset + 2 <= total_len) {
    uint8_t desc_len = config_buf[offset];
    uint8_t desc_type = config_buf[offset + 1];

    if (desc_len == 0)
      break;
    if (desc_len < 2 || offset + desc_len > total_len)
      break;

    if (desc_type == USB_DESC_INTERFACE && desc_len >= 9) {
      struct usb_interface_descriptor_m *iface =
          (struct usb_interface_descriptor_m *)&config_buf[offset];
      current = NULL;

      kprintf("%s", ("[USB-MOUSE] Interface: class="));
      kprintf("0x%08X", (unsigned)(iface->interface_class));
      kprintf("%s", (" subclass="));
      kprintf("0x%08X", (unsigned)(iface->interface_subclass));
      kprintf("%s", (" protocol="));
      kprintf("0x%08X", (unsigned)(iface->interface_protocol));
      kprintf("%s", ("\n"));

      if (iface->interface_class == USB_CLASS_HID &&
          iface->interface_protocol != USB_PROTOCOL_KEYBOARD &&
          candidate_count < HID_MAX_CANDIDATES) {
        struct mouse_candidate *cand = &candidates[candidate_count];
        memset(cand, 0, sizeof(*cand));
        cand->iface_num = iface->interface_number;
        cand->protocol = iface->interface_protocol;
        cand->subclass = iface->interface_subclass;
        cand->alt_setting = iface->alternate_setting;
        cand->boot_capable = iface->interface_protocol == USB_PROTOCOL_MOUSE &&
                             iface->interface_subclass == USB_SUBCLASS_BOOT;
        current = cand;
        candidate_count++;
      } else {
      }
    } else if (desc_type == USB_DESC_ENDPOINT && desc_len >= 7 && current &&
               current->ep_addr == 0) {
      struct usb_endpoint_descriptor_m *ep =
          (struct usb_endpoint_descriptor_m *)&config_buf[offset];

      // Only want Interrupt IN endpoints
      if ((ep->attributes & 0x03) == 0x03 && (ep->endpoint_address & 0x80)) {
        current->ep_addr = ep->endpoint_address;
        current->ep_number = ep->endpoint_address & 0x0F;
        current->max_packet = ep->max_packet_size;
        current->interval = ep->interval;

        kprintf("%s", ("[USB-MOUSE] Interrupt IN endpoint: addr="));
        kprintf("0x%08X", (unsigned)(current->ep_addr));
        kprintf("%s", (" maxpkt="));
        kprintf("%llu", (unsigned long long)(current->max_packet));
        kprintf("%s", (" interval="));
        kprintf("%llu", (unsigned long long)(current->interval));
        kprintf("%s", ("\n"));
      } else {
      }
    }

    offset += desc_len;
  }

  // Keep only candidates with a usable endpoint.
  int usable = 0;
  for (int i = 0; i < candidate_count; i++) {
    if (!candidates[i].ep_addr || !candidates[i].max_packet) {
      continue;
    }
    if (candidates[i].max_packet > 1024)
      candidates[i].max_packet = 1024;
    if (usable != i)
      candidates[usable] = candidates[i];
    usable++;
  }
  candidate_count = usable;
  if (!candidate_count) {
    mouse_last_probe_failure = "no HID mouse interface with interrupt IN";
    kprintf("%s", ("[USB-MOUSE] No HID mouse interface found\n"));
    return false;
  }

  // 3. SET_CONFIGURATION before touching interface class requests.
  if (!dev->configured || dev->configuration_value != cfg->config_value) {
    req.request_type = 0x00;
    req.request = USB_REQ_SET_CONFIGURATION;
    req.value = cfg->config_value;
    req.index = 0;
    req.length = 0;

    if (usb_control_transfer(dev, &req, NULL, 0) < 0) {
      mouse_last_probe_failure = "SET_CONFIGURATION failed";
      kprintf("%s", ("[USB-MOUSE] SET_CONFIGURATION failed\n"));
      return false;
    }
    dev->configuration_value = cfg->config_value;
    dev->configured = true;
  } else {
  }

  // Small settle delay
  lapic_timer_sleep(1);

  // 4. Fetch and parse each candidate's report descriptor.  Retry once: a
  //    device that just changed configuration can NAK/STALL the first
  //    request.  No class requests are issued first: the Logitech receiver
  //    STALLs SET_IDLE, and a STALL on the control endpoint makes the
  //    following descriptor fetch fail too.  1024 bytes covers the large
  //    descriptors gaming mice ship; the parse stops at the descriptor end.
  for (int i = 0; i < candidate_count; i++) {
    struct mouse_candidate *cand = &candidates[i];
    uint8_t desc[1024];
    int res = -1;
    for (int attempt = 0; attempt < 2 && res < 0; attempt++) {
      res = usb_hid_get_report_descriptor(dev, cand->iface_num, desc,
                                          sizeof(desc));
      if (res < 0)
        lapic_timer_sleep(1);
    }
    if (res < 0) {
      kprintf("%s", ("[USB-MOUSE] Report descriptor fetch failed for iface "));
      kprintf("%llu", (unsigned long long)(cand->iface_num));
      kprintf("%s", ("\n"));
      continue;
    }
    cand->layout_ok = hid_parse_mouse_layout(desc, sizeof(desc), &cand->layout);
    if (!cand->layout_ok)
      kprintf("%s", ("[USB-MOUSE] No mouse collection in report descriptor\n"));
  }

  // 5. Pick a candidate: a decodable layout wins; otherwise a boot-capable
  //    interface can still be driven with the synthesized boot layout.
  //    Boot-capable interfaces are preferred because they can fall back.
  int best = -1;
  for (int i = 0; i < candidate_count; i++) {
    if (!candidates[i].layout_ok)
      continue;
    if (best < 0 || (candidates[i].boot_capable && !candidates[best].boot_capable))
      best = i;
  }
  if (best < 0) {
    for (int i = 0; i < candidate_count; i++) {
      if (!candidates[i].boot_capable)
        continue;
      best = i;
      break;
    }
  }
  if (best < 0) {
    mouse_last_probe_failure = "no decodable report layout";
    kprintf("%s", ("[USB-MOUSE] No decodable report layout\n"));
    return false;
  }
  struct mouse_candidate *chosen = &candidates[best];

  kprintf("%s", ("[USB-MOUSE] HID mouse detected (iface="));
  kprintf("%llu", (unsigned long long)(chosen->iface_num));
  kprintf("%s", (", protocol="));
  kprintf("%llu", (unsigned long long)(chosen->protocol));
  kprintf("%s", (", layout="));
  kprintf("%s", (chosen->layout_ok ? "report" : "boot-fallback"));
  kprintf("%s", (")\n"));

  // 6. Do NOT send SET_PROTOCOL.  Linux's usbhid never sends it, and the
  //    Logitech Unifying receiver's mouse interface stops forwarding reports
  //    when a protocol request is issued on the device.  The bus reset in
  //    enumeration leaves the device in report protocol, so the parsed report
  //    layout is correct; if firmware left it in boot protocol the decoder
  //    notices the short reports and switches automatically.  (SET_IDLE(0,0)
  //    was already sent before the report descriptor fetch, like Linux.)
  struct hid_mouse_layout report_layout = chosen->layout;
  struct hid_mouse_layout layout = report_layout;
  bool using_boot = false;

  if (!layout.valid && chosen->boot_capable) {
    hid_build_boot_layout(&layout, chosen->max_packet);
    using_boot = true;
    kprintf("%s", ("[USB-MOUSE] Using boot protocol fallback layout\n"));
  }

  if (!layout.valid) {
    mouse_last_probe_failure = "no usable layout";
    kprintf("%s", ("[USB-MOUSE] No usable report layout\n"));
    return false;
  }

  // 6b. SET_IDLE(0,0) *after* the report descriptor has been read.  The
  //     receiver STALLs this request, so issuing it first would poison the
  //     control endpoint for the descriptor fetch.  Its failure is harmless:
  //     idle only controls repeat reports, not movement.
  int set_idle_result = usb_mouse_set_idle(dev, chosen->iface_num);

  // 6b2. GET_PROTOCOL: 0 = boot, 1 = report.  Purely diagnostic, but it is
  //      the first thing to check when reports do not match the layout.
  uint8_t protocol_value = 0xFF;
  int get_protocol_result =
      usb_mouse_get_protocol(dev, chosen->iface_num, &protocol_value);

  // 6c. Ask the device for its current input report.  This is the decisive
  //     test for a silent interrupt endpoint: a receiver with a live mouse
  //     answers here even while the interrupt pipe is quiet, while one with
  //     no active mouse returns zeros or STALLs.  The result is reported at
  //     /proc/usb.  Use the parsed report ID: report ID 0 is invalid on a
  //     device that only declares report ID 2, and the guaranteed STALL would
  //     poison EP0 for every request that follows.
  uint16_t get_report_id = 0;
  for (uint8_t r = 0; r < HID_MAX_REPORTS; r++) {
    if (layout.reports[r].used) {
      get_report_id = layout.reports[r].id;
      break;
    }
  }
  uint8_t get_report[16];
  memset(get_report, 0, sizeof(get_report));
  struct usb_control_request greq;
  greq.request_type = 0xA1; // IN | class | interface
  greq.request = 0x01;      // GET_REPORT
  greq.value = 0x0100 | get_report_id; // Input report, parsed report ID
  greq.index = chosen->iface_num;
  greq.length = sizeof(get_report);
  int8_t get_report_result =
      (int8_t)usb_control_transfer(dev, &greq, get_report, sizeof(get_report));

  // 8. Some devices put the interrupt endpoint in a non-default alternate
  //    setting; without SET_INTERFACE the pipe would be configured but the
  //    device would never report.
  if (chosen->alt_setting != 0) {
    struct usb_control_request alt_req;
    alt_req.request_type = 0x01; // Host-to-device, standard, interface
    alt_req.request = 0x0B;      // SET_INTERFACE
    alt_req.value = chosen->alt_setting;
    alt_req.index = chosen->iface_num;
    alt_req.length = 0;
    if (usb_control_transfer(dev, &alt_req, NULL, 0) < 0)
      kprintf("%s", ("[USB-MOUSE] SET_INTERFACE failed (non-fatal)\n"));
  } else {
  }

  hid_log_layout(&layout);

  // 9. Allocate the DMA report buffer.  Keep it below 4GB: 32-bit-only
  //    controllers (UHCI, OHCI) would otherwise DMA to a
  //    truncated address.
  uint64_t phys;
  void *buf = dma_alloc_page_flags(DMA_FLAG_32BIT, &phys);
  if (!buf) {
    mouse_last_probe_failure = "DMA buffer allocation failed";
    kprintf("%s", ("[USB-MOUSE] Failed to allocate DMA buffer\n"));
    return false;
  }
  memset(buf, 0, 4096);

  // 10. Fill in the mouse state.
  struct usb_mouse_state *ms = &usb_mouse_mice[state_index];
  memset(ms, 0, sizeof(*ms));
  ms->dev = dev;
  ms->ep_addr = chosen->ep_addr;
  ms->ep_number = chosen->ep_number;
  ms->max_packet = chosen->max_packet;
  ms->interval = chosen->interval;
  ms->interface_number = chosen->iface_num;
  ms->report_buf = buf;
  ms->report_buf_phys = phys;
  ms->layout = layout;
  ms->report_layout = report_layout;
  ms->have_report_layout = report_layout.valid;
  ms->boot_capable = chosen->boot_capable;
  ms->using_boot = using_boot;
  ms->boot_layout = !chosen->layout_ok || using_boot;
  ms->halt_result = 0; // updated below if a recovery attempt is made
  ms->transport = "none";
  ms->attach_ms = lapic_timer_get_ms();
  ms->get_report_result = get_report_result;
  memcpy(ms->get_report, get_report, sizeof(ms->get_report));
  ms->get_protocol_result = (uint32_t)get_protocol_result;
  ms->get_protocol_value = protocol_value;
  ms->set_idle_result = (uint32_t)set_idle_result;
  ms->active = true;
  /* Publish capabilities at attachment, even before the first movement.
   * Converting tablet positions into relative deltas makes Xorg accelerate
   * them and creates a host/guest cursor feedback loop in QEMU GTK. */
  for (uint8_t r = 0; r < HID_MAX_REPORTS; r++) {
    bool abs_x = false, abs_y = false;
    for (uint8_t f = 0; f < layout.reports[r].field_count; f++) {
      const struct hid_mouse_field *field = &layout.reports[r].fields[f];
      if (!field->is_absolute || field->logical_max <= field->logical_min)
        continue;
      abs_x |= field->kind == HID_FIELD_X;
      abs_y |= field->kind == HID_FIELD_Y;
    }
    if (abs_x && abs_y) {
      ms->absolute_pointer = true;
      mouse_configure_absolute(true);
      break;
    }
  }

  kprintf("%s", ("[USB-MOUSE] GET_REPORT(input) "));
  if (get_report_result < 0) {
    kprintf("%s", ("failed - device returned no data\n"));
  } else {
    kprintf("%s", ("ok\n"));
  }

  // 11. Start the interrupt transfer.  If opening the pipe fails, try one
  //     recovery pass that clears a stale endpoint halt (firmware or a
  //     previous driver can leave one behind) and open again.  Configure
  //     Endpoint normally resets the endpoint, so this is only a fallback.
  int8_t halt_result = 0;
  ms->generic_pipe = usb_interrupt_open(
      dev, ms->ep_addr, ms->max_packet, ms->interval, ms->report_buf,
      ms->report_buf_phys);
  if (!ms->generic_pipe) {
    halt_result = (int8_t)usb_mouse_clear_halt(dev, chosen->ep_addr);
    ms->halt_result = halt_result;
    if (halt_result >= 0) {
      ms->generic_pipe = usb_interrupt_open(
          dev, ms->ep_addr, ms->max_packet, ms->interval, ms->report_buf,
          ms->report_buf_phys);
    }
  }
  if (ms->generic_pipe) {
    ms->transport = "generic";
    kprintf("%s", ("[USB-MOUSE] Generic HCD interrupt pipe active\n"));
  } else {
    // EHCI path — check if this device is on an EHCI controller
    for (int ci = 0; ci < ehci_get_controller_count(); ci++) {
      struct ehci_controller *ehc = ehci_get_controller(ci);
      if (ehc && dev->hcd->priv == ehc) {
        ms->ehci_pipe = ehci_setup_int_in(
            ehc, dev->address, ms->ep_number, ms->max_packet, ms->interval,
            usb_speed_is_low(dev->speed), ms->report_buf, ms->report_buf_phys);
        if (ms->ehci_pipe) {
          ms->transport = "ehci";
        } else
          kprintf("%s", ("[USB-MOUSE] Failed to set up EHCI interrupt pipe\n"));
        break;
      }
    }
  }

  kprintf("%s", ("[USB-MOUSE] Mouse driver attached (addr="));
  kprintf("%llu", (unsigned long long)(dev->address));
  kprintf("%s", (", ep="));
  kprintf("%llu", (unsigned long long)(ms->ep_number));
  kprintf("%s", (", iface="));
  kprintf("%llu", (unsigned long long)(ms->interface_number));
  kprintf("%s", (", transport="));
  kprintf("%s", (ms->transport));
  kprintf("%s", (")\n"));

  mouse_last_probe_failure = "none";
  usb_mouse_wake_worker();
  return true;
}
