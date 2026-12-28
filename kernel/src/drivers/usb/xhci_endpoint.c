#include "xhci_internal.h"
#define XHCI_TRB_SETUP_STAGE 2U
#define XHCI_TRB_DATA_STAGE 3U
#define XHCI_TRB_STATUS_STAGE 4U
#define XHCI_TRB_IDT (1U << 6)
#define XHCI_TRB_CHAIN (1U << 4)
#define XHCI_TRB_DIR_IN (1U << 16)
#define XHCI_PORT_PR (1U << 4)
#define XHCI_PORT_WPR (1U << 31)

static uint64_t xhci_ep0_enqueue(struct xhci_slot *slot, uint64_t parameter,
                                 uint32_t status, uint32_t control,
                                 bool defer_ownership) {
  uint16_t index = slot->ep0_enqueue;
  struct xhci_trb *trb = &slot->ep0_ring[index];
  trb->parameter = parameter;
  trb->status = status;
  trb->control = control | (defer_ownership ? (slot->ep0_cycle ^ 1U)
                                             : slot->ep0_cycle);
  uint64_t phys = slot->ep0_ring_phys + index * sizeof(*trb);
  slot->ep0_enqueue++;
  if (slot->ep0_enqueue == XHCI_RING_TRBS - 1) {
    slot->ep0_ring[XHCI_RING_TRBS - 1].control =
        XHCI_TRB_TYPE(XHCI_TRB_LINK) | slot->ep0_cycle | (1U << 1);
    slot->ep0_enqueue = 0;
    slot->ep0_cycle ^= 1;
  }
  return phys;
}

static bool xhci_recover_ep0(struct xhci_controller *hc,
                             struct xhci_slot *slot) {
  /* Skip every TRB left in the failed control TD. */
  uint64_t dequeue = slot->ep0_ring_phys +
                     slot->ep0_enqueue * sizeof(struct xhci_trb);
  return xhci_recover_endpoint(hc, slot->id, 1, dequeue, slot->ep0_cycle);
}

