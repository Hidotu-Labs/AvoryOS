#include "xhci_internal.h"

int xhci_bulk_clear_halt(struct usb_hcd *hcd,
                                struct usb_bulk_pipe *pipe) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_bulk_state *st = pipe ? pipe->hcd_data : NULL;
  struct xhci_slot *slot = pipe && pipe->dev ? pipe->dev->hcd_data : NULL;
  if (!hc || !st || !slot || !slot->enabled || !pipe->active)
    return USB_BULK_GONE;
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE))
    return USB_BULK_ERR;
  if (!xhci_wait_lock(&hc->bulk_busy))
    return USB_BULK_ERR;
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE) || !pipe->active) {
    bool active = pipe->active;
    xhci_wait_unlock(&hc->bulk_busy);
    return active ? USB_BULK_ERR : USB_BULK_GONE;
  }

  uint64_t dequeue = st->ring_phys + st->enqueue * sizeof(struct xhci_trb);
  uint32_t *out_ep = xhci_context(slot->output_context, st->dci, hc->context_64);
  uint8_t ep_state = (uint8_t)(out_ep[0] & 7U);
  bool ok = false;

  if (ep_state == 2U) {
    /* Halted: Reset Endpoint + Set TR Dequeue clears the halt and resets the
     * xHC data toggle to DATA0 before usb_clear_halt() resets the device. */
    ok = xhci_recover_endpoint(hc, slot->id, st->dci, dequeue, st->cycle);
  } else {
    /* Running or Stopped: usb_clear_halt() will still send CLEAR_FEATURE to
     * reset the device's toggle to DATA0, so re-initialize the xHC endpoint
     * context (Drop+Add via Configure Endpoint) to reset its toggle too. */
    if (ep_state == 1U) {
      xhci_submit_command(hc, 0, 0,
                          XHCI_TRB_TYPE(XHCI_TRB_STOP_ENDPOINT) |
                              ((uint32_t)st->dci << 16) |
                              ((uint32_t)slot->id << 24),
                          NULL);
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      ep_state = (uint8_t)(out_ep[0] & 7U);
    }
    if (ep_state == 2U) {
      ok = xhci_recover_endpoint(hc, slot->id, st->dci, dequeue, st->cycle);
    } else {
      memset(slot->input_context, 0, 4096);
      uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
      uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
      uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
      memcpy(sc, out_sc, hc->context_64 ? 64U : 32U);
      icc[0] = 1U << st->dci;
      icc[1] = 1U | (1U << st->dci);
      uint32_t *ep =
          xhci_context(slot->input_context, st->dci + 1U, hc->context_64);
      uint32_t ep_type = ((st->pipe.endpoint & 0x80U) != 0) ? 6U : 2U;
      ep[0] = 0;
      ep[1] = (3U << 1) | (ep_type << 3) | ((uint32_t)st->max_burst << 8) |
              ((uint32_t)st->pipe.max_packet << 16);
      uint64_t dequeue_pcs = dequeue | st->cycle;
      ep[2] = (uint32_t)dequeue_pcs;
      ep[3] = (uint32_t)(dequeue_pcs >> 32);
      ep[4] = 3072U;
      hc->debug_stage = "bulk clear halt configure";
      ok = xhci_submit_command(hc, slot->input_context_phys, 0,
                               XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
                                   ((uint32_t)slot->id << 24),
                               NULL);
    }
  }
  xhci_wait_unlock(&hc->bulk_busy);
  return ok ? USB_BULK_OK : USB_BULK_ERR;
}

void xhci_bulk_close(struct usb_hcd *hcd, struct usb_bulk_pipe *pipe) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_bulk_state *st = pipe ? pipe->hcd_data : NULL;
  if (!hc || !st || !pipe->active)
    return;
  struct usb_device *dev = pipe->dev;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  /* Inactive first, so the Context Entries computed below leave it out. */
  pipe->active = false;
  pipe->dev = NULL;
  if (!slot || !slot->enabled)
    return;
  if (!xhci_wait_lock(&hc->bulk_busy))
    return;
  xhci_submit_command(hc, 0, 0,
                      XHCI_TRB_TYPE(XHCI_TRB_STOP_ENDPOINT) |
                          ((uint32_t)st->dci << 16) |
                          ((uint32_t)slot->id << 24),
                      NULL);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
  uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
  memset(slot->input_context, 0, 4096);
  memcpy(sc, out_sc, hc->context_64 ? 64U : 32U);
  uint8_t max_dci = xhci_endpoint_max_dci(hc, dev);
  sc[0] = (sc[0] & ~(0x1FU << 27)) | ((uint32_t)max_dci << 27);
  icc[0] = 1U << st->dci; /* Drop this endpoint */
  icc[1] = 1U;            /* Slot Context: Context Entries may shrink */
  if (!xhci_submit_command(hc, slot->input_context_phys, 0,
                           XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
                               ((uint32_t)slot->id << 24),
                           NULL))
    kprintf("%s", ("[XHCI] Bulk endpoint drop failed\n"));
  xhci_wait_unlock(&hc->bulk_busy);
}

