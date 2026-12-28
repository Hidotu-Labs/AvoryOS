#include "usb_internal.h"

static bool usb_topology_selftest_requested(void);

/* True when `option` (for example "usb_storage_probe=1") is a whole word on
 * the kernel command line. */
bool usb_cmdline_has_option(const char *option) {
  extern const char *kernel_boot_cmdline;
  if (!kernel_boot_cmdline)
    return false;
  const char *p = kernel_boot_cmdline;
  size_t option_len = strlen(option);
  while ((p = strstr(p, option)) != NULL) {
    if ((p == kernel_boot_cmdline || p[-1] == ' ') &&
        (p[option_len] == '\0' || p[option_len] == ' '))
      return true;
    p += option_len;
  }
  return false;
}
struct usb_device *usb_devices[MAX_USB_DEVICES];
int usb_device_count = 0;
static uint32_t next_generation = 1;

/* Guards devices[], device_count and the topology fields of its entries.  It
 * is never held across enumeration, control transfers, or driver hooks. */
spinlock_t topo_lock = SPINLOCK_INIT;
#define USB_MAX_PORTS_PER_HUB 15
#define USB_MAX_BUSES 8
static const struct usb_hcd *bus_hcds[USB_MAX_BUSES];
static int bus_count = 0;

static bool usb_initialized = false;

void usb_init(void) {
  if (usb_initialized)
    return;
  usb_initialized = true;
  rust_usb_hub_init();
#ifdef USB_AUDIO_SELFTEST
  usb_audio_selftest();
#endif
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: Subsystem initialized.\n"));
  kprintf("[USB] core build %s %s\n", __DATE__, __TIME__);
  for (int i = 0; i < MAX_USB_DEVICES; i++)
    usb_devices[i] = NULL;
  if (usb_topology_selftest_requested())
    usb_topology_selftest();
}

const char *usb_speed_name(enum usb_speed speed) {
  switch (speed) {
  case USB_SPEED_LOW: return "Low-Speed";
  case USB_SPEED_FULL: return "Full-Speed";
  case USB_SPEED_HIGH: return "High-Speed";
  case USB_SPEED_SUPER: return "SuperSpeed";
  case USB_SPEED_SUPER_PLUS: return "SuperSpeedPlus";
  default: return "Unknown-Speed";
  }
}

bool usb_speed_is_low(enum usb_speed speed) { return speed == USB_SPEED_LOW; }

int usb_control_transfer(struct usb_device *dev,
                         struct usb_control_request *req, void *data,
                         uint16_t len) {
  if (!dev || !dev->hcd || !dev->connected ||
      (!dev->hcd->control_device && !dev->hcd->control_transfer))
    return -1;
  dev->hcd->stats.control_submitted++;
  int result;
  if (dev->hcd->control_device)
    result = dev->hcd->control_device(dev->hcd, dev, req, data, len);
  else
    result = dev->hcd->control_transfer(dev->hcd, dev->address, req, data,
                                        len, dev->speed);
  if (result < 0)
    dev->hcd->stats.control_failed++;
  else
    dev->hcd->stats.control_completed++;
  return result;
}

int usb_hid_get_report_descriptor(struct usb_device *dev, uint8_t iface_num,
                                  uint8_t *buf, uint16_t len) {
  if (!dev || !buf || !len)
    return -1;

  struct usb_control_request req;
  req.request_type = 0x81; /* IN | standard | interface */
  req.request = USB_REQ_GET_DESCRIPTOR;
  req.value = (0x22 << 8) | 0; /* HID report descriptor */
  req.index = iface_num;
  req.length = len;

  /* The device may send less than requested, and a failed transfer writes
   * nothing, so clear the tail.  Callers walk items until they run out of
   * buffer; 0x00 is not a valid item prefix, so zero padding is inert. */
  memset(buf, 0, len);
  int result = usb_control_transfer(dev, &req, buf, len);
  kprintf("[USB-HID] report descriptor iface=%u req_len=%u -> %s\n", iface_num,
        len, result < 0 ? "FAIL" : "ok");
  return result < 0 ? -1 : 0;
}