static int xhci_control_device_locked(struct usb_hcd *hcd,
                                      struct usb_device *dev,
                                      struct usb_control_request *req,
                                      void *data, uint16_t len) {
  struct xhci_controller *hc = hcd->priv;
  struct xhci_slot *slot = dev->hcd_data;
  if (!slot || !slot->enabled || !req || len > 4096)
    return -1;
  uint64_t setup = 0;
  memcpy(&setup, req, sizeof(*req));
  bool in = (req->request_type & 0x80U) != 0;
  hc->debug_stage = "EP0 transfer";
  hc->debug_last_ep0_request = req->request;
  hc->debug_last_ep0_value = req->value;
  hc->debug_last_ep0_length = len;
  uint8_t attempt = 0;

retry:
  attempt++;
  hc->debug_stage = attempt == 1 ? "EP0 transfer" : "EP0 retry";
  if (in && len)
    memset(slot->control_buffer, 0, len);
  uint32_t trt = len ? (in ? 3U : 2U) : 0U;
  uint16_t setup_index = slot->ep0_enqueue;
  uint8_t setup_cycle = slot->ep0_cycle;
  xhci_ep0_enqueue(slot, setup, 8,
                   XHCI_TRB_TYPE(XHCI_TRB_SETUP_STAGE) | XHCI_TRB_IDT |
                       (trt << 16),
                   true);
  uint64_t data_trb = 0;
  if (len) {
    if (!in && data)
      memcpy(slot->control_buffer, data, len);
    data_trb = xhci_ep0_enqueue(slot, slot->control_buffer_phys, len,
                               XHCI_TRB_TYPE(XHCI_TRB_DATA_STAGE) |
                                   (in ? XHCI_TRB_DIR_IN | XHCI_TRB_ISP : 0),
                               false);
  }
  uint64_t status_trb = xhci_ep0_enqueue(
      slot, 0, 0, XHCI_TRB_TYPE(XHCI_TRB_STATUS_STAGE) | XHCI_TRB_IOC |
                      ((!len || !in) ? XHCI_TRB_DIR_IN : 0),
      false);
  spinlock_acquire(&hc->event_lock);
  hc->last_ep0_event_trb = 0;
  hc->last_ep0_event_code = 0;
  hc->ep0_data_trb = data_trb;
  hc->ep0_data_residual = 0;
  spinlock_release(&hc->event_lock);
  if (hc->debug_ep0_logs < 24) {
    hc->debug_ep0_logs++;
  }
  /* Publish the complete control TD atomically. The Setup TRB was written
     with the inverse cycle bit so a fast physical xHC could not consume it
     while its Data and Status stages were still being constructed. */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  slot->ep0_ring[setup_index].control =
      (slot->ep0_ring[setup_index].control & ~XHCI_TRB_CYCLE) | setup_cycle;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  hc->doorbells[slot->id] = 1;
  uint64_t transfer_deadline = lapic_timer_get_ms() + XHCI_WAIT_MS;
  while (lapic_timer_get_ms() < transfer_deadline) {
    uint64_t seq = __atomic_load_n(&hc->events_seen, __ATOMIC_ACQUIRE);
    xhci_drain_events(hc, 0);
    spinlock_acquire(&hc->event_lock);
    uint64_t event_trb = hc->last_ep0_event_trb;
    uint8_t cc = hc->last_ep0_event_code;
    uint32_t residual = hc->ep0_data_residual;
    spinlock_release(&hc->event_lock);
    /* An error is reported against the Setup or Data TRB, not necessarily the
       IOC Status TRB. Waiting only for status turns a prompt transaction error
       into a misleading timeout. */
    if (event_trb && cc != XHCI_COMPLETION_SUCCESS &&
        cc != XHCI_COMPLETION_SHORT_PACKET) {
      hc->debug_stage = "EP0 transaction error";
      kprintf("%s", ("[XHCI] EP0 TD failed before status: completion="));
      kprintf("%llu", (unsigned long long)(cc));
      kprintf("%s", (" attempt="));
      kprintf("%llu", (unsigned long long)(attempt));
      kprintf("%s", ("\n"));
      /* A STALL (or any transaction error) halts EP0.  Always reset it and
       * move the dequeue past the failed TD, including on the last attempt:
       * returning with EP0 halted makes every later control transfer time out
       * (which is exactly how a benign SET_IDLE STALL killed GET_REPORT). */
      bool recovered = xhci_recover_ep0(hc, slot);
      if (attempt < 3 && recovered)
        goto retry;
      if (!recovered)
        kprintf("%s", ("[XHCI] EP0 recovery failed; endpoint left halted\n"));
      return -1;
    }
    if (event_trb == status_trb) {
      if (in && data && len)
      {
        /* Do not allow the compiler or CPU to move payload reads ahead of the
           event-ring completion observed above. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (uint8_t n = 0; n < 8 && n < len; n++)
          hc->debug_ep0_data[n] = ((uint8_t *)slot->control_buffer)[n];

        /* A successful Status Stage is not useful if a controller/device
           returned no descriptor payload. Retry invalid descriptor headers;
           this also handles devices needing a little more address recovery.
           Only standard descriptors (device/configuration/string) carry a
           length/type header - HID report descriptors (0x22) are raw item
           streams whose second byte is an item tag, so validating those
           against the request type would reject every valid mouse. */
        uint8_t desc_type = req->value >> 8;
        bool standard_descriptor = desc_type == USB_DESC_DEVICE ||
                                   desc_type == USB_DESC_CONFIGURATION ||
                                   desc_type == USB_DESC_STRING;
        if (req->request == USB_REQ_GET_DESCRIPTOR && standard_descriptor &&
            len >= 2 &&
            (((uint8_t *)slot->control_buffer)[0] < 2 ||
             ((uint8_t *)slot->control_buffer)[1] != desc_type)) {
          hc->debug_stage = "invalid descriptor payload";
          kprintf("%s", ("[XHCI] Invalid descriptor payload, retrying\n"));
          if (attempt < 3) {
            xhci_delay_ms(10);
            goto retry;
          }
          return -1;
        }
        memcpy(data, slot->control_buffer, len);
      }
      hc->debug_stage = "EP0 completed";
      return residual <= len ? (int)(len - residual) : 0;
    }
    xhci_wait_event_or_relax(hc, seq);
  }
  hc->timeouts++;
  hc->debug_stage = "EP0 timeout";
  hc->debug_usbcmd = mmio_read32(hc->op, XHCI_USBCMD);
  hc->debug_usbsts = mmio_read32(hc->op, XHCI_USBSTS);
  kprintf("%s", ("[XHCI] EP0 transfer timed out\n"));
  /* The TD may still be owned by the xHC; Reset Endpoint stops it and Set TR
   * Dequeue makes EP0 usable for the next request instead of leaving it
   * wedged forever. */
  xhci_recover_ep0(hc, slot);
  return -1;
}

