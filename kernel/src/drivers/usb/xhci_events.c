#include "xhci_internal.h"
#define XHCI_TRB_ENABLE_SLOT 9U
#define XHCI_TRB_ADDRESS_DEVICE 11U
#define XHCI_TRB_EVALUATE_CONTEXT 13U
#define XHCI_TRB_RESET_ENDPOINT 14U
#define XHCI_TRB_SET_TR_DEQUEUE 16U
#define XHCI_TRB_TRANSFER_EVENT 32U
#define XHCI_TRB_COMMAND_COMPLETION 33U
#define XHCI_TRB_PORT_STATUS 34U
#define XHCI_TRB_TYPE_GET(c) (((c) >> 10) & 0x3FU)
#define XHCI_COMPLETION_GET(s) (((s) >> 24) & 0xFFU)
#define XHCI_COMPLETION_RING_UNDERRUN 14U
#define XHCI_COMPLETION_RING_OVERRUN 15U /* Same, for an IN endpoint */
#define XHCI_COMPLETION_MISSED_SERVICE 23U

static void xhci_reset_runtime_state(struct xhci_controller *hc);

int xhci_pm_resume(struct device *dev) {
  struct xhci_controller *hc = dev ? dev->driver_data : NULL;
  if (!hc || !hc->suspended)
    return -1;
  __atomic_store_n(&hc->suspending, true, __ATOMIC_RELEASE);
  if (hc->msix_enabled)
    pci_msix_mask(&hc->msix, 0, true);
  if (!xhci_pci_prepare(hc->pci)) {
    hc->running = false;
    kprintf("%s", ("[XHCI] S3 recovery: PCI/MMIO restore failed\n"));
    return -5;
  }

  /* Firmware/QEMU may return from S3 with the xHC reset. Old USB slot IDs and
   * endpoint contexts then exist only in guest memory. Drop those logical
   * devices without issuing commands to the controller, reset the HC, and
   * enumerate its still-connected root ports again. */
  __atomic_store_n(&hc->recovering, true, __ATOMIC_RELEASE);
  kprintf("%s", ("[XHCI] S3 recovery: resetting controller and rebuilding USB state\n"));
  for (uint8_t port = 0; port < hc->max_ports && port < 32; port++)
    if (hc->connected_ports & (1U << port))
      usb_device_removed(&hc->hcd, port);
  if (!xhci_halt_reset(hc)) {
    hc->running = false;
    __atomic_store_n(&hc->recovering, false, __ATOMIC_RELEASE);
    kprintf("%s", ("[XHCI] S3 recovery: controller reset timed out\n"));
    return -5;
  }
  xhci_reset_runtime_state(hc);
  if (!xhci_start(hc)) {
    hc->running = false;
    __atomic_store_n(&hc->recovering, false, __ATOMIC_RELEASE);
    kprintf("%s", ("[XHCI] S3 recovery: controller restart timed out\n"));
    return -5;
  }

  /* Restore the PCI MSI route using the vector already installed at probe.
   * The timer watchdog remains a working fallback if firmware lost MSI-X. */
  bool unmask_msix = false;
  if (hc->msix_enabled) {
    if (pci_msix_init(hc->pci, &hc->msix) &&
        pci_msix_program(&hc->msix, 0, hc->irq_vector,
                         (uint8_t)lapic_get_id())) {
      pci_msix_mask(&hc->msix, 0, true);
      if (pci_msix_enable(&hc->msix))
        unmask_msix = true;
    }
    if (!unmask_msix) {
      hc->msix_enabled = false;
      kprintf("%s", ("[XHCI] MSI-X route restore failed; using timer polling\n"));
    }
  } else if (hc->msi_enabled &&
             !pci_msi_enable(hc->pci, &hc->msi, hc->irq_vector,
                             (uint8_t)lapic_get_id())) {
    hc->msi_enabled = false;
    kprintf("%s", ("[XHCI] MSI route restore failed; using timer polling\n"));
  }

  hc->connected_ports = 0;
  hc->pending_ports = 0;
  hc->suspended = false;
  __atomic_store_n(&hc->enumerating, true, __ATOMIC_RELEASE);
  __atomic_store_n(&hc->recovering, false, __ATOMIC_RELEASE);
  __atomic_store_n(&hc->suspending, false, __ATOMIC_RELEASE);
  /* The mux is not kept across S3. */
  if (xhci_intel_route_ports(hc->pci, true))
    xhci_delay_ms(150);
  xhci_power_ports(hc);
  xhci_enumerate_ports(hc);
  hc->pending_ports = 0;
  __atomic_store_n(&hc->enumerating, false, __ATOMIC_RELEASE);
  if (unmask_msix)
    pci_msix_mask(&hc->msix, 0, false);
  mmio_write32(hc->runtime + 0x20, 0x00, XHCI_IMAN_IE | XHCI_IMAN_IP);
  kprintf("%s", ("[XHCI] Controller resumed after S3\n"));
  return 0;
}

