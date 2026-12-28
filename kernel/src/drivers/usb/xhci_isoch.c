#include "xhci_internal.h"
#define XHCI_PAGESIZE 0x08
#define XHCI_TRB_ISOCH 5U
#define XHCI_TRB_SIA (1U << 31)
#define XHCI_TRB_BEI (1U << 9) /* Event without an interrupt */

static bool xhci_setup_msi(struct xhci_controller *hc);

static uint64_t xhci_bar0(struct pci_device *pci) {
  if (!pci || (pci->bar[0] & 1U))
    return 0;
  uint64_t result = pci->bar[0] & ~0xFULL;
  if (((pci->bar[0] >> 1) & 3U) == 2U)
    result |= (uint64_t)pci->bar[1] << 32;
  return result;
}

static bool xhci_map_mmio(uint64_t phys, uint64_t length) {
  return pci_map_mmio(phys, length) != NULL;
}

static int xhci_isoch_submit(struct usb_hcd *hcd,
                             struct usb_isoch_stream *stream,
                             struct usb_isoch_packet *packet) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_isoch_state *state = stream ? stream->hcd_data : NULL;
  struct xhci_slot *slot = stream && stream->dev ? stream->dev->hcd_data : NULL;
  uint32_t expected = 0;
  hal_irq_state_t irq_flags = hal_irq_save();
  if (!hc || !state || !packet ||
      __atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE) ||
      !__atomic_compare_exchange_n(&state->submitting, &expected, 1, false,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    hal_irq_restore(irq_flags);
    return -1;
  }
  if (!__atomic_load_n(&stream->active, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&state->stopping, __ATOMIC_ACQUIRE) || !slot ||
      !slot->enabled || !stream->dev->connected ||
      !packet->buffer || !packet->buffer_phys || !packet->length ||
      packet->length > state->interval_bytes ||
      /* One TRB cannot cross a 64 KiB boundary. */
      (packet->buffer_phys & 0xFFFFU) + packet->length > 0x10000U) {
    __atomic_store_n(&state->submitting, 0, __ATOMIC_RELEASE);
    hal_irq_restore(irq_flags);
    return -1;
  }
  uint16_t index = state->enqueue;
  if (__atomic_load_n(&state->packets[index], __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&state->submitting, 0, __ATOMIC_RELEASE);
    hal_irq_restore(irq_flags);
    return -1;
  }
  struct xhci_trb *trb = &state->ring[index];
  trb->parameter = packet->buffer_phys;
  trb->status = packet->length;
  __atomic_store_n(&state->packets[index], packet, __ATOMIC_RELEASE);
  /* Cycle is published last so the controller cannot observe an incomplete
   * TRB while a prior doorbell is still advancing the ring. */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  uint32_t control = XHCI_TRB_TYPE(XHCI_TRB_ISOCH) | XHCI_TRB_IOC |
                     XHCI_TRB_SIA | state->cycle;
  if (state->endpoint_id & 1U) {
    /* Bursts in the TD, and packets in the last one, both less one. */
    uint32_t burst = state->max_burst + 1U;
    uint32_t count = (packet->length + state->max_packet - 1U) /
                     state->max_packet;
    uint32_t last = count % burst ? count % burst : burst;
    control |= XHCI_TRB_ISP | (((count + burst - 1U) / burst - 1U) << 7) |
               ((last - 1U) << 16);
    /* A video endpoint completes 8000 packets a second. Every one gets an
     * event, but only one in eight an interrupt. */
    if (hc->version >= 0x100U && (index & 7U) != 7U)
      control |= XHCI_TRB_BEI;
  }
  trb->control = control;
  state->submitted++;
  state->enqueue++;
  if (state->enqueue == XHCI_ISOCH_RING_TRBS) {
    state->ring[XHCI_ISOCH_RING_TRBS].control =
        XHCI_TRB_TYPE(XHCI_TRB_LINK) | state->cycle | (1U << 1);
    state->enqueue = 0;
    state->cycle ^= 1U;
  }
  __atomic_thread_fence(__ATOMIC_RELEASE);
  hc->doorbells[slot->id] = state->endpoint_id;
  state->doorbells++;
  __atomic_store_n(&state->submitting, 0, __ATOMIC_RELEASE);
  hal_irq_restore(irq_flags);
  return 0;
}