int xhci_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                               struct usb_control_request *req, void *data,
                               uint16_t len) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  if (!hc || __atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE))
    return -1;
  if (!xhci_wait_lock(&hc->control_busy))
    return -1;
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE)) {
    xhci_wait_unlock(&hc->control_busy);
    return -1;
  }
  int result = xhci_control_device_locked(hcd, dev, req, data, len);
  xhci_wait_unlock(&hc->control_busy);
  return result;
}

void xhci_parse_protocols(struct xhci_controller *hc, uint32_t hcc1) {
  uint32_t xecp = (hcc1 >> 16) & 0xFFFFU; /* extended-capability offset (DW) */
  for (int guard = 0; xecp && guard < 64; guard++) {
    uint32_t cap = mmio_read32(hc->cap, xecp * 4);
    uint8_t id = (uint8_t)(cap & 0xFFU);
    uint8_t next = (uint8_t)((cap >> 8) & 0xFFU);
    if (id == 2) { /* Supported Protocol */
      uint8_t major = (uint8_t)((cap >> 24) & 0xFFU);
      uint32_t info = mmio_read32(hc->cap, xecp * 4 + 8);
      uint8_t offset = (uint8_t)(info & 0xFFU);
      uint8_t count = (uint8_t)((info >> 8) & 0xFFU);
      for (uint16_t p = offset; p < (uint16_t)offset + count && p >= 1 && p <= 256;
           p++) {
        uint8_t bit = (uint8_t)(1U << ((p - 1) & 7));
        if (major >= 3)
          hc->usb3_ports[(p - 1) >> 3] |= bit;
        else
          hc->usb3_ports[(p - 1) >> 3] &= (uint8_t)~bit;
      }
      kprintf("[XHCI] protocol caps: rev=%u ports %u..%u (%s)\n", major, offset,
            (unsigned)(offset + count - 1), major >= 3 ? "USB3" : "USB2");
    }
    if (!next)
      break;
    xecp = next;
  }
}

static bool xhci_port_reset_with(struct xhci_controller *hc, uint8_t port,
                                 uint32_t reset) {
  uint32_t offset = XHCI_PORTSC + port * 0x10U;
  uint32_t ps = mmio_read32(hc->op, offset);
  mmio_write32(hc->op, offset, xhci_port_neutral(ps) | reset);
  uint64_t reset_deadline = lapic_timer_get_ms() + XHCI_WAIT_MS;
  while (lapic_timer_get_ms() < reset_deadline) {
    ps = mmio_read32(hc->op, offset);
    if (!(ps & reset) && (ps & XHCI_PORT_PED)) {
      mmio_write32(hc->op, offset,
                   xhci_port_neutral(ps) | XHCI_PORT_CHANGE_MASK);
      /* USB 2.0 devices require reset recovery before the first request;
       * 10ms is the minimum and some receivers need more. */
      xhci_delay_ms(50);
      hc->debug_portsc[port] = mmio_read32(hc->op, offset);
      hc->debug_port_result[port] = 2;
      hc->debug_stage = "port reset complete";
      return true;
    }
    io_wait();
  }
  hc->debug_portsc[port] = ps;
  return false;
}

bool xhci_reset_port(struct xhci_controller *hc, uint8_t port) {
  uint32_t offset = XHCI_PORTSC + port * 0x10U;
  uint32_t ps = mmio_read32(hc->op, offset);
  hc->debug_stage = "port reset begin";
  hc->debug_last_port = port;
  hc->debug_portsc[port] = ps;
  if (!(ps & XHCI_PORT_CCS))
    return false;
  if (!(ps & XHCI_PORT_PP)) {
    mmio_write32(hc->op, offset, xhci_port_neutral(ps) | XHCI_PORT_PP);
    /* Allow root-port power and an attached device to become stable. */
    xhci_delay_ms(100);
    ps = mmio_read32(hc->op, offset);
    hc->debug_portsc[port] = ps;
    if (!(ps & XHCI_PORT_CCS))
      return false;
  }
  /* The speed field is 0 until a SuperSpeed link trains, so the reset type
   * must come from the port's Supported Protocol capability (USB2 vs USB3).
   * Choosing by speed gave USB3 ports a bus reset and they never trained. */
  bool usb3 = (hc->usb3_ports[port >> 3] & (1U << (port & 7))) != 0;
  uint32_t first = usb3 ? XHCI_PORT_WPR : XHCI_PORT_PR;
  if (xhci_port_reset_with(hc, port, first))
    return true;
  /* The protocol bitmap can be incomplete on some controllers; try the other
   * reset type once before giving up on the port. */
  kprintf("[XHCI] port %u: %s reset did not enable, trying %s\n", port + 1,
        usb3 ? "warm" : "bus", usb3 ? "bus" : "warm");
  if (xhci_port_reset_with(hc, port, usb3 ? XHCI_PORT_PR : XHCI_PORT_WPR))
    return true;
  hc->debug_port_result[port] = 3;
  hc->debug_stage = "port reset timeout";
  return false;
}