static struct xhci_trb *xhci_event_peek(struct xhci_controller *hc) {
  struct xhci_trb *event = &hc->event_ring[hc->event_dequeue];
  if ((event->control & XHCI_TRB_CYCLE) != hc->event_cycle)
    return NULL;
  return event;
}

static void xhci_event_advance(struct xhci_controller *hc) {
  hc->event_dequeue++;
  if (hc->event_dequeue == XHCI_RING_TRBS) {
    hc->event_dequeue = 0;
    hc->event_cycle ^= 1;
    hc->ring_wraps++;
  }
  __atomic_thread_fence(__ATOMIC_RELEASE);
  mmio_write64(hc->runtime + 0x20, 0x18,
               hc->event_ring_phys +
                   hc->event_dequeue * sizeof(struct xhci_trb) +
                   (1U << 3));
}

/* Complete, as errors, the packets queued before `index` that the controller
 * skipped. Without this they stay in flight for good and the stream stops once
 * the ring wraps around to them. */
static void xhci_isoch_retire_skipped(struct xhci_isoch_state *state,
                                      uint16_t index) {
  for (uint16_t n = 1; n < XHCI_ISOCH_RING_TRBS; n++) {
    uint16_t i = (uint16_t)((index + XHCI_ISOCH_RING_TRBS - n) %
                            XHCI_ISOCH_RING_TRBS);
    struct usb_isoch_packet *packet =
        __atomic_exchange_n(&state->packets[i], NULL, __ATOMIC_ACQ_REL);
    if (!packet)
      return;
    packet->completion_code = XHCI_COMPLETION_MISSED_SERVICE;
    packet->actual_length = 0;
    state->errors++;
    __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
  }
}