/* Removal with a transfer in flight: the waiter sees the cancelled completion
 * and returns USB_BULK_GONE.  Caller holds the slot's removal path. */
static void xhci_bulk_detach(struct xhci_bulk_state *st) {
  if (__atomic_load_n(&st->waiting, __ATOMIC_ACQUIRE)) {
    st->cc = XHCI_BULK_CC_CANCELLED;
    __atomic_store_n(&st->done, true, __ATOMIC_RELEASE);
  }
  __atomic_store_n(&st->pipe.active, false, __ATOMIC_RELEASE);
  st->pipe.dev = NULL;
}

void xhci_remove_device(struct usb_hcd *hcd, struct usb_device *dev) {
  struct xhci_controller *hc = hcd->priv;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  if (!slot || !slot->enabled)
    return;
  if (__atomic_load_n(&hc->recovering, __ATOMIC_ACQUIRE)) {
    for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
      struct xhci_interrupt_state *state = &hc->interrupt_pipes[i];
      if (state->pipe.dev != dev)
        continue;
      state->pipe.active = false;
      state->pipe.dev = NULL;
      __atomic_store_n(&state->completed, false, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
      struct xhci_isoch_state *state = &hc->isoch_streams[i];
      if (state->stream.dev != dev)
        continue;
      __atomic_store_n(&state->stream.active, false, __ATOMIC_RELEASE);
      __atomic_store_n(&state->disconnected, true, __ATOMIC_RELEASE);
      __atomic_store_n(&state->stopping, false, __ATOMIC_RELEASE);
      __atomic_store_n(&state->reserved, 0, __ATOMIC_RELEASE);
      state->stream.dev = NULL;
    }
    for (uint32_t i = 0; i < XHCI_MAX_BULK_PIPES; i++) {
      struct xhci_bulk_state *state = &hc->bulk_pipes[i];
      if (state->pipe.dev == dev)
        xhci_bulk_detach(state);
    }
    ((uint64_t *)hc->dcbaa)[slot->id] = 0;
    slot->enabled = false;
    slot->device = NULL;
    dev->hcd_data = NULL;
    __atomic_store_n(&slot->removal_pending, false, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *state = &hc->isoch_streams[i];
    if (state->stream.dev == dev &&
        __atomic_load_n(&state->stream.active, __ATOMIC_ACQUIRE))
      __atomic_store_n(&state->stopping, true, __ATOMIC_RELEASE);
  }
  uint32_t expected_transition = 0;
  if (!__atomic_compare_exchange_n(&slot->isoch_transition,
                                   &expected_transition, 1, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    /* Port-change handling runs in interrupt context. Defer if a stream
     * transition owns the slot; spinning here could deadlock its owner. */
    __atomic_store_n(&slot->removal_pending, true, __ATOMIC_RELEASE);
    return;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *state = &hc->isoch_streams[i];
    if (state->stream.dev == dev &&
        __atomic_load_n(&state->stream.active, __ATOMIC_ACQUIRE))
      __atomic_store_n(&state->stopping, true, __ATOMIC_RELEASE);
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *state = &hc->isoch_streams[i];
    if (state->stream.dev == dev &&
        __atomic_load_n(&state->submitting, __ATOMIC_ACQUIRE)) {
      /* Never wait for a submitter in the port IRQ: the interrupted CPU may
       * own the in-progress post. The stopping flag prevents another one. */
      __atomic_store_n(&slot->removal_pending, true, __ATOMIC_RELEASE);
      __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
      return;
    }
  }
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
    struct xhci_interrupt_state *state = &hc->interrupt_pipes[i];
    if (state->pipe.dev != dev)
      continue;
    state->pipe.active = false;
    __atomic_store_n(&state->completed, false, __ATOMIC_RELEASE);
    state->pipe.dev = NULL;
  }
  /* Cancel bulk TDs in flight and free the pipes before the slot goes away.
   * PORTSC is not touched: a child's removal never resets a root port. */
  for (uint32_t i = 0; i < XHCI_MAX_BULK_PIPES; i++) {
    struct xhci_bulk_state *state = &hc->bulk_pipes[i];
    if (state->pipe.dev == dev)
      xhci_bulk_detach(state);
  }
  bool disabled = xhci_submit_command(
      hc, 0, 0,
      XHCI_TRB_TYPE(XHCI_TRB_DISABLE_SLOT) | ((uint32_t)slot->id << 24),
      NULL);
  if (disabled) {
    /* A completed Disable Slot revokes DMA for every endpoint. Process all
     * earlier Transfer Events before allowing packet owners to release RAM. */
    xhci_drain_events(hc, 0);
    xhci_wait_event_dispatch(hc);
    for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
      struct xhci_isoch_state *state = &hc->isoch_streams[i];
      if (state->stream.dev != dev)
        continue;
      xhci_isoch_finish_pending(state);
      __atomic_store_n(&state->stream.active, false, __ATOMIC_RELEASE);
      __atomic_store_n(&state->disconnected, true, __ATOMIC_RELEASE);
      __atomic_store_n(&state->stopping, false, __ATOMIC_RELEASE);
    }
    ((uint64_t *)hc->dcbaa)[slot->id] = 0;
    slot->enabled = false;
    slot->device = NULL;
    __atomic_store_n(&slot->removal_pending, false, __ATOMIC_RELEASE);
  } else {
    /* Keep the slot and isoch packet owners quarantined if DMA revocation
     * failed; /proc/usb will show the unplugged device rather than reusing it. */
    kprintf("%s", ("[XHCI] Disable Slot failed during removal; retaining DMA owners\n"));
    /* Keep every matching stream stopped from accepting new packets while
     * the watchdog retries slot teardown. */
    __atomic_store_n(&slot->removal_pending, true, __ATOMIC_RELEASE);
  }
  __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
}