void xhci_enumerate_ports(struct xhci_controller *hc) {
  uint8_t max_ports = hc->max_ports;
  bool reset_pending[256] = {0};
  uint32_t reset_flag[256] = {0};
  bool any_power_up = false;
  uint8_t pending_count = 0;

  for (uint8_t port = 0; port < max_ports; port++) {
    if (port < 32 && (hc->connected_ports & (1U << port)))
      continue;
    uint32_t offset = XHCI_PORTSC + port * 0x10U;
    uint32_t ps = mmio_read32(hc->op, offset);
    hc->debug_portsc[port] = ps;
    hc->debug_port_result[port] = (ps & XHCI_PORT_CCS) ? 1 : 0;
    if (!(ps & XHCI_PORT_CCS))
      continue;
    if (port < 32) {
      hc->connected_ports |= 1U << port;
      hc->pending_ports &= ~(1U << port);
    }
    if (!(ps & XHCI_PORT_PP)) {
      mmio_write32(hc->op, offset, xhci_port_neutral(ps) | XHCI_PORT_PP);
      any_power_up = true;
    }
    reset_pending[port] = true;
    pending_count++;
  }

  if (!pending_count)
    return;

  if (any_power_up)
    xhci_delay_ms(100);

  /* Assert port reset across all connected ports together. */
  for (uint8_t port = 0; port < max_ports; port++) {
    if (!reset_pending[port])
      continue;
    uint32_t offset = XHCI_PORTSC + port * 0x10U;
    uint32_t ps = mmio_read32(hc->op, offset);
    hc->debug_stage = "port reset begin";
    hc->debug_last_port = port;
    hc->debug_portsc[port] = ps;
    if (!(ps & XHCI_PORT_CCS)) {
      reset_pending[port] = false;
      if (port < 32)
        hc->connected_ports &= ~(1U << port);
      continue;
    }
    bool usb3 = (hc->usb3_ports[port >> 3] & (1U << (port & 7))) != 0;
    uint32_t first = usb3 ? XHCI_PORT_WPR : XHCI_PORT_PR;
    reset_flag[port] = first;
    mmio_write32(hc->op, offset, xhci_port_neutral(ps) | first);
  }

  /* Wait for all asserted port resets to complete in parallel. */
  bool reset_ok[256] = {0};
  uint8_t remaining = 0;
  for (uint8_t port = 0; port < max_ports; port++) {
    if (reset_pending[port])
      remaining++;
  }

  uint64_t reset_deadline = lapic_timer_get_ms() + XHCI_WAIT_MS;
  while (remaining > 0 && lapic_timer_get_ms() < reset_deadline) {
    for (uint8_t port = 0; port < max_ports; port++) {
      if (!reset_pending[port] || reset_ok[port])
        continue;
      uint32_t offset = XHCI_PORTSC + port * 0x10U;
      uint32_t ps = mmio_read32(hc->op, offset);
      if (!(ps & reset_flag[port]) && (ps & XHCI_PORT_PED)) {
        mmio_write32(hc->op, offset,
                     xhci_port_neutral(ps) | XHCI_PORT_CHANGE_MASK);
        reset_ok[port] = true;
        remaining--;
      }
    }
    if (remaining > 0)
      hal_cpu_relax();
  }

  /* Single shared USB 2.0 TRSTRCY recovery delay for all reset ports. */
  bool any_ok = false;
  for (uint8_t port = 0; port < max_ports; port++) {
    if (reset_ok[port]) {
      any_ok = true;
      hc->debug_portsc[port] = mmio_read32(hc->op, XHCI_PORTSC + port * 0x10U);
      hc->debug_port_result[port] = 2;
      hc->debug_stage = "port reset complete";
    }
  }
  if (any_ok)
    xhci_delay_ms(15);

  /* Retry any port whose primary reset timed out, then enumerate ready ports. */
  for (uint8_t port = 0; port < max_ports; port++) {
    if (!reset_pending[port])
      continue;
    if (!reset_ok[port]) {
      bool usb3 = (hc->usb3_ports[port >> 3] & (1U << (port & 7))) != 0;
      kprintf("[XHCI] port %u: %s reset did not enable, trying %s\n", port + 1,
              usb3 ? "warm" : "bus", usb3 ? "bus" : "warm");
      if (!xhci_port_reset_with(hc, port, usb3 ? XHCI_PORT_PR : XHCI_PORT_WPR)) {
        kprintf("%s", ("[XHCI] Port reset failed\n"));
        hc->debug_port_result[port] = 3;
        hc->debug_stage = "port reset timeout";
        if (port < 32)
          hc->connected_ports &= ~(1U << port);
        continue;
      }
    }
    uint32_t ps = mmio_read32(hc->op, XHCI_PORTSC + port * 0x10U);
    enum usb_speed speed = xhci_usb_speed(XHCI_PORT_SPEED(ps));
    if (speed == USB_SPEED_UNKNOWN) {
      kprintf("[XHCI] port %u connected but speed unknown after reset "
            "(PORTSC=0x%08X)\n", port + 1, ps);
      if (port < 32)
        hc->connected_ports &= ~(1U << port);
      continue;
    }
    usb_device_discovered(&hc->hcd, port, speed);
    hc->debug_stage = "device discovery returned";
  }
}