uint32_t xhci_drain_events(struct xhci_controller *hc,
                                  uint64_t awaited_command) {
  uint32_t completion = 0;
  bool any_event = false;
  for (;;) {
    /* Copy one event out under the lock, advance the ring, then process the
     * copy.  Processing (and especially logging) outside the lock keeps the
     * critical section tiny and avoids nesting the console lock inside it. */
    struct xhci_trb event;
    spinlock_acquire(&hc->event_lock);
    struct xhci_trb *pending = xhci_event_peek(hc);
    if (!pending) {
      spinlock_release(&hc->event_lock);
      break;
    }
    event = *pending;
    /* Record EP0 events in ring order. Another CPU can dispatch the status
     * event while this CPU is still processing the short data-stage event. */
    if (XHCI_TRB_TYPE_GET(event.control) == XHCI_TRB_TRANSFER_EVENT &&
        ((event.control >> 16) & 0x1FU) == 1) {
      uint64_t trb = event.parameter & ~0xFULL;
      uint8_t code = XHCI_COMPLETION_GET(event.status);
      if (trb == hc->ep0_data_trb && code == XHCI_COMPLETION_SHORT_PACKET)
        hc->ep0_data_residual = event.status & 0xFFFFFFU;
      hc->last_ep0_event_trb = trb;
      hc->last_ep0_event_code = code;
    }
    xhci_event_advance(hc);
    __atomic_add_fetch(&hc->event_dispatching, 1, __ATOMIC_ACQ_REL);
    spinlock_release(&hc->event_lock);

    __atomic_add_fetch(&hc->events_seen, 1, __ATOMIC_RELEASE);
    any_event = true;
    if (XHCI_TRB_TYPE_GET(event.control) == XHCI_TRB_COMMAND_COMPLETION) {
      hc->commands_completed++;
      if ((event.parameter & ~0xFULL) == awaited_command)
        completion = XHCI_COMPLETION_GET(event.status);
      hc->last_command_trb = event.parameter & ~0xFULL;
      hc->last_completion_code = XHCI_COMPLETION_GET(event.status);
      hc->last_command_slot = (event.control >> 24) & 0xFFU;
    } else if (XHCI_TRB_TYPE_GET(event.control) == XHCI_TRB_TRANSFER_EVENT) {
      uint32_t ev_status = event.status;
      uint32_t ev_control = event.control;
      /* Transfer Event DWORD3: bits 31:24 = Slot ID, bits 20:16 = Endpoint
       * ID (DCI), bits 15:0 = flags.  Reading the DCI from bits 31:24 returns
       * the slot ID instead, which only happens to equal the DCI for slot 1. */
      uint8_t ev_slot = (uint8_t)((event.control >> 24) & 0xFFU);
      uint8_t ev_dci = (uint8_t)((event.control >> 16) & 0x1FU);
      uint8_t ev_cc = (uint8_t)XHCI_COMPLETION_GET(ev_status);
      uint32_t ev_residual = ev_status & 0xFFFFFFU;
      hc->transfer_events++;
      hc->last_transfer_event_status = ev_status;
      hc->last_transfer_event_control = ev_control;
      hc->last_transfer_event_parameter = event.parameter;
      hc->last_transfer_trb = event.parameter & ~0xFULL;
      hc->last_transfer_code = ev_cc;
      if (hc->transfer_events_logged < 4) {
        hc->transfer_events_logged++;
      }
      if (ev_dci == 1) {
        if (hc->ep0_events_logged < 24) {
          hc->ep0_events_logged++;
        }
      }
      bool matched = false;
      for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
        struct xhci_interrupt_state *state = &hc->interrupt_pipes[i];
        if (!state->pipe.active ||
            state->expected_trb != (event.parameter & ~0xFULL))
          continue;
        state->completion_code = ev_cc;
        state->last_residual = ev_residual;
        state->last_event_status = ev_status;
        state->last_event_control = ev_control;
        {
          uint32_t residual = ev_residual;
          state->pipe.actual_length =
              residual < state->pipe.buffer_len
                  ? (uint16_t)(state->pipe.buffer_len - residual)
                  : 0;
          state->last_length = state->pipe.actual_length;
          state->pipe.last_completion = ev_cc;
        }
        uint16_t actual_len = state->pipe.actual_length;
        /* Publish completion metadata before the timer/IRQ-side poller sees
         * the flag. xHCI events may be drained on a different CPU from the
         * consumer now that SMP scheduling is active. */
        __atomic_store_n(&state->completed, true, __ATOMIC_RELEASE);
        state->completions++;
        matched = true;
        /* Log the first few events of every pipe in full, then only
         * occasionally: a working mouse produces an event per poll and the
         * serial console must stay usable. */
        if (state->logged_events < 4 ||
            (state->logged_events & 0xFFFU) == 0) {
        }
        state->logged_events++;
        break;
      }
      if (!matched && ev_dci > 1) {
        /* Bulk TD completion.  Only a TRB inside the waiting TD counts; the
         * first event for that TD wins, and a Stopped event after a timeout
         * arrives when `waiting` is already clear and is dropped here. */
        uint64_t trb_phys = event.parameter & ~0xFULL;
        for (uint32_t i = 0; i < XHCI_MAX_BULK_PIPES && !matched; i++) {
          struct xhci_bulk_state *bulk = &hc->bulk_pipes[i];
          if (!__atomic_load_n(&bulk->waiting, __ATOMIC_ACQUIRE) ||
              bulk->slot_id != ev_slot || bulk->dci != ev_dci)
            continue;
          for (uint16_t t = 0; t < bulk->td_count; t++) {
            if (bulk->td_phys[t] != trb_phys)
              continue;
            if (!__atomic_load_n(&bulk->done, __ATOMIC_ACQUIRE)) {
              bulk->cc = ev_cc;
              bulk->residual = ev_residual;
              bulk->event_index = t;
              __atomic_store_n(&bulk->done, true, __ATOMIC_RELEASE);
            }
            matched = true;
            break;
          }
        }
      }
      if (!matched) {
        uint64_t trb_phys = event.parameter & ~0xFULL;
        bool event_data = (ev_control & (1U << 2)) != 0;
        for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
          struct xhci_isoch_state *state = &hc->isoch_streams[i];
          struct xhci_slot *slot = state->stream.dev
                                       ? state->stream.dev->hcd_data
                                       : NULL;
          if (event_data || !state->stream.active || !slot ||
              slot->id != ev_slot || state->endpoint_id != ev_dci ||
              !state->ring)
            continue;
          if (ev_cc == XHCI_COMPLETION_MISSED_SERVICE) {
            /* The TRB pointer may be zero and names no single TD. */
            __atomic_store_n(&state->skipped, true, __ATOMIC_RELEASE);
            matched = true;
            break;
          }
          if (ev_cc == XHCI_COMPLETION_RING_UNDERRUN ||
              ev_cc == XHCI_COMPLETION_RING_OVERRUN) {
            /* Nothing was queued in time. Names no TD either. */
            state->ring_empty++;
            __atomic_store_n(&hc->isoch_event, true, __ATOMIC_RELEASE);
            matched = true;
            break;
          }
          if (trb_phys < state->ring_phys ||
              trb_phys >= state->ring_phys +
                              XHCI_ISOCH_RING_TRBS * sizeof(*state->ring) ||
              ((trb_phys - state->ring_phys) % sizeof(*state->ring)) != 0)
            continue;
          uint16_t index =
              (uint16_t)((trb_phys - state->ring_phys) / sizeof(*state->ring));
          if (__atomic_exchange_n(&state->skipped, false, __ATOMIC_ACQ_REL))
            xhci_isoch_retire_skipped(state, index);
          struct usb_isoch_packet *packet =
              __atomic_exchange_n(&state->packets[index], NULL,
                                  __ATOMIC_ACQ_REL);
          if (!packet)
            break;
          packet->completion_code = ev_cc;
          packet->actual_length =
              ev_residual < packet->length
                  ? (uint16_t)(packet->length - ev_residual)
                  : 0;
          /* A device rarely fills an IN interval: a short packet is normal. */
          if (ev_cc == XHCI_COMPLETION_SUCCESS ||
              (ev_cc == XHCI_COMPLETION_SHORT_PACKET &&
               (state->endpoint_id & 1U)))
            state->completed++;
          else
            state->errors++;
          __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
          __atomic_store_n(&hc->isoch_event, true, __ATOMIC_RELEASE);
          matched = true;
          break;
        }
      }
      if (!matched) {
        hc->orphan_transfer_events++;
      }
    } else if (XHCI_TRB_TYPE_GET(event.control) == XHCI_TRB_PORT_STATUS) {
      uint8_t port = (event.parameter >> 24) & 0xFFU;
      if (port && port <= 32)
        __atomic_fetch_or(&hc->pending_ports, 1U << (port - 1), __ATOMIC_RELEASE);
    }
    __atomic_sub_fetch(&hc->event_dispatching, 1, __ATOMIC_ACQ_REL);
  }
  if (any_event)
    wait_queue_wake_all(&hc->event_wq);
  return completion;
}