void xhci_service_ports(struct xhci_controller *hc) {
  uint32_t pending = __atomic_exchange_n(&hc->pending_ports, 0, __ATOMIC_ACQ_REL);
  for (uint8_t port = 0; port < hc->max_ports; port++) {
    uint32_t offset = XHCI_PORTSC + port * 0x10U;
    uint32_t ps = mmio_read32(hc->op, offset);
    bool changed = (ps & XHCI_PORT_CHANGE_MASK) != 0;
    if (port < 32 && (pending & (1U << port)))
      changed = true;
    if (!changed)
      continue;
    mmio_write32(hc->op, offset,
                 xhci_port_neutral(ps) | (ps & XHCI_PORT_CHANGE_MASK));
    bool connected = (ps & XHCI_PORT_CCS) != 0;
    bool known = port < 32 && (hc->connected_ports & (1U << port));
    if (!connected && known) {
      usb_device_removed(&hc->hcd, port);
      hc->connected_ports &= ~(1U << port);
      kprintf("%s", ("[XHCI] Port disconnected\n"));
      continue;
    }
    if (!connected || known)
      continue;
    /* Claim before the reset (see xhci_enumerate_ports). */
    if (port < 32)
      hc->connected_ports |= 1U << port;
    if (!xhci_reset_port(hc, port)) {
      kprintf("%s", ("[XHCI] Port reconnect reset failed\n"));
      if (port < 32)
        hc->connected_ports &= ~(1U << port);
      continue;
    }
    ps = mmio_read32(hc->op, offset);
    enum usb_speed speed = xhci_usb_speed(XHCI_PORT_SPEED(ps));
    if (speed == USB_SPEED_UNKNOWN) {
      kprintf("[XHCI] port %u reconnected but speed unknown after reset "
            "(PORTSC=0x%08X)\n", port + 1, ps);
      if (port < 32)
        hc->connected_ports &= ~(1U << port);
      continue;
    }
    usb_device_discovered(&hc->hcd, port, speed);
    kprintf("%s", ("[XHCI] Port reconnected\n"));
  }
}