/* Command and control waits can last a whole timeout.  Holding a spinlock
 * for that long kept interrupts masked on the CPU, starving TLB shootdowns
 * and the timer.  These locks leave interrupts as the caller had them: a
 * thread waits with interrupts on, and a caller in interrupt context
 * (interrupts masked on entry) tries once, so it never spins against the
 * thread it interrupted. */
/* The owner is in a scheduler hold. A thread killed with one of these flags
 * set would leave every later caller spinning on it. */
bool xhci_wait_lock(uint8_t *busy) {
  sched_hold_enter();
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  bool may_wait = (flags & SPINLOCK_RFLAGS_IF) != 0;
  while (__atomic_test_and_set(busy, __ATOMIC_ACQUIRE)) {
    if (!may_wait) {
      sched_hold_exit();
      return false;
    }
    hal_cpu_relax();
  }
  return true;
}

void xhci_isoch_finish_pending(struct xhci_isoch_state *state) {
  for (uint32_t i = 0; i < XHCI_ISOCH_RING_TRBS; i++) {
    struct usb_isoch_packet *packet =
        __atomic_exchange_n(&state->packets[i], NULL, __ATOMIC_ACQ_REL);
    if (!packet)
      continue;
    packet->actual_length = 0;
    packet->completion_code = 0xFFU; /* cancelled by host */
    __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
    state->cancellations++;
  }
}