/* Port Power is software-controlled on some controllers: with PP=0 the port
 * has no VBUS, so a device can never assert connect status and the port is
 * invisible to xhci_reset_port().  Power every port once after the controller
 * starts and give VBUS time to come up before the first scan. */
void xhci_power_ports(struct xhci_controller *hc) {
  uint8_t powered = 0;
  for (uint8_t port = 0; port < hc->max_ports; port++) {
    uint32_t offset = XHCI_PORTSC + port * 0x10U;
    uint32_t ps = mmio_read32(hc->op, offset);
    if (ps & XHCI_PORT_PP)
      continue;
    mmio_write32(hc->op, offset, xhci_port_neutral(ps) | XHCI_PORT_PP);
    powered++;
  }
  if (powered) {
    kprintf("%s", ("[XHCI] Powered "));
    kprintf("%llu", (unsigned long long)(powered));
    kprintf("%s", (" port(s); waiting for VBUS\n"));
    xhci_delay_ms(100);
  }
}

/* ---- Hub parameters and bulk transport ---- */

/* Highest DCI in use on `dev` by any bulk pipe, starting from `current`. */
uint8_t xhci_bulk_max_dci(struct xhci_controller *hc,
                                 struct usb_device *dev, uint8_t current) {
  for (uint32_t i = 0; i < XHCI_MAX_BULK_PIPES; i++) {
    struct xhci_bulk_state *b = &hc->bulk_pipes[i];
    if (b->pipe.active && b->pipe.dev == dev && b->dci > current)
      current = b->dci;
  }
  return current;
}

/* Highest DCI in use on `dev` across interrupt, isoch and bulk endpoints.
 * Context Entries must cover every endpoint that stays configured. */
uint8_t xhci_endpoint_max_dci(struct xhci_controller *hc,
                                     struct usb_device *dev) {
  uint8_t max = 1;
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
    struct xhci_interrupt_state *s = &hc->interrupt_pipes[i];
    if (s->pipe.active && s->pipe.dev == dev && s->endpoint_id > max)
      max = s->endpoint_id;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *s = &hc->isoch_streams[i];
    if (s->stream.active && s->stream.dev == dev && s->endpoint_id > max)
      max = s->endpoint_id;
  }
  return xhci_bulk_max_dci(hc, dev, max);
}