static uint8_t xhci_interval_value(enum usb_speed speed, uint8_t interval) {
  if (!interval)
    return 0;
  if (speed == USB_SPEED_HIGH || speed == USB_SPEED_SUPER ||
      speed == USB_SPEED_SUPER_PLUS)
    return interval > 16 ? 15 : (uint8_t)(interval - 1);
  uint32_t microframes = (uint32_t)interval * 8U;
  uint8_t exponent = 0;
  while ((1U << exponent) < microframes && exponent < 15)
    exponent++;
  return exponent;
}

int xhci_interrupt_submit(struct xhci_controller *hc,
                                 struct xhci_interrupt_state *state) {
  __atomic_add_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&state->needs_resubmit, true, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
    return -1;
  }
  uint16_t index = state->enqueue;
  struct xhci_trb *trb = &state->ring[index];
  trb->parameter = state->pipe.buffer_phys;
  trb->status = state->pipe.buffer_len;
  trb->control = XHCI_TRB_TYPE(XHCI_TRB_NORMAL) | XHCI_TRB_IOC |
                 XHCI_TRB_ISP | state->cycle;
  state->expected_trb = state->ring_phys + index * sizeof(*trb);
  __atomic_store_n(&state->completed, false, __ATOMIC_RELEASE);
  state->completion_code = 0;
  /* Do not clear pipe.actual_length here: another CPU may still be reading it
   * for the completion that just happened.  The next Transfer Event overwrites
   * it. */
  state->submitted++;
  state->enqueue++;
  if (state->enqueue == XHCI_RING_TRBS - 1) {
    state->ring[XHCI_RING_TRBS - 1].control =
        XHCI_TRB_TYPE(XHCI_TRB_LINK) | state->cycle | (1U << 1);
    state->enqueue = 0;
    state->cycle ^= 1;
  }
  __atomic_thread_fence(__ATOMIC_RELEASE);
  struct xhci_slot *slot = state->pipe.dev->hcd_data;
  if (!slot || !slot->enabled) {
    __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
    return -1;
  }
  hc->doorbells[slot->id] = state->endpoint_id;
  state->doorbell_rings++;
  __atomic_store_n(&state->needs_resubmit, false, __ATOMIC_RELEASE);
  __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
  return 0;
}