bool xhci_submit_command(struct xhci_controller *hc, uint64_t parameter,
                                uint32_t status, uint32_t control,
                                uint8_t *slot_id) {
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE))
    return false;
  if (!xhci_wait_lock(&hc->command_busy))
    return false;
  if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE)) {
    xhci_wait_unlock(&hc->command_busy);
    return false;
  }
  uint16_t index = hc->command_enqueue;
  struct xhci_trb *trb = &hc->command_ring[index];
  uint64_t phys = hc->command_ring_phys + index * sizeof(*trb);
  hc->debug_stage = "command submitted";
  hc->debug_last_command_type = XHCI_TRB_TYPE_GET(control);
  trb->parameter = parameter;
  trb->status = status;
  trb->control = control | hc->command_cycle;
  hc->command_enqueue++;
  if (hc->command_enqueue == XHCI_RING_TRBS - 1) {
    hc->command_ring[XHCI_RING_TRBS - 1].control =
        XHCI_TRB_TYPE(XHCI_TRB_LINK) | hc->command_cycle | (1U << 1);
    hc->command_enqueue = 0;
    hc->command_cycle ^= 1;
    hc->ring_wraps++;
  }
  hc->commands_submitted++;
  hc->last_command_trb = 0;
  hc->last_completion_code = 0;
  hc->last_command_slot = 0;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  hc->doorbells[0] = 0;
  uint64_t command_deadline = lapic_timer_get_ms() + (2 * XHCI_WAIT_MS);
  while (lapic_timer_get_ms() < command_deadline) {
    uint64_t seq = __atomic_load_n(&hc->events_seen, __ATOMIC_ACQUIRE);
    uint32_t cc = xhci_drain_events(hc, phys);
    if (!cc && hc->last_command_trb == phys)
      cc = hc->last_completion_code;
    if (cc) {
      if (slot_id)
        *slot_id = hc->last_command_slot;
      hc->debug_last_slot = hc->last_command_slot;
      hc->debug_stage = cc == XHCI_COMPLETION_SUCCESS ? "command completed"
                                                     : "command failed";
      if (cc != XHCI_COMPLETION_SUCCESS) {
        kprintf("%s", ("[XHCI] Command failed: type="));
        kprintf("%llu", (unsigned long long)(XHCI_TRB_TYPE_GET(control)));
        kprintf("%s", (" completion="));
        kprintf("%llu", (unsigned long long)(cc));
        kprintf("%s", ("\n"));
      }
      bool ok = cc == XHCI_COMPLETION_SUCCESS;
      xhci_wait_unlock(&hc->command_busy);
      return ok;
    }
    xhci_wait_event_or_relax(hc, seq);
  }
  hc->timeouts++;
  hc->debug_stage = "command timeout";
  hc->debug_usbcmd = mmio_read32(hc->op, XHCI_USBCMD);
  hc->debug_usbsts = mmio_read32(hc->op, XHCI_USBSTS);
  kprintf("%s", ("[XHCI] Command timeout: USBSTS="));
  kprintf("0x%08X", (unsigned)(mmio_read32(hc->op, XHCI_USBSTS)));
  kprintf("%s", (" enqueue="));
  kprintf("%llu", (unsigned long long)(index));
  kprintf("%s", (" event_dequeue="));
  kprintf("%llu", (unsigned long long)(hc->event_dequeue));
  kprintf("%s", ("\n"));
  xhci_wait_unlock(&hc->command_busy);
  return false;
}