bool usb_hid_usage_matches(struct usb_device *dev, uint8_t iface_num,
                           uint8_t usage) {
  uint8_t buf[256];
  if (usb_hid_get_report_descriptor(dev, iface_num, buf, sizeof(buf)) < 0)
    return false;

  /* Minimal item walk: remember the last Usage Page; a Usage on the Generic
   * Desktop page (0x01) matching the requested usage identifies the
   * application collection (0x06 keyboard, 0x02 mouse, ...). */
  uint32_t usage_page = 0;
  uint32_t page_stack[4];
  uint8_t stack_depth = 0;
  uint32_t n = sizeof(buf);
  uint32_t i = 0;
  while (i < n) {
    uint8_t prefix = buf[i++];
    if (prefix == 0xFE) { /* long item: size follows, then payload */
      if (i + 1 >= n)
        break;
      uint8_t size = buf[i];
      i += (uint32_t)size + 1;
      continue;
    }
    uint8_t size = prefix & 0x03;
    uint8_t type = (prefix >> 2) & 0x03; /* 0 main, 1 global, 2 local */
    uint8_t tag = (prefix >> 4) & 0x0F;
    if (size == 3)
      size = 4; /* reserved encoding, treated as 4 bytes */
    if (i + size > n)
      break;
    uint32_t value = 0;
    for (uint8_t b = 0; b < size; b++)
      value |= (uint32_t)buf[i + b] << (8 * b);

    if (type == 1) { /* Global */
      if (tag == 0)
        usage_page = value; /* Usage Page */
      else if (tag == 10 && stack_depth < 4) /* Push */
        page_stack[stack_depth++] = usage_page;
      else if (tag == 11 && stack_depth > 0) /* Pop */
        usage_page = page_stack[--stack_depth];
    } else if (type == 2 && tag == 0) { /* Local: Usage */
      uint32_t page = (value >> 16) ? (value >> 16) : usage_page;
      uint32_t id = value & 0xFFFF;
      if (page == 0x01 && id == usage)
        return true;
    }
    i += size;
  }
  return false;
}

struct usb_interrupt_pipe *usb_interrupt_open(
    struct usb_device *dev, uint8_t endpoint, uint16_t max_packet,
    uint8_t interval, void *buffer, uint64_t buffer_phys) {
  if (!dev || !dev->connected || !dev->hcd || !dev->hcd->interrupt_open) {
    return NULL;
  }
  struct usb_interrupt_pipe *pipe = dev->hcd->interrupt_open(
      dev->hcd, dev, endpoint, max_packet, interval, buffer, buffer_phys);
  if (pipe) {
    pipe->completions = 0;
    pipe->errors = 0;
    pipe->zero_length = 0;
    pipe->last_completion = 0;
    pipe->last_length = 0;
  }
  return pipe;
}

bool usb_interrupt_completed(struct usb_interrupt_pipe *pipe) {
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->hcd ||
      !pipe->dev->hcd->interrupt_completed)
    return false;
  bool completed = pipe->dev->hcd->interrupt_completed(pipe->dev->hcd, pipe);
  if (completed) {
    uint16_t len = pipe->actual_length;
    pipe->dev->hcd->stats.interrupt_completed++;
    pipe->completions++;
    pipe->last_length = len;
    if (len == 0)
      pipe->zero_length++;
  }
  return completed;
}

int usb_interrupt_resubmit(struct usb_interrupt_pipe *pipe) {
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->hcd ||
      !pipe->dev->hcd->interrupt_resubmit) {
    return -1;
  }
  int result = pipe->dev->hcd->interrupt_resubmit(pipe->dev->hcd, pipe);
  return result;
}