struct usb_interrupt_pipe *xhci_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer,
    uint64_t buffer_phys) {
  struct xhci_controller *hc = hcd->priv;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  if (!slot || !slot->enabled || !(endpoint & 0x80U) || !max_packet ||
      !buffer || !buffer_phys) {
    return NULL;
  }
  struct xhci_interrupt_state *state = NULL;
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++)
    if (!hc->interrupt_pipes[i].pipe.active) {
      state = &hc->interrupt_pipes[i];
      break;
    }
  if (!state) {
    return NULL;
  }
  struct xhci_trb *saved_ring = state->ring;
  uint64_t saved_ring_phys = state->ring_phys;
  memset(state, 0, sizeof(*state));
  state->ring = saved_ring;
  state->ring_phys = saved_ring_phys;
  state->endpoint_id = (endpoint & 0x0FU) * 2U + 1U;
  if (state->endpoint_id < 2 || state->endpoint_id > 31 ||
      (!state->ring &&
       !xhci_alloc_page(hc, (void **)&state->ring, &state->ring_phys))) {
    return NULL;
  }
  memset(state->ring, 0, 4096);
  state->cycle = 1;
  state->ring[XHCI_RING_TRBS - 1].parameter = state->ring_phys;
  state->ring[XHCI_RING_TRBS - 1].control =
      XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);

  memset(slot->input_context, 0, 4096);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
  uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
  uint32_t context_bytes = hc->context_64 ? 64U : 32U;
  memcpy(sc, out_sc, context_bytes);

  /* Configure Endpoint only touches the endpoints referenced by the Add
   * Context Flags; endpoints that are already running are left alone.  Linux
   * relies on this (it explicitly rejects re-adding an active endpoint), and
   * re-adding one resets its data toggle and dequeue pointer.  Only the new
   * endpoint is added; Context Entries is raised to the highest DCI that
   * exists so the xHC can see it. */
  uint32_t add_flags = 1U | (1U << state->endpoint_id);
  uint8_t max_dci = state->endpoint_id;
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
    struct xhci_interrupt_state *other = &hc->interrupt_pipes[i];
    if (other == state || !other->pipe.active || other->pipe.dev != dev)
      continue;
    if (other->endpoint_id > max_dci)
      max_dci = other->endpoint_id;
  }
  max_dci = xhci_bulk_max_dci(hc, dev, max_dci);
  sc[0] = (sc[0] & ~(0x1FU << 27)) | ((uint32_t)max_dci << 27);
  icc[1] = add_flags;

  uint32_t *ep = xhci_context(slot->input_context,
                              state->endpoint_id + 1U, hc->context_64);
  uint32_t interval_field = xhci_interval_value(dev->speed, interval);
  uint32_t avg_trb = max_packet;
  uint32_t esit = 0;
  /* Max ESIT Payload is only meaningful for high-speed and above periodic
   * endpoints.  Leaving it non-zero on a full-speed endpoint is a spec
   * violation some real xHCs notice even though QEMU ignores it. */
  if (dev->speed == USB_SPEED_HIGH || dev->speed == USB_SPEED_SUPER ||
      dev->speed == USB_SPEED_SUPER_PLUS)
    esit = max_packet;
  ep[0] = interval_field << 16;
  ep[1] = (3U << 1) | (7U << 3) | ((uint32_t)max_packet << 16);
  uint64_t dequeue = state->ring_phys | state->cycle;
  ep[2] = (uint32_t)dequeue;
  ep[3] = (uint32_t)(dequeue >> 32);
  ep[4] = avg_trb | (esit << 16);

  bool configured = xhci_submit_command(
      hc, slot->input_context_phys, 0,
      XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
          ((uint32_t)slot->id << 24),
      NULL);
  if (!configured) {
    kprintf("%s", ("[XHCI] Configure Endpoint failed\n"));
    return NULL;
  }

  uint32_t *out_ep = xhci_context(slot->output_context,
                                  state->endpoint_id, hc->context_64);
  uint32_t ep_state = out_ep[0] & 7U;
  uint32_t *out_sc_after = xhci_context(slot->output_context, 0,
                                        hc->context_64);
  kprintf("[XHCI] Interrupt endpoint state=");
  kprintf("%llu", (unsigned long long)(ep_state));
  kprintf("%s", ("\n"));
  if (ep_state != 1U) {
    /* Retry once: a context that lost a race with an earlier command can come
     * back Running on the second try, and the retry costs one command. */
    configured = xhci_submit_command(
        hc, slot->input_context_phys, 0,
        XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
            ((uint32_t)slot->id << 24),
        NULL);
    ep_state = out_ep[0] & 7U;
    if (!configured || ep_state != 1U) {
      kprintf("%s", ("[XHCI] Configured interrupt endpoint is not running\n"));
      return NULL;
    }
  }

  state->pipe.dev = dev;
  state->pipe.hcd_data = state;
  state->pipe.buffer = buffer;
  state->pipe.buffer_phys = buffer_phys;
  state->pipe.buffer_len = max_packet;
  state->pipe.actual_length = 0;
  state->pipe.endpoint = endpoint;
  state->pipe.active = true;
  if (xhci_interrupt_submit(hc, state) < 0)
    return NULL;
  kprintf("%s", ("[XHCI] Interrupt endpoint configured\n"));
  return &state->pipe;
}

bool xhci_interrupt_completed(struct usb_hcd *hcd,
                                     struct usb_interrupt_pipe *pipe) {
  struct xhci_interrupt_state *state = pipe ? pipe->hcd_data : NULL;
  if (!state ||
      !__atomic_exchange_n(&state->completed, false, __ATOMIC_ACQ_REL))
    return false;

  uint8_t code = state->completion_code;
  uint16_t actual_len = pipe->actual_length;

  if (code == XHCI_COMPLETION_SUCCESS || code == 13) { /* 13 = Short Packet */
    if (code == XHCI_COMPLETION_SUCCESS)
      state->completions_ok++;
    else
      state->completions_short++;
    return true;
  }

  /* A failed transfer used to clear `completed` and never resubmit, so one
   * transient bus error silently killed the pipe (no more reports, ever).
   * Log a few and keep the pipe alive. */
  state->errors++;
  if (state->pipe_errors < 16) {
    state->pipe_errors++;
    kprintf("%s", ("[XHCI] Interrupt transfer error completion="));
    kprintf("%llu", (unsigned long long)(code));
    kprintf("%s", (" endpoint="));
    kprintf("0x%08X", (unsigned)(pipe->endpoint));
    kprintf("%s", (" - resubmitting\n"));
  }
  xhci_interrupt_resubmit(hcd, pipe);
  return false;
}