static bool xhci_isoch_cancel(struct usb_hcd *hcd,
                              struct usb_isoch_stream *stream) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_isoch_state *state = stream ? stream->hcd_data : NULL;
  struct xhci_slot *slot = stream && stream->dev ? stream->dev->hcd_data : NULL;
  if (!stream)
    return false;
  if (!hc || !state)
    return false;
  if (!__atomic_load_n(&stream->active, __ATOMIC_ACQUIRE)) {
    if (__atomic_load_n(&state->disconnected, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&state->reserved, __ATOMIC_ACQUIRE)) {
      stream->dev = NULL;
      __atomic_store_n(&state->disconnected, false, __ATOMIC_RELEASE);
      state->quarantined = false;
      __atomic_store_n(&state->reserved, 0, __ATOMIC_RELEASE);
    }
    return true;
  }
  if (!slot)
    return false;
  uint32_t expected_transition = 0;
  if (!__atomic_compare_exchange_n(&slot->isoch_transition,
                                   &expected_transition, 1, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return false;
  __atomic_store_n(&state->stopping, true, __ATOMIC_RELEASE);
  while (__atomic_load_n(&state->submitting, __ATOMIC_ACQUIRE))
    io_wait();
  bool endpoint_stopped = xhci_submit_command(
      hc, 0, 0,
      XHCI_TRB_TYPE(XHCI_TRB_STOP_ENDPOINT) |
          ((uint32_t)state->endpoint_id << 16) |
          ((uint32_t)slot->id << 24),
      NULL);
  bool teardown_safe = false;
  if (endpoint_stopped) {
    /* Disable the endpoint context so a later open can safely add it again. */
    memset(slot->input_context, 0, 4096);
    uint32_t *icc = xhci_context(slot->input_context, 0, hc->context_64);
    uint32_t *sc = xhci_context(slot->input_context, 1, hc->context_64);
    uint32_t *out_sc = xhci_context(slot->output_context, 0, hc->context_64);
    memcpy(sc, out_sc, hc->context_64 ? 64U : 32U);
    icc[0] = 1U << state->endpoint_id;
    /* Preserve the slot context and recompute Context Entries after the drop. */
    uint8_t remaining_dci = 1;
    for (uint8_t dci = 2; dci <= 31; dci++) {
      if (dci == state->endpoint_id)
        continue;
      uint32_t *other_ep = xhci_context(slot->output_context, dci,
                                        hc->context_64);
      if ((other_ep[0] & 7U) != 0U)
        remaining_dci = dci;
    }
    sc[0] = (sc[0] & ~(0x1FU << 27)) | ((uint32_t)remaining_dci << 27);
    icc[1] = 1U; /* Add Slot Context while dropping this endpoint context. */
    if (xhci_submit_command(
            hc, slot->input_context_phys, 0,
            XHCI_TRB_TYPE(XHCI_TRB_CONFIGURE_ENDPOINT) |
                ((uint32_t)slot->id << 24),
            NULL)) {
      teardown_safe = true;
    } else {
      /* Endpoint DMA is stopped, so buffers are safe, but this DCI cannot be
       * re-added reliably until the slot is removed. Quarantine it. */
      slot->isoch_quarantined_mask |= 1U << state->endpoint_id;
      state->quarantined = true;
      teardown_safe = true;
    }
  }
  if (!endpoint_stopped) {
    /* If STOP Endpoint failed, disabling the slot is the only safe way to
     * revoke DMA ownership. This sacrifices the whole USB device. */
    if (xhci_submit_command(
            hc, 0, 0,
            XHCI_TRB_TYPE(XHCI_TRB_DISABLE_SLOT) |
                ((uint32_t)slot->id << 24),
            NULL)) {
      ((uint64_t *)hc->dcbaa)[slot->id] = 0;
      slot->enabled = false;
      teardown_safe = true;
    }
  }
  /* STOP Endpoint completion ends DMA. Drain transfer events and wait for
   * any event already copied by another drainer before returning buffers. */
  xhci_drain_events(hc, 0);
  xhci_wait_event_dispatch(hc);
  if (teardown_safe) {
    xhci_isoch_finish_pending(state);
    __atomic_store_n(&state->stopping, false, __ATOMIC_RELEASE);
    __atomic_store_n(&stream->active, false, __ATOMIC_RELEASE);
    stream->dev = NULL;
    __atomic_store_n(&state->reserved, 0, __ATOMIC_RELEASE);
    hcd->stats.cancellations++;
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return true;
  } else {
    __atomic_store_n(&state->stopping, false, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    kprintf("%s", ("[XHCI] Isochronous cancel failed; packet buffers remain owned\n"));
    return false;
  }
}

/* For the frame-stall watcher: did the controller signal at all during a gap? */
uint64_t xhci_irq_total;

void xhci_irq(struct registers *regs) {
  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = xhci_controllers[i];
    if (hc->irq_vector == 0xFF || regs->int_no != hc->irq_vector)
      continue;
    __atomic_add_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
    uint32_t iman = mmio_read32(hc->runtime + 0x20, 0);
    if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE)) {
      mmio_write32(hc->runtime + 0x20, 0, iman | XHCI_IMAN_IP);
      __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
      return;
    }
    if (!__atomic_load_n(&hc->probed, __ATOMIC_ACQUIRE)) {
      /* Probe still owns the event ring and polls it; just acknowledge. */
      mmio_write32(hc->runtime + 0x20, 0, (iman & XHCI_IMAN_IE) | XHCI_IMAN_IP);
      __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
      return;
    }
    hc->interrupts++;
    hc->irq_count++;
    __atomic_add_fetch(&xhci_irq_total, 1, __ATOMIC_RELAXED);
    if (!hc->irq_reported) {
      hc->irq_reported = true;
      kprintf("%s", (hc->msix_enabled ? "[XHCI] MSI-X interrupt received\n"
                                 : "[XHCI] MSI interrupt received\n"));
    }
    /* IMAN.IP is RW1C. Acknowledge this interrupter before consuming its
       event ring; ERDP.EHB is cleared as the dequeue pointer advances. */
    mmio_write32(hc->runtime + 0x20, 0,
                 (iman & XHCI_IMAN_IE) | XHCI_IMAN_IP);
    xhci_drain_events(hc, 0);
    /* Port reset and USB enumeration can sleep/poll for tens of milliseconds
     * per device; xhci_port_worker() drains pending_ports in process context
     * so the IRQ handler never stalls a CPU with interrupts disabled. */
    usb_kbd_poll();
    usb_mouse_poll();
    /* Refill audio here rather than only in the usb-audio thread, which waits
     * for a CPU when every core is busy. Never from xhci_drain_events(): some
     * of its callers hold the ALSA pump lock. */
    if (__atomic_exchange_n(&hc->isoch_event, false, __ATOMIC_ACQ_REL)) {
      usb_audio_poll();
      usb_video_poll();
    }
    __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
    return;
  }
}