void usb_interrupt_cancel(struct usb_interrupt_pipe *pipe) {
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->hcd)
    return;
  if (pipe->dev->hcd->interrupt_cancel)
    pipe->dev->hcd->interrupt_cancel(pipe->dev->hcd, pipe);
  pipe->active = false;
  pipe->dev->hcd->stats.cancellations++;
}

struct usb_isoch_stream *usb_isoch_open(struct usb_device *dev,
                                        uint8_t endpoint,
                                        uint16_t max_packet,
                                        uint8_t interval) {
  if (!dev || !dev->connected || !dev->hcd || !dev->hcd->isoch_open)
    return NULL;
  return dev->hcd->isoch_open(dev->hcd, dev, endpoint, max_packet, interval);
}

struct usb_isoch_stream *
usb_isoch_open_in(struct usb_device *dev, const struct usb_isoch_endpoint *ep) {
  if (!dev || !dev->connected || !dev->hcd || !dev->hcd->isoch_open_in || !ep ||
      !(ep->address & 0x80U) || !(ep->address & 0x0FU) || !ep->max_packet ||
      ep->max_packet > 1024 || !ep->interval || !ep->transactions ||
      !ep->interval_bytes || ep->interval_bytes > 49152)
    return NULL;
  return dev->hcd->isoch_open_in(dev->hcd, dev, ep);
}

int usb_isoch_submit(struct usb_isoch_stream *stream,
                     struct usb_isoch_packet *packet) {
  if (!stream ||
      !__atomic_load_n(&stream->active, __ATOMIC_ACQUIRE) || !stream->dev ||
      !packet ||
      !stream->dev->hcd || !stream->dev->hcd->isoch_submit ||
      !packet->buffer || !packet->buffer_phys || !packet->length)
    return -1;
  packet->actual_length = 0;
  packet->completion_code = 0;
  __atomic_store_n(&packet->completed, false, __ATOMIC_RELEASE);
  return stream->dev->hcd->isoch_submit(stream->dev->hcd, stream, packet);
}

void usb_isoch_poll(struct usb_isoch_stream *stream) {
  if (stream && stream->dev && stream->dev->hcd &&
      stream->dev->hcd->isoch_poll)
    stream->dev->hcd->isoch_poll(stream->dev->hcd, stream);
}

bool usb_isoch_completed(struct usb_isoch_packet *packet) {
  return packet && __atomic_load_n(&packet->completed, __ATOMIC_ACQUIRE);
}

bool usb_isoch_cancel(struct usb_isoch_stream *stream) {
  if (!stream)
    return false;
  if (!stream->dev)
    return true;
  if (!stream->dev->hcd)
    return false;
  if (stream->dev->hcd->isoch_cancel)
    return stream->dev->hcd->isoch_cancel(stream->dev->hcd, stream);
  return false;
}

int usb_hub_configure(struct usb_device *hub, uint8_t nports, bool multi_tt,
                      uint8_t tt_think_time) {
  int rc;
  if (!hub || !hub->connected || !hub->is_hub || !hub->hcd ||
      !hub->hcd->hub_configure)
    return -1;
  rc = hub->hcd->hub_configure(hub->hcd, hub, nports, multi_tt,
                               tt_think_time);
  if (rc == 0) {
    hub->num_ports = nports;
    hub->multi_tt = multi_tt;
  }
  return rc;
}

struct usb_bulk_pipe *usb_bulk_open(struct usb_device *dev, uint8_t endpoint,
                                    uint16_t max_packet, uint8_t max_burst) {
  if (!dev || !dev->connected || !dev->hcd || !dev->hcd->bulk_open ||
      !max_packet)
    return NULL;
  return dev->hcd->bulk_open(dev->hcd, dev, endpoint, max_packet, max_burst);
}