int xhci_interrupt_resubmit(struct usb_hcd *hcd,
                                   struct usb_interrupt_pipe *pipe) {
  struct xhci_interrupt_state *state = pipe ? pipe->hcd_data : NULL;
  if (!state || !pipe->active)
    return -1;
  state->resubmits++;
  return xhci_interrupt_submit(hcd->priv, state);
}

void xhci_interrupt_cancel(struct usb_hcd *hcd,
                                  struct usb_interrupt_pipe *pipe) {
  struct xhci_controller *hc = hcd->priv;
  struct xhci_interrupt_state *state = pipe ? pipe->hcd_data : NULL;
  struct xhci_slot *slot = pipe && pipe->dev ? pipe->dev->hcd_data : NULL;
  if (!state || !slot)
    return;
  if (__atomic_load_n(&hc->recovering, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&state->completed, false, __ATOMIC_RELEASE);
    pipe->active = false;
    return;
  }
  xhci_submit_command(hc, 0, 0,
                      XHCI_TRB_TYPE(XHCI_TRB_STOP_ENDPOINT) |
                          ((uint32_t)state->endpoint_id << 16) |
                          ((uint32_t)slot->id << 24),
                      NULL);
  __atomic_store_n(&state->completed, false, __ATOMIC_RELEASE);
  pipe->active = false;
}