/* Ports report connect status only after link training finishes, which can
 * take hundreds of milliseconds after a host reset.  A single scan right
 * after probe therefore misses devices on real controllers.  Sweep for
 * connected-but-unclaimed ports; the caller bounds how many times this runs
 * and we claim at most one port per sweep so a reset cannot stall for long. */
static void xhci_rescan_idle_ports(struct xhci_controller *hc) {
  if (!hc->running)
    return;
  uint8_t limit = hc->max_ports < 32 ? hc->max_ports : 32;
  for (uint8_t port = 0; port < limit; port++) {
    if (hc->connected_ports & (1U << port))
      continue;
    uint32_t offset = XHCI_PORTSC + port * 0x10U;
    uint32_t ps = mmio_read32(hc->op, offset);
    if (!(ps & XHCI_PORT_CCS))
      continue;
    /* Claim before the reset (see xhci_enumerate_ports). */
    hc->connected_ports |= 1U << port;
    if (!xhci_reset_port(hc, port)) {
      hc->connected_ports &= ~(1U << port);
      continue;
    }
    ps = mmio_read32(hc->op, offset);
    enum usb_speed speed = xhci_usb_speed(XHCI_PORT_SPEED(ps));
    if (speed == USB_SPEED_UNKNOWN) {
      kprintf("[XHCI] late port %u connected but speed unknown after reset "
            "(PORTSC=0x%08X)\n", port + 1, ps);
      hc->connected_ports &= ~(1U << port);
      continue;
    }
    usb_device_discovered(&hc->hcd, port, speed);
    kprintf("%s", ("[XHCI] Late device detected on port "));
    kprintf("%llu", (unsigned long long)(port));
    kprintf("%s", ("\n"));
    return;
  }
}

#define XHCI_ENUM_RETRY_MS 1000
#define XHCI_PORT_RESCAN_MS 500

wait_queue_t xhci_port_wait;
static volatile bool xhci_port_kick;
bool xhci_port_worker_started;

/* Safe from interrupt context. */
static void xhci_kick_port_worker(void) {
  __atomic_store_n(&xhci_port_kick, true, __ATOMIC_RELEASE);
  if (__atomic_load_n(&xhci_port_worker_started, __ATOMIC_ACQUIRE))
    wait_queue_wake_one(&xhci_port_wait);
}

/* Port resets, enumeration and slot teardown.
 *
 * Every step here waits on hardware: 500 ms per port reset type, 500 ms per
 * control transfer attempt, 1 s per command. This used to run from
 * xhci_msix_watchdog(), i.e. inside the BSP's timer interrupt, where those
 * waits degrade to busy loops with interrupts masked. One device that kept
 * failing enumeration then stopped CPU 0 for seconds: no ticks, no TLB
 * shootdown acks, and every other core piled up behind shootdown_lock and the
 * VFS-RCU barrier ("cpu 0 stopped taking timer ticks"). It must stay in
 * thread context with interrupts enabled. */