enum usb_speed xhci_usb_speed(uint8_t speed_id) {
  switch (speed_id) {
  case 1: return USB_SPEED_FULL;
  case 2: return USB_SPEED_LOW;
  case 3: return USB_SPEED_HIGH;
  case 4: return USB_SPEED_SUPER;
  case 5: return USB_SPEED_SUPER_PLUS;
  default: return USB_SPEED_UNKNOWN;
  }
}

static uint16_t xhci_initial_mps(enum usb_speed speed) {
  if (speed == USB_SPEED_SUPER || speed == USB_SPEED_SUPER_PLUS)
    return 512;
  if (speed == USB_SPEED_HIGH)
    return 64;
  return 8;
}

static bool xhci_slot_alloc(struct xhci_controller *hc,
                            struct xhci_slot *slot) {
  if ((!slot->output_context &&
       !xhci_alloc_page(hc, &slot->output_context,
                        &slot->output_context_phys)) ||
      (!slot->input_context &&
       !xhci_alloc_page(hc, &slot->input_context, &slot->input_context_phys)) ||
      (!slot->ep0_ring &&
       !xhci_alloc_page(hc, (void **)&slot->ep0_ring, &slot->ep0_ring_phys)) ||
      (!slot->control_buffer &&
       !xhci_alloc_page(hc, &slot->control_buffer,
                        &slot->control_buffer_phys)))
    return false;
  memset(slot->output_context, 0, 4096);
  memset(slot->input_context, 0, 4096);
  memset(slot->ep0_ring, 0, 4096);
  memset(slot->control_buffer, 0, 4096);
  slot->ep0_enqueue = 0;
  slot->ep0_cycle = 1;
  slot->ep0_ring[XHCI_RING_TRBS - 1].parameter = slot->ep0_ring_phys;
  slot->ep0_ring[XHCI_RING_TRBS - 1].control =
      XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);
  return true;
}