int xhci_hub_configure(struct usb_hcd *hcd, struct usb_device *hub,
                              uint8_t nports, bool multi_tt,
                              uint8_t tt_think_time) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_slot *slot = hub ? hub->hcd_data : NULL;
  if (!hc || !slot || !slot->enabled || !hub->is_hub || !nports ||
      tt_think_time > 3)
    return -1;
  memset(slot->input_context, 0, 4096);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
  uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
  memcpy(sc, out_sc, hc->context_64 ? 64U : 32U);
  /* Slot Context only.  Context Entries is copied from the output context, so
   * the endpoints that are already configured stay as they are. */
  icc[1] = 1U;
  sc[0] = (sc[0] & ~((1U << 25) | (1U << 26))) | (1U << 26) |
          (multi_tt ? (1U << 25) : 0);
  sc[1] = (sc[1] & 0x00FFFFFFU) | ((uint32_t)nports << 24);
  sc[2] = (sc[2] & ~(3U << 16)) | ((uint32_t)tt_think_time << 16);
  hc->debug_stage = "hub slot configure";
  if (!xhci_submit_command(hc, slot->input_context_phys, 0,
                           XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
                               ((uint32_t)slot->id << 24),
                           NULL)) {
    kprintf("%s", ("[XHCI] Hub slot configure failed\n"));
    return -1;
  }
  return 0;
}

struct usb_bulk_pipe *xhci_bulk_open(struct usb_hcd *hcd,
                                            struct usb_device *dev,
                                            uint8_t endpoint,
                                            uint16_t max_packet,
                                            uint8_t max_burst) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  uint8_t number = endpoint & 0x0FU;
  if (!hc || !slot || !slot->enabled || !number || !max_packet ||
      max_packet > 1024 || max_burst > 15)
    return NULL;
  bool in = (endpoint & 0x80U) != 0;
  uint8_t dci = (uint8_t)(number * 2U + (in ? 1U : 0U));

  /* One pipe per endpoint.  An interrupt or isoch endpoint with the same DCI
   * on this device is a conflict, not a second user. */
  struct xhci_bulk_state *state = NULL;
  for (uint32_t i = 0; i < XHCI_MAX_BULK_PIPES; i++) {
    struct xhci_bulk_state *b = &hc->bulk_pipes[i];
    if (b->pipe.active && b->pipe.dev == dev && b->dci == dci)
      return NULL;
    if (!state && !b->pipe.active)
      state = b;
  }
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
    struct xhci_interrupt_state *s = &hc->interrupt_pipes[i];
    if (s->pipe.active && s->pipe.dev == dev && s->endpoint_id == dci)
      return NULL;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *s = &hc->isoch_streams[i];
    if (s->stream.active && s->stream.dev == dev && s->endpoint_id == dci)
      return NULL;
  }
  if (!state)
    return NULL;

  /* Keep the ring page across reuse of the pool entry. */
  struct xhci_trb *ring = state->ring;
  uint64_t ring_phys = state->ring_phys;
  memset(state, 0, sizeof(*state));
  state->ring = ring;
  state->ring_phys = ring_phys;
  if (!state->ring &&
      !xhci_alloc_page(hc, (void **)&state->ring, &state->ring_phys))
    return NULL;
  memset(state->ring, 0, 4096);
  state->cycle = 1;
  state->enqueue = 0;
  state->ring[XHCI_RING_TRBS - 1].parameter = state->ring_phys;
  state->ring[XHCI_RING_TRBS - 1].control =
      XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);
  state->slot_id = slot->id;
  state->dci = dci;
  state->max_burst = max_burst;

  /* Configure Endpoint adds only this DCI (and the slot, for Context Entries).
   * Endpoints already running on the slot keep their data toggle and ring. */
  memset(slot->input_context, 0, 4096);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
  uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
  memcpy(sc, out_sc, hc->context_64 ? 64U : 32U);
  uint8_t max_dci = xhci_endpoint_max_dci(hc, dev);
  if (dci > max_dci)
    max_dci = dci;
  uint8_t existing = (uint8_t)((out_sc[0] >> 27) & 0x1FU);
  if (existing > max_dci)
    max_dci = existing;
  sc[0] = (sc[0] & ~(0x1FU << 27)) | ((uint32_t)max_dci << 27);
  icc[1] = 1U | (1U << dci);
  uint32_t *ep = xhci_context(slot->input_context, dci + 1U, hc->context_64);
  uint32_t ep_type = in ? 6U : 2U; /* 2 = Bulk OUT, 6 = Bulk IN */
  ep[0] = 0;
  ep[1] = (3U << 1) | (ep_type << 3) | ((uint32_t)max_burst << 8) |
          ((uint32_t)max_packet << 16);
  uint64_t dequeue = state->ring_phys | state->cycle;
  ep[2] = (uint32_t)dequeue;
  ep[3] = (uint32_t)(dequeue >> 32);
  ep[4] = 3072U; /* Average TRB Length */

  hc->debug_stage = "bulk endpoint configure";
  if (!xhci_submit_command(hc, slot->input_context_phys, 0,
                           XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
                               ((uint32_t)slot->id << 24),
                           NULL)) {
    kprintf("%s", ("[XHCI] Bulk Configure Endpoint failed\n"));
    return NULL;
  }
  uint32_t *out_ep = xhci_context(slot->output_context, dci, hc->context_64);
  if ((out_ep[0] & 7U) != 1U) {
    kprintf("%s", ("[XHCI] Configured bulk endpoint is not running\n"));
    return NULL;
  }
  state->pipe.dev = dev;
  state->pipe.hcd_data = state;
  state->pipe.endpoint = endpoint;
  state->pipe.max_packet = max_packet;
  state->pipe.active = true;
  return &state->pipe;
}