void xhci_port_worker(void) {
  struct thread *self = sched_get_current();
  uint64_t next_rescan_ms = 0;
  uint64_t next_enum_retry_ms = 0;
  for (;;) {
    wait_queue_entry_t entry = {.thread = self};
    hal_irq_state_t flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + XHCI_PORT_RESCAN_MS;
    self->state = THREAD_SLEEPING;
    wait_queue_add(&xhci_port_wait, &entry);
    bool kicked = __atomic_load_n(&xhci_port_kick, __ATOMIC_ACQUIRE);
    if (kicked)
      self->state = THREAD_RUNNING;
    hal_irq_restore(flags);
    if (!kicked)
      sched_yield();
    flags = hal_irq_save();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(&xhci_port_wait, &entry);
    hal_irq_restore(flags);

    kicked = __atomic_exchange_n(&xhci_port_kick, false, __ATOMIC_ACQ_REL);

    bool suspending = false;
    for (int i = 0; i < controller_count; i++)
      suspending |=
          __atomic_load_n(&xhci_controllers[i]->suspending, __ATOMIC_ACQUIRE);
    if (suspending)
      continue;

    uint64_t now = lapic_timer_get_ms();
    if (now >= next_enum_retry_ms) {
      usb_retry_failed_enumerations();
      next_enum_retry_ms = lapic_timer_get_ms() + XHCI_ENUM_RETRY_MS;
    }
    /* Late-enumeration sweep every ~500 ms: real controllers can report a
     * port's connect status long after the host reset, and a second device
     * (e.g. a mouse plugged in next to the keyboard's receiver) must still be
     * picked up while another port is already claimed.  Port status events
     * drive hotplug after this window. */
    bool do_rescan = now >= next_rescan_ms;
    if (do_rescan)
      next_rescan_ms = now + XHCI_PORT_RESCAN_MS;

    for (int i = 0; i < controller_count; i++) {
      struct xhci_controller *hc = xhci_controllers[i];
      __atomic_add_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
      if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE) || !hc->running) {
        __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
        continue;
      }
      bool enumerating = __atomic_load_n(&hc->enumerating, __ATOMIC_ACQUIRE) ||
                         !__atomic_load_n(&hc->probed, __ATOMIC_ACQUIRE);
      if (!enumerating &&
          (kicked ||
           __atomic_load_n(&hc->pending_ports, __ATOMIC_ACQUIRE) != 0))
        xhci_service_ports(hc);
      /* If a stream transition was already in flight, removal only marked the
       * slot pending; retry here once the short state transition has released
       * the per-slot gate. */
      for (uint32_t slot_id = 1; slot_id <= hc->max_slots; slot_id++) {
        struct xhci_slot *slot = &hc->slots[slot_id];
        if (__atomic_load_n(&slot->removal_pending, __ATOMIC_ACQUIRE) &&
            slot->device)
          xhci_remove_device(&hc->hcd, slot->device);
      }
      if (!enumerating && do_rescan && hc->late_rescan_attempts < 40) {
        hc->late_rescan_attempts++;
        xhci_rescan_idle_ports(hc);
      }
      __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
    }
  }
}

/* Lost-interrupt fallback. Runs in the BSP timer interrupt, so it may only
 * look at cached DMA memory and requeue transfers; anything that waits for the
 * controller belongs in xhci_port_worker(). */
void xhci_msix_watchdog(void) {
  static bool checking;
  static uint64_t next_watchdog_ms;
  if (__atomic_test_and_set(&checking, __ATOMIC_ACQUIRE))
    return;

  /* This fallback inspects the event ring, endpoint recovery state, and slot
   * table. Running it at every LAPIC tick needlessly steals BSP time from the
   * desktop on interrupt-capable controllers. IRQs still service events
   * immediately; a 10 ms watchdog interval is only the lost-IRQ fallback. */
  uint64_t now = lapic_timer_get_ms();
  if (now < next_watchdog_ms) {
    __atomic_clear(&checking, __ATOMIC_RELEASE);
    return;
  }
  next_watchdog_ms = now + 10;
  bool need_worker = false;

  for (int i = 0; i < controller_count; i++) {
    if (__atomic_load_n(&xhci_controllers[i]->suspending, __ATOMIC_ACQUIRE)) {
      __atomic_clear(&checking, __ATOMIC_RELEASE);
      return;
    }
  }

  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = xhci_controllers[i];
    __atomic_add_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&hc->suspending, __ATOMIC_ACQUIRE)) {
      __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
      continue;
    }
    if (!hc->running) {
      __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
      continue;
    }
    /* This reads only cached DMA memory. It recovers lost interrupt edges and
       supports controllers which expose neither MSI-X nor MSI. */
    uint64_t before = hc->events_seen;
    xhci_drain_events(hc, 0);
    for (uint32_t pipe_index = 0; pipe_index < XHCI_MAX_INTERRUPT_PIPES;
         pipe_index++) {
      struct xhci_interrupt_state *state = &hc->interrupt_pipes[pipe_index];
      if (state->pipe.active &&
          __atomic_load_n(&state->needs_resubmit, __ATOMIC_ACQUIRE))
        xhci_interrupt_submit(hc, state);
    }
    bool enumerating = __atomic_load_n(&hc->enumerating, __ATOMIC_ACQUIRE) ||
                       !__atomic_load_n(&hc->probed, __ATOMIC_ACQUIRE);
    if (!enumerating &&
        (hc->events_seen != before ||
         __atomic_load_n(&hc->pending_ports, __ATOMIC_ACQUIRE) != 0))
      need_worker = true;
    /* Poll unconditionally: a mouse whose endpoint is NAKing produces no
     * events at all, and the driver's silent-endpoint recovery needs a tick
     * even when nothing happened.  The poll only inspects cached flags. */
    usb_kbd_poll();
    usb_mouse_poll();
    __atomic_sub_fetch(&hc->pm_activity, 1, __ATOMIC_ACQ_REL);
  }
  if (need_worker)
    xhci_kick_port_worker();
  __atomic_clear(&checking, __ATOMIC_RELEASE);
}

