/*
 * USB HID Mouse Driver
 *
 * Unlike the previous boot-protocol-only implementation, this driver parses
 * each HID interface's report descriptor and decodes whatever the device
 * actually sends.  That covers the three layouts seen in the wild:
 *
 *   1. Report protocol with a report ID prefix and 12/16-bit axes (gaming
 *      mice, wireless receivers, HID++ devices).
 *   2. Report protocol without a report ID (classic 3/4-byte layout).
 *   3. Boot protocol (3/4-byte layout), used as a fallback when the report
 *      descriptor cannot be fetched or parsed but the interface advertises
 *      boot-mouse capability (subclass 1, protocol 2).
 *
 * The descriptor parser tracks report IDs, per-report bit offsets, variable
 * fields (X/Y/wheel/pan/buttons), signedness and relative vs absolute axes,
 * so a report is extracted field by field instead of assuming byte offsets.
 *
 * Interrupt transfers are handled by the HCD:
 *   - xHCI (or any HCD exposing the generic pipe API) via usb_interrupt_open.
 *
 * Decoded motion/buttons are handed to mouse_apply_report(), which updates
 * the shared mouse state and pushes evdev events for Xorg.
 */

#include "usb_mouse_internal.h"

// HID report descriptor item constants

#define HID_ITEM_LONG 0xFE
#define HID_MAX_USAGES 32

#define HID_USAGE_PAGE_GENERIC_DESKTOP 0x01
#define HID_USAGE_PAGE_BUTTON 0x09
#define HID_GD_POINTER 0x01
#define HID_GD_MOUSE 0x02
#define HID_GD_X 0x30
#define HID_GD_Y 0x31
#define HID_GD_WHEEL 0x38
#define HID_GD_PAN 0x39

// HID report descriptor parser
//
// Walks the item stream once and records the mouse-related fields of the
// application collection(s) whose usage is Generic Desktop Mouse/Pointer.
// Padding and non-mouse fields still advance the per-report bit offset.

struct hid_parser {
  uint32_t usage_page;
  int32_t logical_min;
  int32_t logical_max;
  uint32_t report_size;
  uint32_t report_count;
  uint8_t report_id;
  bool has_report_id;

  uint32_t usages[HID_MAX_USAGES];
  uint8_t usage_count;
  uint32_t usage_min;
  uint32_t usage_max;
  bool usage_range;

  uint8_t collection_depth;
  uint8_t mouse_depth;
  bool in_mouse;

  struct {
    uint32_t usage_page;
    int32_t logical_min;
    int32_t logical_max;
    uint32_t report_size;
    uint32_t report_count;
  } stack[4];
  uint8_t stack_depth;
};

static int32_t hid_sign_extend(uint32_t value, uint8_t size) {
  switch (size) {
  case 1:
    return (int8_t)(value & 0xFF);
  case 2:
    return (int16_t)(value & 0xFFFF);
  case 4:
    return (int32_t)value;
  default:
    return (int32_t)value;
  }
}

static void hid_clear_locals(struct hid_parser *p) {
  p->usage_count = 0;
  p->usage_range = false;
  p->usage_min = 0;
  p->usage_max = 0;
}

static struct hid_mouse_report *hid_report_slot(struct hid_mouse_layout *l,
                                                uint8_t id, bool create) {
  for (uint8_t i = 0; i < HID_MAX_REPORTS; i++) {
    if (l->reports[i].used && l->reports[i].id == id)
      return &l->reports[i];
  }
  if (!create)
    return NULL;
  for (uint8_t i = 0; i < HID_MAX_REPORTS; i++) {
    if (!l->reports[i].used) {
      memset(&l->reports[i], 0, sizeof(l->reports[i]));
      l->reports[i].used = true;
      l->reports[i].id = id;
      return &l->reports[i];
    }
  }
  return NULL;
}

static uint32_t hid_usage_at(const struct hid_parser *p, uint32_t index) {
  if (p->usage_count) {
    if (index < p->usage_count)
      return p->usages[index];
    return p->usages[p->usage_count - 1];
  }
  if (p->usage_range) {
    if (p->usage_min + index <= p->usage_max)
      return p->usage_min + index;
    return p->usage_max;
  }
  return 0;
}