/* Publishes a TD of Normal TRBs (one per 64 KiB window, CH on all but the last,
 * ISP on IN, IOC on the last) and rings the doorbell.  Returns the TRB count,
 * or 0 when the transfer does not fit the TD limit. */
static uint32_t xhci_bulk_build_td(struct xhci_bulk_state *st, uint64_t phys,
                                   uint32_t len, bool in) {
  uint32_t trbs = 0;
  for (uint32_t off = 0; off < len;) {
    uint32_t room = XHCI_BULK_CHUNK_BYTES - (uint32_t)((phys + off) & 0xFFFFU);
    uint32_t chunk = len - off < room ? len - off : room;
    off += chunk;
    trbs++;
  }
  if (trbs == 0 || trbs > XHCI_BULK_MAX_TRBS)
    return 0;

  uint16_t first_index = st->enqueue;
  uint8_t first_cycle = st->cycle;
  uint32_t idx = 0;
  for (uint32_t off = 0; off < len;) {
    uint64_t p = phys + off;
    uint32_t room = XHCI_BULK_CHUNK_BYTES - (uint32_t)(p & 0xFFFFU);
    uint32_t chunk = len - off < room ? len - off : room;
    uint32_t after = len - off - chunk;
    uint32_t packets = (after + st->pipe.max_packet - 1U) / st->pipe.max_packet;
    if (packets > 31U)
      packets = 31U;
    bool last = off + chunk == len;
    uint32_t control = XHCI_TRB_TYPE(XHCI_TRB_NORMAL) |
                       (last ? XHCI_TRB_IOC : XHCI_TRB_CHAIN) |
                       (in ? XHCI_TRB_ISP : 0U);
    struct xhci_trb *trb = &st->ring[st->enqueue];
    trb->parameter = p;
    trb->status = chunk | (packets << 17);
    /* The first TRB is written with the inverse cycle bit and flipped last, so
     * the controller cannot start on a TD that is still being built. */
    trb->control = control | (idx == 0 ? (st->cycle ^ 1U) : st->cycle);
    st->td_phys[idx] = st->ring_phys + st->enqueue * sizeof(struct xhci_trb);
    st->td_len[idx] = chunk;
    idx++;
    st->enqueue++;
    if (st->enqueue == XHCI_RING_TRBS - 1) {
      st->ring[XHCI_RING_TRBS - 1].control =
          XHCI_TRB_TYPE(XHCI_TRB_LINK) | st->cycle | (1U << 1);
      st->enqueue = 0;
      st->cycle ^= 1;
    }
    off += chunk;
  }
  st->td_count = (uint16_t)idx;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  st->ring[first_index].control =
      (st->ring[first_index].control & ~XHCI_TRB_CYCLE) | first_cycle;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  return idx;
}