/* Re-write IMAN once message interrupts are enabled. QEMU's xHCI marks an
 * MSI-X vector "used" only from an IMAN write made while MSI-X is enabled
 * (xhci_intr_update -> msix_vector_use); msix_notify() silently drops
 * notifications on an unused vector yet still clears IMAN.IP. xhci_start()
 * wrote IMAN before MSI-X existed, so every interrupt was discarded: zero
 * deliveries ever, and all USB input waited for the BSP-tick watchdog (the
 * 150-400 ms desktop input hitches). Linux enables MSI-X before the
 * interrupter for the same reason. Writing IP clears any stale pending bit;
 * events already queued re-raise on the next ERDP update.
 *
 * Called only at the very end of probe: once armed, a queued port-change
 * event interrupts at once and the IRQ handler enumerates ports. Arming it
 * inside xhci_setup_msix() did that before the hcd operations
 * (control_device, address_device, ...) were installed, so every device
 * failed "get device descriptor" and its port stayed claimed -- no keyboard
 * or mouse at all. */
static void xhci_arm_interrupter(struct xhci_controller *hc) {
  mmio_write32(hc->runtime + 0x20, 0x00, XHCI_IMAN_IE | XHCI_IMAN_IP);
}

static bool xhci_setup_msix(struct xhci_controller *hc) {
  hc->irq_vector = 0xFF;
  if (!pci_msix_init(hc->pci, &hc->msix))
    return false;
  int vector = interrupt_vector_alloc(xhci_irq);
  if (vector < 0)
    return false;
  hc->irq_vector = (uint8_t)vector;
  if (!pci_msix_program(&hc->msix, 0, hc->irq_vector,
                        (uint8_t)lapic_get_id()) ||
      !pci_msix_enable(&hc->msix)) {
    interrupt_vector_free(hc->irq_vector);
    hc->irq_vector = 0xFF;
    return false;
  }
  /* Unmasking can synchronously deliver an already-pending event. Publish
     the enabled state first so the ISR accepts that first edge. */
  hc->msix_enabled = true;
  pci_msix_mask(&hc->msix, 0, false);
  return true;
}

static bool xhci_setup_msi(struct xhci_controller *hc) {
  int vector = interrupt_vector_alloc(xhci_irq);
  if (vector < 0)
    return false;
  hc->irq_vector = (uint8_t)vector;
  if (!pci_msi_enable(hc->pci, &hc->msi, hc->irq_vector,
                      (uint8_t)lapic_get_id())) {
    interrupt_vector_free(hc->irq_vector);
    hc->irq_vector = 0xFF;
    return false;
  }
  hc->msi_enabled = true;
  return true;
}