/* Slot IDs are reused by the controller. Keep their DMA allocations when the
 * software ownership record is cleared so re-enumeration does not leak pages. */
static void xhci_slot_reset(struct xhci_slot *slot) {
  void *output_context = slot->output_context;
  uint64_t output_context_phys = slot->output_context_phys;
  void *input_context = slot->input_context;
  uint64_t input_context_phys = slot->input_context_phys;
  struct xhci_trb *ep0_ring = slot->ep0_ring;
  uint64_t ep0_ring_phys = slot->ep0_ring_phys;
  void *control_buffer = slot->control_buffer;
  uint64_t control_buffer_phys = slot->control_buffer_phys;
  memset(slot, 0, sizeof(*slot));
  slot->output_context = output_context;
  slot->output_context_phys = output_context_phys;
  slot->input_context = input_context;
  slot->input_context_phys = input_context_phys;
  slot->ep0_ring = ep0_ring;
  slot->ep0_ring_phys = ep0_ring_phys;
  slot->control_buffer = control_buffer;
  slot->control_buffer_phys = control_buffer_phys;
}

/* S3 can reset the xHC while guest RAM remains intact. Point its rings and
 * device-context table at a fresh software state before starting the HC. */
static void xhci_reset_runtime_state(struct xhci_controller *hc) {
  memset(hc->dcbaa, 0, 4096);
  if (hc->scratchpad_count)
    ((uint64_t *)hc->dcbaa)[0] = hc->scratchpad_array_phys;
  memset(hc->command_ring, 0, 4096);
  memset(hc->event_ring, 0, 4096);
  memset(hc->erst, 0, 4096);
  hc->command_enqueue = 0;
  hc->command_cycle = 1;
  hc->event_dequeue = 0;
  hc->event_cycle = 1;
  hc->last_command_trb = 0;
  hc->last_command_slot = 0;
  hc->last_completion_code = 0;
  hc->last_transfer_trb = 0;
  hc->last_transfer_code = 0;
  hc->last_ep0_event_trb = 0;
  hc->last_ep0_event_code = 0;
  hc->ep0_data_trb = 0;
  hc->ep0_data_residual = 0;
  hc->event_dispatching = 0;
  hc->pending_ports = 0;
  hc->connected_ports = 0;
  hc->late_rescan_attempts = 0;
  hc->command_ring[XHCI_RING_TRBS - 1].parameter = hc->command_ring_phys;
  hc->command_ring[XHCI_RING_TRBS - 1].control =
      XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);
  hc->erst[0].base = hc->event_ring_phys;
  hc->erst[0].size = XHCI_RING_TRBS;

  for (uint16_t id = 1; id <= hc->max_slots; id++)
    xhci_slot_reset(&hc->slots[id]);
  for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
    struct xhci_interrupt_state *state = &hc->interrupt_pipes[i];
    struct xhci_trb *ring = state->ring;
    uint64_t ring_phys = state->ring_phys;
    memset(state, 0, sizeof(*state));
    state->ring = ring;
    state->ring_phys = ring_phys;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *state = &hc->isoch_streams[i];
    struct xhci_trb *ring = state->ring;
    uint64_t ring_phys = state->ring_phys;
    memset(state, 0, sizeof(*state));
    state->ring = ring;
    state->ring_phys = ring_phys;
  }
  for (uint32_t i = 0; i < XHCI_MAX_BULK_PIPES; i++) {
    struct xhci_bulk_state *state = &hc->bulk_pipes[i];
    struct xhci_trb *ring = state->ring;
    uint64_t ring_phys = state->ring_phys;
    memset(state, 0, sizeof(*state));
    state->ring = ring;
    state->ring_phys = ring_phys;
  }
}

static uint8_t xhci_speed_id(enum usb_speed speed) {
  switch (speed) {
  case USB_SPEED_FULL: return 1;
  case USB_SPEED_LOW: return 2;
  case USB_SPEED_HIGH: return 3;
  case USB_SPEED_SUPER: return 4;
  case USB_SPEED_SUPER_PLUS: return 5;
  default: return 0;
  }
}