int xhci_bulk_transfer(struct usb_hcd *hcd, struct usb_bulk_pipe *pipe,
                              void *buf, uint64_t phys, uint32_t len,
                              uint32_t *actual, uint32_t timeout_ms) {
  (void)buf;
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_bulk_state *st = pipe ? pipe->hcd_data : NULL;
  struct xhci_slot *slot = pipe && pipe->dev ? pipe->dev->hcd_data : NULL;
  if (actual)
    *actual = 0;
  if (!hc || !st || !slot || !slot->enabled || !pipe->active)
    return USB_BULK_GONE;
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE))
    return USB_BULK_ERR;
  if (!len)
    return USB_BULK_OK;
  if (!phys)
    return USB_BULK_ERR;
  bool in = (pipe->endpoint & 0x80U) != 0;

  if (!xhci_wait_lock(&hc->bulk_busy))
    return USB_BULK_ERR;
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE)) {
    xhci_wait_unlock(&hc->bulk_busy);
    return USB_BULK_ERR;
  }
  st->done = false;
  st->cc = 0;
  st->residual = 0;
  st->event_index = 0;
  if (!xhci_bulk_build_td(st, phys, len, in)) {
    xhci_wait_unlock(&hc->bulk_busy);
    return USB_BULK_ERR;
  }
  hc->debug_stage = "bulk transfer";
  __atomic_store_n(&st->waiting, true, __ATOMIC_RELEASE);
  hc->doorbells[slot->id] = st->dci;

  /* Polls the event ring like the control path does; xhci_drain_events()
   * completes this TD via the DCI/TRB match above. */
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  bool gone = false;
  for (;;) {
    uint64_t seq = __atomic_load_n(&hc->events_seen, __ATOMIC_ACQUIRE);
    xhci_drain_events(hc, 0);
    if (__atomic_load_n(&st->done, __ATOMIC_ACQUIRE))
      break;
    if (!__atomic_load_n(&pipe->active, __ATOMIC_ACQUIRE)) {
      gone = true;
      break;
    }
    if (lapic_timer_get_ms() >= deadline)
      break;
    xhci_wait_event_or_relax(hc, seq);
  }
  bool completed = __atomic_load_n(&st->done, __ATOMIC_ACQUIRE);
  __atomic_store_n(&st->waiting, false, __ATOMIC_RELEASE);

  if (completed) {
    uint8_t cc = st->cc;
    xhci_wait_unlock(&hc->bulk_busy);
    if (cc == XHCI_BULK_CC_CANCELLED)
      return USB_BULK_GONE;
    if (cc == XHCI_COMPLETION_SUCCESS || cc == 13U) {
      /* Bytes before the event TRB, plus what the event TRB moved. */
      uint32_t moved = 0;
      uint16_t ev = st->event_index;
      for (uint16_t t = 0; t < ev; t++)
        moved += st->td_len[t];
      uint32_t residual = st->residual;
      if (residual > st->td_len[ev])
        residual = st->td_len[ev];
      moved += st->td_len[ev] - residual;
      if (actual)
        *actual = moved;
      st->completions++;
      return USB_BULK_OK;
    }
    if (cc == 6U) {
      st->stalls++;
      return USB_BULK_STALL; /* Endpoint halted; usb_clear_halt() recovers. */
    }
    kprintf("%s", ("[XHCI] bulk transfer failed: completion="));
    kprintf("%llu", (unsigned long long)(cc));
    kprintf("%s", ("\n"));
    return USB_BULK_ERR; /* Error completions also halt the endpoint. */
  }

  if (gone) {
    xhci_wait_unlock(&hc->bulk_busy);
    return USB_BULK_GONE;
  }

  /* Timeout: stop the endpoint, then move its dequeue past this TD so the next
   * transfer does not replay it.  Stop leaves the endpoint Stopped, so Set TR
   * Dequeue alone is valid; if Stop fails the endpoint is halted and a full
   * reset is needed. */
  st->timeouts++;
  hc->debug_stage = "bulk timeout";
  uint64_t past = st->ring_phys + st->enqueue * sizeof(struct xhci_trb);
  bool stopped = xhci_submit_command(
      hc, 0, 0,
      XHCI_TRB_TYPE(XHCI_TRB_STOP_ENDPOINT) | ((uint32_t)st->dci << 16) |
          ((uint32_t)slot->id << 24),
      NULL);
  if (stopped)
    xhci_set_endpoint_dequeue(hc, slot->id, st->dci, past, st->cycle);
  else
    xhci_recover_endpoint(hc, slot->id, st->dci, past, st->cycle);
  xhci_wait_unlock(&hc->bulk_busy);
  return USB_BULK_TIMEOUT;
}