bool xhci_probe(struct pci_device *pci) {
  last_probe_failure = "controller limit";
  if (controller_count >= XHCI_MAX_CONTROLLERS)
    return false;
  if (!xhci_controllers[controller_count]) {
    last_probe_failure = "controller allocation";
    xhci_controllers[controller_count] = kmalloc(sizeof(struct xhci_controller));
    if (!xhci_controllers[controller_count])
      return false;
  }
  struct xhci_controller *hc = xhci_controllers[controller_count];
  memset(hc, 0, sizeof(*hc));
  hc->debug_stage = "probe begin";
  hc->pci = pci;
  kprintf("[XHCI] probing %02x:%02x.%u vendor=0x%04X device=0x%04X\n",
        pci->bus, pci->slot, pci->func, pci->vendor_id, pci->device_id);
  if (!xhci_pci_prepare(pci)) {
    last_probe_failure = "PCI BAR restore";
    return false;
  }
  hc->mmio_phys = xhci_bar0(pci);
  if (!hc->mmio_phys) {
    last_probe_failure = "invalid BAR0";
    kprintf("[XHCI] %02x:%02x.%u invalid BAR0=0x%08X\n", pci->bus, pci->slot,
          pci->func, pci->bar[0]);
    return false;
  }
  // PCI MMIO is not guaranteed to be covered by Limine's HHDM mappings.
  // Map the capability page first; DBOFF/RTSOFF then tell us how much more
  // of the aperture is required.
  if (!xhci_map_mmio(hc->mmio_phys, 4096)) {
    last_probe_failure = "capability MMIO map";
    kprintf("%s", ("[XHCI] Failed to map capability MMIO page\n"));
    return false;
  }
  hc->cap = (volatile uint8_t *)(hc->mmio_phys + pmm_get_hhdm_offset());
  hc->cap_length = *(volatile uint8_t *)hc->cap;
  /* A 32-bit read: some controllers answer narrower ones with zero. */
  hc->version = (uint16_t)(mmio_read32(hc->cap, 0) >> 16);
  uint32_t hcs1 = mmio_read32(hc->cap, 0x04);
  uint32_t hcs2 = mmio_read32(hc->cap, 0x08);
  uint32_t hcc1 = mmio_read32(hc->cap, 0x10);
  hc->max_slots = hcs1 & 0xFFU;
  hc->max_interrupters = (hcs1 >> 8) & 0x7FFU;
  hc->max_ports = (hcs1 >> 24) & 0xFFU;
  /* HCSPARAMS2 stores bits 4:0 of Max Scratchpad Buffers in 31:27 and
     bits 9:5 in 25:21. These fields are easy to accidentally reverse. */
  hc->scratchpad_count = ((hcs2 >> 27) & 0x1FU) |
                         (((hcs2 >> 21) & 0x1FU) << 5);
  hc->ac64 = hcc1 & 1U;
  last_ac64 = hc->ac64;
  hc->context_64 = hcc1 & (1U << 2);
  kprintf("%s", ("[XHCI] Found controller: version="));
  kprintf("0x%08X", (unsigned)(hc->version));
  kprintf("%s", (" slots="));
  kprintf("%llu", (unsigned long long)(hc->max_slots));
  kprintf("%s", (" ports="));
  kprintf("%llu", (unsigned long long)(hc->max_ports));
  kprintf("%s", (" scratchpads="));
  kprintf("%llu", (unsigned long long)(hc->scratchpad_count));
  kprintf("%s", ("\n"));
  xhci_parse_protocols(hc, hcc1);
  if (hc->cap_length < 0x20 || !hc->max_slots || !hc->max_ports ||
      !hc->max_interrupters || !(mmio_read32(hc->cap + hc->cap_length,
                                             XHCI_PAGESIZE) & 1U)) {
    last_probe_failure = "capability validation";
    kprintf("%s", ("[XHCI] Capability validation failed\n"));
    return false;
  }
  uint32_t dboff = mmio_read32(hc->cap, 0x14) & ~3U;
  uint32_t rtsoff = mmio_read32(hc->cap, 0x18) & ~0x1FU;
  uint64_t required = (uint64_t)hc->cap_length + 0x400U +
                      (uint64_t)hc->max_ports * 0x10U;
  uint64_t doorbell_end = (uint64_t)dboff +
                          ((uint64_t)hc->max_slots + 1U) * 4U;
  uint64_t runtime_end = (uint64_t)rtsoff + 0x40U;
  if (doorbell_end > required)
    required = doorbell_end;
  if (runtime_end > required)
    required = runtime_end;
  if (!dboff || !rtsoff || required > 0x100000U ||
      !xhci_map_mmio(hc->mmio_phys, required)) {
    last_probe_failure = "register MMIO extent";
    kprintf("%s", ("[XHCI] Invalid or unmappable MMIO register extent\n"));
    return false;
  }
  hc->op = hc->cap + hc->cap_length;
  hc->doorbells = (volatile uint32_t *)(hc->cap + dboff);
  hc->runtime = hc->cap + rtsoff;
  hc->debug_stage = "registers mapped";

  xhci_legacy_handoff(hc, hcc1);
  hc->debug_stage = "legacy handoff complete";
  if (!xhci_halt_reset(hc)) {
    last_probe_failure = "halt/reset timeout";
    kprintf("%s", ("[XHCI] Controller halt/reset failed\n"));
    return false;
  }
  if (!xhci_alloc_runtime(hc)) {
    last_dma_layer = dma_get_last_failure();
    last_dma_flags = dma_get_last_flags();
    last_dma_phys = dma_get_last_phys();
    last_probe_failure = "runtime DMA allocation";
    kprintf("%s", ("[XHCI] Runtime DMA allocation failed\n"));
    return false;
  }
  if (!xhci_start(hc)) {
    last_probe_failure = "controller start timeout";
    kprintf("%s", ("[XHCI] Controller start failed\n"));
    return false;
  }
  hc->debug_stage = "controller running";
  controller_count++;
  if (!xhci_setup_msix(hc))
    xhci_setup_msi(hc);
  if (!xhci_noop_command(hc))
  {
    /* Keep the controller registered: a first-command timeout can be a
     * one-off (firmware handoff settling, slow silicon) and the timer-driven
     * event drain may recover it.  Later commands fail with their own
     * diagnostics if the rings are genuinely dead. */
    last_probe_failure = "command ring timeout";
    kprintf("%s", ("[XHCI] Warning: noop command timed out; keeping controller\n"));
  }
  hc->hcd.priv = hc;
  hc->hcd.name = "xhci";
  hc->hcd.control_transfer = NULL;
  hc->hcd.control_device = xhci_control_device;
  hc->hcd.device_prepare = xhci_prepare_device;
  hc->hcd.address_device = xhci_address_device;
  hc->hcd.device_removed = xhci_remove_device;
  hc->hcd.interrupt_open = xhci_interrupt_open;
  hc->hcd.interrupt_completed = xhci_interrupt_completed;
  hc->hcd.interrupt_resubmit = xhci_interrupt_resubmit;
  hc->hcd.interrupt_cancel = xhci_interrupt_cancel;
  hc->hcd.isoch_open = xhci_isoch_open;
  hc->hcd.isoch_open_in = xhci_isoch_open_in;
  hc->hcd.isoch_submit = xhci_isoch_submit;
  hc->hcd.isoch_cancel = xhci_isoch_cancel;
  hc->hcd.hub_configure = xhci_hub_configure;
  hc->hcd.bulk_open = xhci_bulk_open;
  hc->hcd.bulk_transfer = xhci_bulk_transfer;
  hc->hcd.bulk_clear_halt = xhci_bulk_clear_halt;
  hc->hcd.bulk_close = xhci_bulk_close;
  kprintf("%s", ("[XHCI] Command/event rings operational (v"));
  kprintf("0x%08X", (unsigned)(hc->version));
  if (hc->msix_enabled)
    kprintf("%s", (", MSI-X)\n"));
  else if (hc->msi_enabled)
    kprintf("%s", (", MSI)\n"));
  else
    kprintf("%s", (", timer fallback)\n"));
  __atomic_store_n(&hc->enumerating, true, __ATOMIC_RELEASE);
  /* Only now that this controller is known to run: if it had failed, the
   * devices would have stayed usable on EHCI. The wait covers the connect
   * debounce, so the first scan finds what moved. */
  if (xhci_intel_route_ports(pci, true))
    xhci_delay_ms(150);
  xhci_power_ports(hc);
  xhci_enumerate_ports(hc);
  hc->pending_ports = 0;
  __atomic_store_n(&hc->enumerating, false, __ATOMIC_RELEASE);
  __atomic_store_n(&hc->probed, true, __ATOMIC_RELEASE);
  if (hc->msix_enabled || hc->msi_enabled) {
    xhci_arm_interrupter(hc);
    /* Consume anything queued while polling, clearing EHB so the next event
     * raises an interrupt. */
    xhci_drain_events(hc, 0);
  }
  hc->debug_usbcmd = mmio_read32(hc->op, XHCI_USBCMD);
  hc->debug_usbsts = mmio_read32(hc->op, XHCI_USBSTS);  last_probe_failure = "none";
  return true;
}