/* Slot Context for a device.  Root devices keep reading the speed from their
 * port, as before.  A device behind a hub takes its route string, root port
 * and speed from the topology, and an LS/FS device behind a high-speed hub
 * names that hub's TT slot and port.  No root port is touched for children. */
static void xhci_build_address_context(struct xhci_controller *hc,
                                       struct xhci_slot *slot) {
  memset(slot->input_context, 0, 4096);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
  uint32_t *ep0 = xhci_context(slot->input_context, 2, hc->context_64);
  struct usb_device *dev = slot->device;
  icc[1] = 3; // Add Slot Context and Endpoint Context 0.
  uint8_t speed_id;
  uint32_t route = 0;
  uint8_t root_port = (uint8_t)(slot->port + 1U);
  if (dev && dev->depth > 0) {
    speed_id = xhci_speed_id(dev->speed);
    route = dev->route & 0xFFFFFU;
    root_port = dev->root_port;
  } else {
    uint32_t portsc = mmio_read32(hc->op, XHCI_PORTSC + slot->port * 0x10U);
    speed_id = XHCI_PORT_SPEED(portsc);
  }
  sc[0] = (1U << 27) | ((uint32_t)speed_id << 20) | route;
  sc[1] = (uint32_t)root_port << 16;
  if (dev && dev->depth > 0 && dev->tt_hub && dev->tt_hub->hcd_data &&
      (dev->speed == USB_SPEED_LOW || dev->speed == USB_SPEED_FULL)) {
    struct xhci_slot *tt = dev->tt_hub->hcd_data;
    sc[2] = (uint32_t)tt->id | ((uint32_t)dev->tt_port << 8);
  }
  ep0[1] = (3U << 1) | (4U << 3) |
           ((uint32_t)slot->ep0_max_packet << 16);
  uint64_t dequeue = slot->ep0_ring_phys +
                     slot->ep0_enqueue * sizeof(struct xhci_trb);
  dequeue |= slot->ep0_cycle;
  ep0[2] = (uint32_t)dequeue;
  ep0[3] = (uint32_t)(dequeue >> 32);
  ep0[4] = 8;
}

/* Only the root-port entry points (usb_device_discovered and the port service
 * paths) reset or read PORTSC for a device.  A device behind a hub is reset by
 * its hub's class requests before usb_hub_child_discovered(), so this path
 * just allocates a slot and addresses it. */
int xhci_prepare_device(struct usb_hcd *hcd, struct usb_device *dev) {
  struct xhci_controller *hc = hcd->priv;
  hc->debug_stage = "enable slot";
  hc->debug_last_port = dev->port;
  if (dev->depth > 0 && dev->tt_hub &&
      (dev->speed == USB_SPEED_LOW || dev->speed == USB_SPEED_FULL)) {
    struct xhci_slot *tt = dev->tt_hub->hcd_data;
    if (!tt || !tt->enabled)
      return -1;
  }
  uint8_t slot_id = 0;
  if (!xhci_submit_command(hc, 0, 0,
                           XHCI_TRB_TYPE(XHCI_TRB_ENABLE_SLOT), &slot_id) ||
      !slot_id || slot_id > hc->max_slots) {
    kprintf("%s", ("[XHCI] Enable Slot failed\n"));
    return -1;
  }
  struct xhci_slot *slot = &hc->slots[slot_id];
  xhci_slot_reset(slot);
  slot->device = dev;
  slot->id = slot_id;
  slot->port = dev->port;
  slot->speed = dev->speed;
  slot->ep0_max_packet = xhci_initial_mps(dev->speed);
  if (!xhci_slot_alloc(hc, slot)) {
    kprintf("%s", ("[XHCI] Slot DMA allocation failed\n"));
    return -1;
  }
  ((uint64_t *)hc->dcbaa)[slot_id] = slot->output_context_phys;
  hc->debug_stage = "address device";
  xhci_build_address_context(hc, slot);
  if (!xhci_submit_command(
          hc, slot->input_context_phys, 0,
          XHCI_TRB_TYPE(XHCI_TRB_ADDRESS_DEVICE) |
              ((uint32_t)slot_id << 24),
          NULL)) {
    kprintf("%s", ("[XHCI] Address Device failed\n"));
    return -1;
  }
  slot->enabled = true;
  dev->hcd_data = slot;
  uint32_t *out_slot = xhci_context(slot->output_context, 0, hc->context_64);
  dev->address = out_slot[3] & 0xFFU;
  if (!dev->address) {
    hc->debug_stage = "Address Device returned address zero";
    return -1;
  }
  /* USB 2.0 requires a recovery interval after SET_ADDRESS before the next
     request. Address Device performs that request on behalf of software. */
  xhci_delay_ms(10);
  hc->debug_stage = "device addressed";
  return 0;
}