int usb_bulk_transfer(struct usb_bulk_pipe *pipe, void *buf, uint64_t phys,
                      uint32_t len, uint32_t *actual, uint32_t timeout_ms) {
  if (actual)
    *actual = 0;
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->connected ||
      !pipe->dev->hcd || !pipe->dev->hcd->bulk_transfer)
    return USB_BULK_GONE;
  return pipe->dev->hcd->bulk_transfer(pipe->dev->hcd, pipe, buf, phys, len,
                                       actual, timeout_ms);
}

int usb_clear_halt(struct usb_bulk_pipe *pipe) {
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->hcd ||
      !pipe->dev->hcd->bulk_clear_halt)
    return USB_BULK_GONE;
  struct usb_device *dev = pipe->dev;
  int res = dev->hcd->bulk_clear_halt(dev->hcd, pipe);
  if (res < 0)
    return res;
  struct usb_control_request req = {
      .request_type = 0x02, /* OUT | standard | endpoint */
      .request = USB_REQ_CLEAR_FEATURE,
      .value = 0, /* ENDPOINT_HALT */
      .index = pipe->endpoint,
      .length = 0,
  };
  return usb_control_transfer(dev, &req, NULL, 0) < 0 ? USB_BULK_ERR
                                                      : USB_BULK_OK;
}

void usb_bulk_close(struct usb_bulk_pipe *pipe) {
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->hcd ||
      !pipe->dev->hcd->bulk_close)
    return;
  pipe->dev->hcd->bulk_close(pipe->dev->hcd, pipe);
}

/* Bus numbers: the nth host controller to bring up a root port is bus n, as in
 * Linux's "1-3.2.4".  Entries are never removed.  Caller holds topo_lock. */
uint8_t usb_bus_number_locked(const struct usb_hcd *hcd, bool assign) {
  for (int i = 0; i < bus_count; i++)
    if (bus_hcds[i] == hcd)
      return (uint8_t)(i + 1);
  if (!assign || bus_count >= USB_MAX_BUSES)
    return 0;
  bus_hcds[bus_count++] = hcd;
  return (uint8_t)bus_count;
}

/* Fill the topology fields of dev, which the caller has zeroed.  `parent` is
 * NULL for a root port, in which case root_port0 is the 0-based root port.
 * Pure computation: it reads the parent and touches no table.  Returns -1 when
 * the attachment would exceed USB_MAX_DEPTH or the port is not a valid hub
 * port. */
int usb_topo_fill(struct usb_device *dev, struct usb_hcd *hcd,
                         struct usb_device *parent, uint8_t parent_port,
                         uint8_t root_port0, enum usb_speed speed) {
  if (!parent) {
    dev->parent = NULL;
    dev->parent_port = 0;
    dev->root_port = (uint8_t)(root_port0 + 1);
    dev->port = root_port0;
    dev->depth = 0;
    dev->route = 0;
  } else {
    if (!parent->connected || !parent->is_hub || parent->depth >= USB_MAX_DEPTH)
      return -1;
    if (parent_port < 1 || parent_port > USB_MAX_PORTS_PER_HUB)
      return -1;
    if (parent->num_ports && parent_port > parent->num_ports)
      return -1;
    dev->parent = parent;
    dev->parent_port = parent_port;
    dev->root_port = parent->root_port;
    dev->port = parent->port;
    dev->depth = (uint8_t)(parent->depth + 1);
    dev->route = parent->route |
                 ((uint32_t)parent_port << (4 * parent->depth));
  }
  dev->hcd = hcd;
  dev->speed = speed;

  /* Transaction translator: an LS or FS device is served by the TT of the
   * nearest HS hub above it.  Walk up until that hub; tt_port is the port on
   * that hub that leads down to this device's branch. */
  dev->tt_hub = NULL;
  dev->tt_port = 0;
  if (speed == USB_SPEED_LOW || speed == USB_SPEED_FULL) {
    struct usb_device *child = dev;
    for (struct usb_device *anc = dev->parent; anc; anc = anc->parent) {
      if (anc->speed == USB_SPEED_HIGH && anc->is_hub) {
        dev->tt_hub = anc;
        dev->tt_port = child->parent_port;
        break;
      }
      child = anc;
    }
  }
  return 0;
}