/* `interval` is the Endpoint Context value, `ep` is already validated. */
static struct usb_isoch_stream *
xhci_isoch_open_endpoint(struct xhci_controller *hc, struct usb_device *dev,
                         const struct usb_isoch_endpoint *endpoint,
                         uint8_t interval) {
  struct xhci_slot *slot = dev->hcd_data;
  bool in = (endpoint->address & 0x80U) != 0;
  bool super = dev->speed == USB_SPEED_SUPER ||
               dev->speed == USB_SPEED_SUPER_PLUS;
  uint32_t expected_transition = 0;
  if (!__atomic_compare_exchange_n(&slot->isoch_transition,
                                   &expected_transition, 1, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return NULL;
  uint8_t requested_dci =
      (uint8_t)((endpoint->address & 0x0FU) * 2U + (in ? 1U : 0U));
  if (slot->isoch_quarantined_mask & (1U << requested_dci)) {
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return NULL;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *existing = &hc->isoch_streams[i];
    if (existing->stream.dev == dev &&
        existing->endpoint_id == requested_dci &&
        (__atomic_load_n(&existing->stream.active, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&existing->reserved, __ATOMIC_ACQUIRE))) {
      __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
      return NULL;
    }
  }
  struct xhci_isoch_state *state = NULL;
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    uint32_t expected_reserved = 0;
    if (!hc->isoch_streams[i].stream.active &&
        !__atomic_load_n(&hc->isoch_streams[i].stopping, __ATOMIC_ACQUIRE) &&
        !hc->isoch_streams[i].quarantined &&
        __atomic_compare_exchange_n(&hc->isoch_streams[i].reserved,
                                   &expected_reserved, 1, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      state = &hc->isoch_streams[i];
      break;
    }
  }
  if (!state) {
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return NULL;
  }
  if (!state->ring &&
      !xhci_alloc_page(hc, (void **)&state->ring, &state->ring_phys)) {
    __atomic_store_n(&state->reserved, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return NULL;
  }
  memset(state->ring, 0, 4096);
  memset((void *)state->packets, 0, sizeof(state->packets));
  state->enqueue = 0;
  state->cycle = 1;
  state->endpoint_id = requested_dci;
  state->max_packet = endpoint->max_packet;
  /* High speed has no bursts: the field holds the extra transactions. */
  state->max_burst = super ? endpoint->max_burst
                           : (uint8_t)(endpoint->transactions - 1U);
  state->interval = endpoint->interval;
  state->interval_bytes = endpoint->interval_bytes;
  state->ring[XHCI_ISOCH_RING_TRBS].parameter = state->ring_phys;
  state->ring[XHCI_ISOCH_RING_TRBS].control =
      XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);

  memset(slot->input_context, 0, 4096);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
  uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
  uint32_t context_bytes = hc->context_64 ? 64U : 32U;
  memcpy(sc, out_sc, context_bytes);
  uint32_t existing_dci = (out_sc[0] >> 27) & 0x1FU;
  uint8_t max_dci = existing_dci > state->endpoint_id
                        ? (uint8_t)existing_dci
                        : state->endpoint_id;
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
    struct xhci_interrupt_state *other = &hc->interrupt_pipes[i];
    if (other->pipe.active && other->pipe.dev == dev &&
        other->endpoint_id > max_dci)
      max_dci = other->endpoint_id;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *other = &hc->isoch_streams[i];
    if (other != state && other->stream.active && other->stream.dev == dev &&
        other->endpoint_id > max_dci)
      max_dci = other->endpoint_id;
  }
  max_dci = xhci_bulk_max_dci(hc, dev, max_dci);
  sc[0] = (sc[0] & ~(0x1FU << 27)) | ((uint32_t)max_dci << 27);
  icc[1] = 1U | (1U << state->endpoint_id);
  uint32_t *ep = xhci_context(slot->input_context,
                              state->endpoint_id + 1U, hc->context_64);
  ep[0] = ((uint32_t)interval << 16) |
          (super ? (uint32_t)(endpoint->transactions - 1U) << 8 : 0U);
  /* CErr=0 for isoch; endpoint type 1 is OUT, 5 is IN. */
  ep[1] = ((in ? 5U : 1U) << 3) | ((uint32_t)state->max_burst << 8) |
          ((uint32_t)endpoint->max_packet << 16);
  uint64_t dequeue = state->ring_phys | state->cycle;
  ep[2] = (uint32_t)dequeue;
  ep[3] = (uint32_t)(dequeue >> 32);
  ep[4] = endpoint->interval_bytes | (endpoint->interval_bytes << 16);
  if (!xhci_submit_command(
          hc, slot->input_context_phys, 0,
          XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
              ((uint32_t)slot->id << 24),
          NULL)) {
    __atomic_store_n(&state->reserved, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return NULL;
  }
  uint32_t *out_ep = xhci_context(slot->output_context, state->endpoint_id,
                                  hc->context_64);
  if ((out_ep[0] & 7U) != 1U) {
    slot->isoch_quarantined_mask |= 1U << requested_dci;
    state->quarantined = true;
    __atomic_store_n(&state->reserved, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return NULL;
  }

  state->stream.dev = dev;
  state->stream.hcd_data = state;
  state->stream.endpoint = endpoint->address;
  __atomic_store_n(&state->stopping, false, __ATOMIC_RELEASE);
  __atomic_store_n(&state->disconnected, false, __ATOMIC_RELEASE);
  __atomic_store_n(&state->skipped, false, __ATOMIC_RELEASE);
  __atomic_store_n(&state->stream.active, true, __ATOMIC_RELEASE);
  __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
  return &state->stream;
}

struct usb_isoch_stream *xhci_isoch_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  /* Playback: full-speed isochronous OUT endpoints, one packet per frame. */
  if (!hc || !dev || !dev->connected || dev->speed != USB_SPEED_FULL ||
      !slot || !slot->enabled ||
      (endpoint & 0x80U) || !(endpoint & 0x0FU) || !max_packet ||
      max_packet > 1023 || interval != 1)
    return NULL;
  struct usb_isoch_endpoint ep = {
      .address = endpoint,
      .interval = interval,
      .transactions = 1,
      .max_packet = max_packet,
      .interval_bytes = max_packet,
  };
  return xhci_isoch_open_endpoint(hc, dev, &ep,
                                  xhci_interval_value(USB_SPEED_FULL, interval));
}

struct usb_isoch_stream *
xhci_isoch_open_in(struct usb_hcd *hcd, struct usb_device *dev,
                   const struct usb_isoch_endpoint *ep) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  if (!hc || !slot || !slot->enabled || dev->speed == USB_SPEED_LOW ||
      ep->interval > 16 || ep->transactions > 3 || ep->max_burst > 15)
    return NULL;
  /* bInterval is an exponent at every speed here; full speed counts frames,
   * the others microframes (the unit of the context field). */
  uint8_t interval = (uint8_t)(ep->interval - 1U);
  if (dev->speed == USB_SPEED_FULL)
    interval = (uint8_t)(interval + 3U);
  if (interval > 15)
    interval = 15;
  return xhci_isoch_open_endpoint(hc, dev, ep, interval);
}