int xhci_address_device(struct usb_hcd *hcd, struct usb_device *dev,
                               uint8_t requested_address) {
  (void)requested_address; /* xHC assigned the address in device_prepare. */
  struct xhci_controller *hc = hcd->priv;
  struct xhci_slot *slot = dev->hcd_data;
  if (!slot || !slot->enabled)
    return -1;

  /* After the first eight descriptor bytes, tell the xHC the device's real
     EP0 maximum packet size. Address Device must not be issued a second time
     for an already-addressed slot; Evaluate Context is the specified update. */
  uint16_t mps = dev->desc.max_packet_size;
  if (dev->speed == USB_SPEED_SUPER ||
      dev->speed == USB_SPEED_SUPER_PLUS)
    mps = (mps < 16) ? (uint16_t)(1U << mps) : mps;
  if (!mps)
    return -1;
  slot->ep0_max_packet = mps;
  memset(slot->input_context, 0, 4096);
  uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
  uint32_t *input_ep0 = xhci_context(slot->input_context, 2,
                                     hc->context_64);
  uint32_t *output_ep0 = xhci_context(slot->output_context, 1,
                                      hc->context_64);
  icc[1] = 1U << 1; /* Add endpoint context DCI 1 only. */
  memcpy(input_ep0, output_ep0, hc->context_64 ? 64U : 32U);
  input_ep0[1] = (input_ep0[1] & 0x0000FFFFU) | ((uint32_t)mps << 16);
  hc->debug_stage = "evaluate EP0 context";
  if (!xhci_submit_command(
          hc, slot->input_context_phys, 0,
          XHCI_TRB_TYPE(XHCI_TRB_EVALUATE_CONTEXT) |
              ((uint32_t)slot->id << 24),
          NULL)) {
    kprintf("%s", ("[XHCI] Evaluate EP0 Context failed\n"));
    return -1;
  }
  hc->debug_stage = "EP0 context updated";
  return 0;
}

/* Reset a halted endpoint and move its dequeue pointer to `dequeue_phys` with
 * cycle `cycle`.  Reset Endpoint deliberately preserves the old dequeue
 * pointer, so Set TR Dequeue is required before the endpoint can make
 * progress again.  Callers pass the position just past the failed TD. */
bool xhci_set_endpoint_dequeue(struct xhci_controller *hc,
                                      uint8_t slot_id, uint8_t dci,
                                      uint64_t dequeue_phys, uint8_t cycle) {
  hc->debug_stage = "set endpoint dequeue";
  uint64_t dequeue = dequeue_phys | cycle;
  return xhci_submit_command(hc, dequeue, 0,
                             XHCI_TRB_TYPE(XHCI_TRB_SET_TR_DEQUEUE) |
                                 ((uint32_t)dci << 16) |
                                 ((uint32_t)slot_id << 24),
                             NULL);
}

bool xhci_recover_endpoint(struct xhci_controller *hc, uint8_t slot_id,
                                  uint8_t dci, uint64_t dequeue_phys,
                                  uint8_t cycle) {
  hc->debug_stage = "reset halted endpoint";
  if (!xhci_submit_command(hc, 0, 0,
                           XHCI_TRB_TYPE(XHCI_TRB_RESET_ENDPOINT) |
                               ((uint32_t)dci << 16) |
                               ((uint32_t)slot_id << 24),
                           NULL))
    return false;
  return xhci_set_endpoint_dequeue(hc, slot_id, dci, dequeue_phys, cycle);
}