/* Find the connected device with the given identity, or NULL.  A root device
 * is identified by its root port (`port`); a child by its parent port. */
static struct usb_device *usb_topo_find_locked(struct usb_hcd *hcd,
                                               struct usb_device *parent,
                                               uint8_t port) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    struct usb_device *d = usb_devices[i];
    if (!d || d->hcd != hcd || d->parent != parent)
      continue;
    if (parent ? d->parent_port != port : d->port != port)
      continue;
    if (d->connected)
      return d;
  }
  return NULL;
}

/* Shared attach path for root ports (parent NULL) and hub children.  Table
 * edits happen under topo_lock; allocation, device_prepare and enumeration run
 * outside it. */
static int usb_device_attach(struct usb_hcd *hcd, struct usb_device *parent,
                             uint8_t parent_port, uint8_t root_port0,
                             enum usb_speed speed) {
  uint8_t identity = parent ? parent_port : root_port0;
  struct usb_device *spare = kmalloc(sizeof(struct usb_device));
  struct usb_device *dev = NULL;
  struct usb_device topo;
  char path[32];

  spinlock_acquire(&topo_lock);
  if (!parent)
    usb_bus_number_locked(hcd, true);
  memset(&topo, 0, sizeof(topo));
  if (usb_topo_fill(&topo, hcd, parent, parent_port, root_port0, speed) < 0) {
    spinlock_release(&topo_lock);
    if (spare)
      kfree(spare);
    return -1;
  }

  /* One device per identity: a duplicate discovery (port-status event racing
   * the boot scan) must not create a second entry whose enumeration resets the
   * port out from under the first one. */
  struct usb_device *existing = usb_topo_find_locked(hcd, parent, identity);
  if (existing && !existing->enumerate_failed) {
    spinlock_release(&topo_lock);
    if (spare)
      kfree(spare);
    return 0;
  }
  for (int i = 0; i < MAX_USB_DEVICES && !dev; i++) {
    struct usb_device *d = usb_devices[i];
    if (d && !d->connected && d->hcd == hcd && d->parent == parent &&
        (parent ? d->parent_port == identity : d->port == identity) &&
        usb_audio_device_reusable(d) && usb_video_device_reusable(d))
      dev = d;
  }
  if (!dev) {
    if (usb_device_count >= MAX_USB_DEVICES || !spare) {
      spinlock_release(&topo_lock);
      if (spare)
        kfree(spare);
      return -1;
    }
    dev = spare;
    spare = NULL;
    usb_devices[usb_device_count++] = dev;
  }
  if (spare)
    kfree(spare);

  *dev = topo;
  dev->connected = true;
  dev->generation = next_generation++;
  hcd->stats.devices_connected++;
  if (parent)
    usb_topo_format_path(path, usb_bus_number_locked(hcd, false), dev);
  spinlock_release(&topo_lock);

  if (parent) {
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: New device detected on "));
    kprintf("%s", (path));
    kprintf("%s", (" ("));
    kprintf("%s", (usb_speed_name(speed)));
    kprintf("%s", (")\n"));
  }

  if (hcd->device_prepare && hcd->device_prepare(hcd, dev) < 0) {
    spinlock_acquire(&topo_lock);
    dev->connected = false;
    spinlock_release(&topo_lock);
    kprintf("%s", ("[USB] Host controller failed to prepare device\n"));
    return -1;
  }

  usb_enumerate_device(dev);
  /* The hub driver owns retries for its children: only it can disable and
   * reset the port, and a device left at address 0 blocks its siblings. */
  if (parent && dev->enumerate_failed) {
    usb_hub_child_removed(parent, parent_port);
    return -1;
  }
  return 0;
}