static void hid_parse_input(struct hid_parser *p, struct hid_mouse_layout *l,
                            uint32_t flags) {
  uint32_t count = p->report_count;
  uint32_t size = p->report_size;
  if (!count || !size || size > 32)
    goto done;

  struct hid_mouse_report *rep = hid_report_slot(l, p->report_id, true);
  if (!rep)
    goto done;

  /* HID Input item flag bits: 0 = Data/Constant (0 means Data), 1 = Array/
     Variable (1 means Variable), 2 = Absolute/Relative (1 means Relative). */
  bool data = (flags & 0x01) == 0;
  bool variable = (flags & 0x02) != 0;
  bool relative = (flags & 0x04) != 0;
  uint32_t offset = rep->bit_offset;

  for (uint32_t i = 0; i < count; i++) {
    uint32_t usage = hid_usage_at(p, i);
    uint16_t page =
        (usage >> 16) ? (uint16_t)(usage >> 16) : (uint16_t)p->usage_page;
    uint16_t id = (uint16_t)(usage & 0xFFFF);

    if (p->in_mouse && data && variable) {
      uint8_t kind = HID_FIELD_NONE;
      if (page == HID_USAGE_PAGE_GENERIC_DESKTOP) {
        if (id == HID_GD_X)
          kind = HID_FIELD_X;
        else if (id == HID_GD_Y)
          kind = HID_FIELD_Y;
        else if (id == HID_GD_WHEEL)
          kind = HID_FIELD_WHEEL;
        else if (id == HID_GD_PAN)
          kind = HID_FIELD_PAN;
      } else if (page == HID_USAGE_PAGE_BUTTON && id >= 1 && id <= 16) {
        kind = HID_FIELD_BUTTON;
      }

      if (kind != HID_FIELD_NONE) {
        if (rep->field_count < HID_MAX_FIELDS) {
          struct hid_mouse_field *f = &rep->fields[rep->field_count++];
          f->kind = kind;
          f->button_index = (uint8_t)(id - 1);
          f->bit_offset = offset;
          f->bit_size = (uint8_t)size;
          f->is_signed = p->logical_min < 0;
          f->is_absolute = (kind == HID_FIELD_X || kind == HID_FIELD_Y) &&
                           !relative;
          f->logical_min = p->logical_min;
          f->logical_max = p->logical_max;
        } else {
          /* Dropping a field silently would turn a 16-button receiver into a
           * pointer that can never move; count it so the probe can say so. */
          if (rep->dropped_fields < 255)
            rep->dropped_fields++;
        }
      }
    }

    offset += size;
    if (offset > 0x00FFFFFFU) {
      offset = 0x00FFFFFFU;
      break;
    }
  }

  rep->bit_offset = offset;
  if (offset > rep->total_bits)
    rep->total_bits = offset;

done:
  hid_clear_locals(p);
}