void usb_device_discovered(struct usb_hcd *hcd, uint8_t port,
                           enum usb_speed speed) {
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: New device detected on port "));
  kprintf("%llu", (unsigned long long)(port + 1));
  kprintf("%s", (" ("));
  kprintf("%s", (usb_speed_name(speed)));
  kprintf("%s", (")\n"));
  (void)usb_device_attach(hcd, NULL, 0, port, speed);
}

int usb_hub_child_discovered(struct usb_device *hub, uint8_t port,
                             enum usb_speed speed) {
  if (!hub || !hub->hcd)
    return -1;
  return usb_device_attach(hub->hcd, hub, port, 0, speed);
}

void usb_delay_ms(uint64_t ms) {
  uint64_t until = lapic_timer_get_ms() + ms;
  while (lapic_timer_get_ms() < until)
    __asm__ volatile("pause" ::: "memory");
}

uint16_t usb_ep0_max_packet(const struct usb_device *dev) {
  if (usb_speed_is_low(dev->speed))
    return 8;
  switch (dev->desc.max_packet_size) {
  case 8:
  case 16:
  case 32:
  case 64:
    return dev->desc.max_packet_size;
  default: /* Not read yet: the first request is 8 bytes, so 64 is safe. */
    return 64;
  }
}

void usb_enumerate_device(struct usb_device *dev) {
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: Enumerating device...\n"));
  dev->enumerate_attempts++;
  dev->enumerate_failed = false;

  // USB 2.0 spec TRSTRCY: allow >=10 ms reset recovery before first GET_DESCRIPTOR.
  usb_delay_ms(15);

  struct usb_control_request req;

  // 1. Get first 8 bytes of Device Descriptor to get max packet size
  req.request_type = 0x80; // IN
  req.request = USB_REQ_GET_DESCRIPTOR;
  req.value = (USB_DESC_DEVICE << 8);
  req.index = 0;
  req.length = 8;

  int res = usb_control_transfer(dev, &req, &dev->desc, 8);
  if (res < 0) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " USB: Failed to get device descriptor (8 bytes)\n"));
    dev->enumerate_failed = true;
    return;
  }

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: Max Packet Size: "));
  kprintf("%llu", (unsigned long long)(dev->desc.max_packet_size));
  kprintf("%s", ("\n"));

  // 2. Set Address
  static uint32_t next_usb_addr = 1;
  uint32_t raw_addr = __atomic_fetch_add(&next_usb_addr, 1, __ATOMIC_RELAXED);
  uint8_t new_addr = (uint8_t)((raw_addr % 127U) + 1U);
  req.request_type = 0x00;         // OUT
  req.request = USB_REQ_SET_ADDRESS;
  req.value = new_addr;
  req.index = 0;
  req.length = 0;

  if (dev->hcd->address_device) {
    res = dev->hcd->address_device(dev->hcd, dev, new_addr);
    if (res == 0 && dev->address == 0)
      res = -1;
  } else if (dev->address != 0) {
    res = 0;
  } else {
    res = usb_control_transfer(dev, &req, NULL, 0);
    if (res == 0)
      dev->address = new_addr;
  }
  if (res < 0) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " USB: Failed to set address\n"));
    dev->enumerate_failed = true;
    return;
  }

  usb_delay_ms(5);

  // 3. Get Full Device Descriptor
  req.request_type = 0x80; // IN
  req.request = USB_REQ_GET_DESCRIPTOR;
  req.value = (USB_DESC_DEVICE << 8);
  req.index = 0;
  req.length = 18;

  res = usb_control_transfer(dev, &req, &dev->desc, 18);
  if (res < 0) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " USB: Failed to get full device descriptor\n"));
    dev->enumerate_failed = true;
    return;
  }

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: Device Vendor: "));
  kprintf("0x%08X", (unsigned)(dev->desc.vendor_id));
  kprintf("%s", (" Product: "));
  kprintf("0x%08X", (unsigned)(dev->desc.product_id));
  kprintf("%s", ("\n"));
  rust_usb_device_probe(dev, dev->desc.vendor_id, dev->desc.product_id);

  /* USB hubs (class 0x09) are not enumerated yet: the devices attached to
   * their downstream ports are invisible to the host drivers.  Detect and
   * report them so a machine where the keyboard is on a root port and the
   * mouse is behind an internal hub is diagnosable from /proc/usb. */
  if (dev->desc.device_class == 0x09) {
    dev->claimed_by = USB_CLAIM_HUB;
    dev->is_hub = true;
    /* The Rust hub driver sets the configuration, powers the ports and
     * reports children back through usb_hub_child_discovered. */
    rust_usb_hub_probe(dev);
    return;
  }

  bool keyboard = usb_kbd_probe(dev);
  bool mouse = usb_mouse_probe(dev);
  struct usb_audio_playback_desc audio_playback;
  bool audio_supported = usb_audio_discover(dev, &audio_playback);
  if (audio_supported)
    usb_audio_device_discovered(dev, &audio_playback);
  bool video = !keyboard && !mouse && usb_video_discover(dev);
  if (video)
    dev->claimed_by |= USB_CLAIM_VIDEO;
  if (keyboard) {
    dev->claimed_by |= USB_CLAIM_KBD;
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: Keyboard driver attached\n"));
  }
  if (mouse) {
    dev->claimed_by |= USB_CLAIM_MOUSE;
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " USB: Mouse driver attached\n"));
  }
  if (audio_supported)
    kprintf("[USB-AUDIO] UAC1 playback descriptor matched: iface=%u alt=%u "
          "ep=0x%02X maxpkt=%u interval=%u sync=%s; configuration unchanged\n",
          audio_playback.interface_number, audio_playback.alternate_setting,
          audio_playback.endpoint_address, audio_playback.max_packet_size,
          audio_playback.interval,
          ((audio_playback.endpoint_attributes >> 2) & 3) == 3
              ? "synchronous" : "adaptive");
  /* Skipped when the C BOT self-test owns mass-storage interfaces. */
  if (!keyboard && !mouse && !audio_supported && !video &&
      !usb_cmdline_has_option("usb_storage_probe=1") &&
      rust_usb_storage_probe(dev))
    dev->claimed_by |= USB_CLAIM_STORAGE;
  if (!keyboard && !mouse && !audio_supported && !video &&
      !(dev->claimed_by & USB_CLAIM_STORAGE))
    kprintf("[USB] no driver claimed vid=0x%04X pid=0x%04X class=0x%02X "
          "(kbd=%u mouse=%u)\n",
          dev->desc.vendor_id, dev->desc.product_id, dev->desc.device_class,
          keyboard ? 1 : 0, mouse ? 1 : 0);
}

/* Run only after every host controller's initial root-port scan has finished.
 * Keeping this out of device-discovery callbacks makes the opt-in transport
 * exercise safe from IRQ and hotplug contexts. */
void usb_audio_boot_smoke(void) {
  for (int i = 0; i < usb_device_count; i++)
    usb_audio_probe_smoke(usb_devices[i]);
}

/* Same contract as usb_audio_boot_smoke(): after every controller's root-port
 * scan, in task context. */
void usb_storage_boot_smoke(void) {
  for (int i = 0; i < usb_device_count; i++)
    usb_storage_probe_smoke(usb_devices[i]);
}

static bool usb_topology_selftest_requested(void) {
  extern const char *kernel_boot_cmdline;
  if (!kernel_boot_cmdline)
    return false;
  const char *p = kernel_boot_cmdline;
  const char *option = "usb_topology_selftest=1";
  size_t option_len = strlen(option);
  while ((p = strstr(p, option)) != NULL) {
    if ((p == kernel_boot_cmdline || p[-1] == ' ') &&
        (p[option_len] == '\0' || p[option_len] == ' '))
      return true;
    p += option_len;
  }
  return false;
}