bool hid_parse_mouse_layout(const uint8_t *desc, uint32_t len,
                                   struct hid_mouse_layout *out) {
  memset(out, 0, sizeof(*out));

  struct hid_parser p;
  memset(&p, 0, sizeof(p));

  uint32_t i = 0;
  while (i < len) {
    uint8_t prefix = desc[i++];
    if (prefix == HID_ITEM_LONG) {
      if (i + 1 >= len)
        break;
      uint8_t size = desc[i];
      i += (uint32_t)size + 1;
      continue;
    }

    uint8_t size = prefix & 0x03;
    if (size == 3)
      size = 4; // Reserved encoding, treated as 4 bytes
    uint8_t type = (prefix >> 2) & 0x03; // 0 main, 1 global, 2 local
    uint8_t tag = (prefix >> 4) & 0x0F;
    if (i + size > len)
      break;

    uint32_t value = 0;
    for (uint8_t b = 0; b < size; b++)
      value |= (uint32_t)desc[i + b] << (8 * b);
    i += size;

    if (type == 0) { /* Main */
      if (tag == 8) { /* Input */
        hid_parse_input(&p, out, value);
      } else if (tag == 10) { /* Collection */
        p.collection_depth++;
        if ((value & 0xFF) == 0x01 /* Application */ && p.usage_count) {
          uint32_t usage = p.usages[0];
          uint16_t page = (usage >> 16) ? (uint16_t)(usage >> 16)
                                        : (uint16_t)p.usage_page;
          uint16_t id = (uint16_t)(usage & 0xFFFF);
          if (page == HID_USAGE_PAGE_GENERIC_DESKTOP &&
              (id == HID_GD_MOUSE || id == HID_GD_POINTER)) {
            p.in_mouse = true;
            p.mouse_depth = p.collection_depth;
          }
        }
        hid_clear_locals(&p);
      } else if (tag == 12) { /* End Collection */
        if (p.in_mouse && p.collection_depth == p.mouse_depth)
          p.in_mouse = false;
        if (p.collection_depth)
          p.collection_depth--;
        hid_clear_locals(&p);
      } else { /* Output, Feature, reserved */
        hid_clear_locals(&p);
      }
    } else if (type == 1) { /* Global */
      switch (tag) {
      case 0:
        p.usage_page = value;
        break;
      case 1:
        p.logical_min = hid_sign_extend(value, size);
        break;
      case 2:
        p.logical_max = p.logical_min < 0 ? hid_sign_extend(value, size)
                                        : (int32_t)value;
        break;
      case 7:
        p.report_size = value;
        break;
      case 8:
        p.report_id = (uint8_t)value;
        p.has_report_id = true;
        break;
      case 9:
        p.report_count = value;
        break;
      case 10: /* Push */
        if (p.stack_depth < 4) {
          p.stack[p.stack_depth].usage_page = p.usage_page;
          p.stack[p.stack_depth].logical_min = p.logical_min;
          p.stack[p.stack_depth].logical_max = p.logical_max;
          p.stack[p.stack_depth].report_size = p.report_size;
          p.stack[p.stack_depth].report_count = p.report_count;
          p.stack_depth++;
        }
        break;
      case 11: /* Pop */
        if (p.stack_depth) {
          p.stack_depth--;
          p.usage_page = p.stack[p.stack_depth].usage_page;
          p.logical_min = p.stack[p.stack_depth].logical_min;
          p.logical_max = p.stack[p.stack_depth].logical_max;
          p.report_size = p.stack[p.stack_depth].report_size;
          p.report_count = p.stack[p.stack_depth].report_count;
        }
        break;
      default:
        break;
      }
    } else if (type == 2) { /* Local */
      if (tag == 0) {
        if (p.usage_count < HID_MAX_USAGES)
          p.usages[p.usage_count++] = value;
      } else if (tag == 1) {
        p.usage_min = value;
        p.usage_range = true;
      } else if (tag == 2) {
        p.usage_max = value;
        p.usage_range = true;
      }
    }
  }

  // Keep only reports that carry at least one mouse field.
  uint8_t buttons = 0;
  uint8_t used_reports = 0;
  uint8_t dropped = 0;
  for (uint8_t r = 0; r < HID_MAX_REPORTS; r++) {
    struct hid_mouse_report *rep = &out->reports[r];
    if (!rep->used)
      continue;
    if (!rep->field_count) {
      rep->used = false;
      continue;
    }
    used_reports++;
    dropped += rep->dropped_fields;
    for (uint8_t f = 0; f < rep->field_count; f++) {
      if (rep->fields[f].kind == HID_FIELD_BUTTON &&
          rep->fields[f].button_index + 1 > buttons)
        buttons = (uint8_t)(rep->fields[f].button_index + 1);
    }
  }

  out->has_report_id = p.has_report_id;
  out->report_count = used_reports;
  out->button_count = buttons > 16 ? 16 : buttons;
  out->dropped_fields = dropped;
  out->valid = used_reports > 0;
  return out->valid;
}

// Synthesize the mandatory 3-byte boot mouse report layout.  Byte 0 holds the
// buttons, bytes 1/2 signed X/Y.  A fourth wheel byte is included when the
// endpoint is large enough because many boot-capable mice keep sending it.
void hid_build_boot_layout(struct hid_mouse_layout *l,
                                  uint16_t max_packet) {
  memset(l, 0, sizeof(*l));
  l->valid = true;
  l->has_report_id = false;
  l->report_count = 1;
  l->button_count = 3;

  struct hid_mouse_report *rep = &l->reports[0];
  rep->used = true;
  rep->id = 0;

  for (uint8_t b = 0; b < 3; b++) {
    struct hid_mouse_field *f = &rep->fields[rep->field_count++];
    f->kind = HID_FIELD_BUTTON;
    f->button_index = b;
    f->bit_offset = b;
    f->bit_size = 1;
  }

  struct hid_mouse_field *x = &rep->fields[rep->field_count++];
  x->kind = HID_FIELD_X;
  x->bit_offset = 8;
  x->bit_size = 8;
  x->is_signed = true;

  struct hid_mouse_field *y = &rep->fields[rep->field_count++];
  y->kind = HID_FIELD_Y;
  y->bit_offset = 16;
  y->bit_size = 8;
  y->is_signed = true;

  rep->total_bits = 24;
  if (max_packet >= 4) {
    /* Wheel is not part of the boot protocol; many devices still send it as a
     * fourth byte.  Keep the field but leave total_bits at 24 so a 3-byte
     * report is still accepted, and let the per-field bounds check skip the
     * wheel when the packet is short. */
    struct hid_mouse_field *w = &rep->fields[rep->field_count++];
    w->kind = HID_FIELD_WHEEL;
    w->bit_offset = 24;
    w->bit_size = 8;
    w->is_signed = true;
  }
}

const char *hid_field_name(uint8_t kind) {
  switch (kind) {
  case HID_FIELD_X:
    return "X";
  case HID_FIELD_Y:
    return "Y";
  case HID_FIELD_WHEEL:
    return "wheel";
  case HID_FIELD_PAN:
    return "pan";
  case HID_FIELD_BUTTON:
    return "button";
  default:
    return "?";
  }
}
