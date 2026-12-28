#include "ehci_internal.h"

// Global interrupt pipe array (shared across all EHCI controllers)
struct ehci_int_pipe int_pipes[EHCI_MAX_INT_PIPES];
int int_pipe_count = 0;

// Global isochronous stream array (shared across all EHCI controllers)
struct ehci_isoch_state isoch_streams[EHCI_MAX_ISOCH_STREAMS];

/* io_wait() writes to legacy port 0x80 and therefore causes a VM exit for
 * every iteration under KVM.  EHCI waits are measured in real milliseconds;
 * use the already calibrated monotonic clock and PAUSE while polling. */
void ehci_sleep_or_relax(uint32_t ms) {
  struct thread *self = sched_get_current();
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  if (ms && self && !self->is_idle && (flags & SPINLOCK_RFLAGS_IF)) {
    uint64_t deadline = lapic_timer_get_ms() + ms;
    while (lapic_timer_get_ms() < deadline) {
      hal_irq_state_t iflags = hal_irq_save();
      uint64_t now = lapic_timer_get_ms();
      if (now >= deadline) {
        hal_irq_restore(iflags);
        break;
      }
      self->wakeup_ticks = lapic_timer_get_ticks() + (deadline - now);
      self->state = THREAD_SLEEPING;
      lapic_timer_rearm_if_earlier(deadline);
      hal_irq_restore(iflags);
      sched_yield();
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
    }
    return;
  }
  hal_cpu_relax();
}

void ehci_delay_ms(uint32_t ms) {
  uint64_t deadline = lapic_timer_get_ms() + ms;
  if (ms && sched_get_current()) {
    ehci_sleep_or_relax(ms);
    if (lapic_timer_get_ms() >= deadline)
      return;
  }
  while (lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
}

/* Serializes the shared control QH/qTDs and the async list. A thread waits with
 * interrupts on; a caller with interrupts masked tries once, so it never spins
 * against the thread it interrupted (same contract as xhci_wait_lock). The
 * owner is in a scheduler hold: killed here, it would block the bus for good. */
bool ehci_async_lock(struct ehci_controller *hc) {
  sched_hold_enter();
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  while (__atomic_test_and_set(&hc->async_busy, __ATOMIC_ACQUIRE)) {
    if (!(flags & SPINLOCK_RFLAGS_IF)) {
      sched_hold_exit();
      return false;
    }
    ehci_sleep_or_relax(1);
  }
  return true;
}

// BIOS Handover (EECP)

void ehci_bios_handover(struct ehci_controller *hc) {
  uint32_t hccparams = ehci_read_cap32(hc, EHCI_CAP_HCCPARAMS);
  uint8_t eecp_offset = (hccparams >> 8) & 0xFF;

  for (int guard = 0; eecp_offset >= 0x40 && guard < 32; guard++) {
    uint32_t legsup =
        pci_config_read32(hc->pci_bus, hc->pci_slot, hc->pci_func, eecp_offset);
    if ((legsup & 0xFF) == EHCI_EECP_ID_LEGACY) {
      pci_config_write32(hc->pci_bus, hc->pci_slot, hc->pci_func, eecp_offset,
                         legsup | EHCI_LEGACY_OS_OWNED);
      if (legsup & EHCI_LEGACY_BIOS_OWNED) {
        kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: BIOS owns controller. Waiting for handover...\n"));
        uint64_t deadline = lapic_timer_get_ms() + 1000;
        while (lapic_timer_get_ms() < deadline) {
          legsup = pci_config_read32(hc->pci_bus, hc->pci_slot, hc->pci_func,
                                     eecp_offset);
          if (!(legsup & EHCI_LEGACY_BIOS_OWNED))
            break;
          hal_cpu_relax();
        }
      }
      pci_config_write32(hc->pci_bus, hc->pci_slot, hc->pci_func,
                         eecp_offset + 4, 0);
      return;
    }
    uint8_t next = (legsup >> 8) & 0xFF;
    if (next == eecp_offset)
      break;
    eecp_offset = next;
  }

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: No EECP legacy cap found (BIOS handover not needed).\n"));
}

// Reset and Initialization

void ehci_controller_reset(struct ehci_controller *hc) {
  // 1. Stop the controller if it's running
  uint32_t cmd = ehci_read_op(hc, EHCI_REG_USBCMD);
  cmd &= ~EHCI_CMD_RS;
  ehci_write_op(hc, EHCI_REG_USBCMD, cmd);

  // Wait for it to stop
  uint64_t stop_deadline = lapic_timer_get_ms() + 100;
  while (!(ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_HALTED) &&
         lapic_timer_get_ms() < stop_deadline)
    hal_cpu_relax();

  // 2. Issue Reset
  ehci_write_op(hc, EHCI_REG_USBCMD, EHCI_CMD_HCRESET);

  // 3. Wait for reset to complete
  uint64_t reset_deadline = lapic_timer_get_ms() + 1000;
  while (ehci_read_op(hc, EHCI_REG_USBCMD) & EHCI_CMD_HCRESET) {
    if (lapic_timer_get_ms() >= reset_deadline) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " EHCI: Reset timed out!\n"));
      return;
    }
    hal_cpu_relax();
  }
}

void ehci_init_schedule(struct ehci_controller *hc) {
  // Asynchronous Schedule
  // Allocate Dummy QH for Asynchronous Schedule
  uint64_t phys;
  hc->async_qh = (struct ehci_qh *)dma_alloc_page(&phys);
  memset(hc->async_qh, 0, 4096);
  hc->async_qh_phys = (uint32_t)phys;

  // Initialize Dummy QH
  hc->async_qh->link = hc->async_qh_phys | EHCI_PTR_QH;
  hc->async_qh->ep_char = (1 << 15); // H (Head of Reclamation) bit
  hc->async_qh->overlay.next = EHCI_PTR_TERMINATE;
  hc->async_qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  hc->async_qh->overlay.token = 0; // Not active

  // Set the Asynchronous List Address
  ehci_write_op(hc, EHCI_REG_ASYNCLISTADDR, hc->async_qh_phys);

  // Periodic Schedule
  // Allocate the 4KB Periodic Frame List (1024 × 32-bit pointers)
  hc->periodic_list = (uint32_t *)dma_alloc_page(&phys);
  hc->periodic_list_phys = (uint32_t)phys;

  // Initialize all entries to TERMINATE (no interrupt QHs linked yet)
  for (int i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++) {
    hc->periodic_list[i] = EHCI_PTR_TERMINATE;
  }

  // Tell the hardware where the periodic list is
  ehci_write_op(hc, EHCI_REG_PERIODICLISTBASE, hc->periodic_list_phys);

  // Interrupt Pipe Pools (QHs + qTDs for HID devices)
  hc->int_qh_pool = (struct ehci_qh *)dma_alloc_page(&phys);
  memset(hc->int_qh_pool, 0, 4096);
  hc->int_qh_pool_phys = (uint32_t)phys;

  hc->int_qtd_pool = (struct ehci_qtd *)dma_alloc_page(&phys);
  memset(hc->int_qtd_pool, 0, 4096);
  hc->int_qtd_pool_phys = (uint32_t)phys;

  // Control Transfer Pools
  hc->qh_pool = (struct ehci_qh *)dma_alloc_page(&phys);
  memset(hc->qh_pool, 0, 4096);
  hc->qh_pool_phys = (uint32_t)phys;

  hc->qtd_pool = (struct ehci_qtd *)dma_alloc_page(&phys);
  memset(hc->qtd_pool, 0, 4096);
  hc->qtd_pool_phys = (uint32_t)phys;

  hc->transfer_buffer = dma_alloc_page(&phys);
  hc->transfer_buffer_phys = (uint32_t)phys;
}

// Port Management

void ehci_reset_port(struct ehci_controller *hc, uint8_t port) {
  uint32_t reg = EHCI_REG_PORTSC + (port * 4);
  uint32_t status = ehci_read_op(hc, reg);

  // 1. Kick off reset
  // The spec says write 0 to bit 2 (Port Enable) and 1 to bit 8 (Port Reset).
  // Preserve connect status, clear enable and change bits, set reset.
  status &= ~(EHCI_PORT_ENABLE | EHCI_PORT_EN_CHANGE);
  status |= EHCI_PORT_RESET;
  ehci_write_op(hc, reg, status);

  // 2. Hold reset for 50ms (USB 2.0 spec requires at least 50ms for root ports)
  ehci_delay_ms(50);

  // 3. Clear reset
  status = ehci_read_op(hc, reg);
  status &= ~EHCI_PORT_RESET;
  ehci_write_op(hc, reg, status);

  // 4. Wait for reset bit to actually clear (HC may take a few uframes)
  uint64_t clear_deadline = lapic_timer_get_ms() + 10;
  while (lapic_timer_get_ms() < clear_deadline) {
    status = ehci_read_op(hc, reg);
    if (!(status & EHCI_PORT_RESET))
      break;
    hal_cpu_relax();
  }

  // 5. Post-reset recovery delay (USB 2.0 spec TRSTRCY = 10ms minimum)
  ehci_delay_ms(10);

  // 6. Re-read status after recovery
  status = ehci_read_op(hc, reg);

  // 7. Clear any status change bits that got set during reset
  uint32_t clear_bits = status & (EHCI_PORT_EN_CHANGE | (1 << 3) | (1 << 5));
  if (clear_bits) {
    ehci_write_op(hc, reg, status | clear_bits);
    status = ehci_read_op(hc, reg);
  }

  // 8. If port is ENABLED, it's High-Speed (or QEMU FS/LS via built-in TT).
  // If port is NOT enabled, it's FS/LS requiring companion controller.
  if (!(status & EHCI_PORT_ENABLE)) {
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Port "));
    kprintf("%llu", (unsigned long long)(port));
    kprintf("%s", (": Not enabled after reset (FS/LS). Handing to companion...\n"));
    status |= EHCI_PORT_OWNER;
    ehci_write_op(hc, reg, status);
  } else {
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Port "));
    kprintf("%llu", (unsigned long long)(port));
    kprintf("%s", (": Device enabled (portsc="));
    kprintf("0x%08X", (unsigned)(status));
    kprintf("%s", (")\n"));
  }
}

// Control Transfers

/* Ring the Async Advance Doorbell (IAAD) after unlinking a QH from the
 * asynchronous schedule so the HC drops any cached QH/qTD pointers before
 * we reuse the memory for the next transfer. */
void ehci_async_doorbell(struct ehci_controller *hc) {
  if (!(ehci_read_op(hc, EHCI_REG_USBCMD) & EHCI_CMD_ASE))
    return;
  ehci_write_op(hc, EHCI_REG_USBSTS, EHCI_STS_IAA);
  uint32_t cmd = ehci_read_op(hc, EHCI_REG_USBCMD);
  ehci_write_op(hc, EHCI_REG_USBCMD, cmd | EHCI_CMD_IAAD);
  uint64_t deadline = lapic_timer_get_ms() + 20;
  while (lapic_timer_get_ms() < deadline) {
    if (ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_IAA) {
      ehci_write_op(hc, EHCI_REG_USBSTS, EHCI_STS_IAA);
      return;
    }
    hal_cpu_relax();
  }
}

void ehci_fill_qh_ep(struct ehci_qh *qh, uint8_t addr, uint8_t ep_num,
                            enum usb_speed speed, uint16_t mps,
                            bool is_control, struct usb_device *tt_hub,
                            uint8_t tt_port, uint8_t s_mask, uint8_t c_mask) {
  uint32_t eps;
  if (speed == USB_SPEED_LOW)
    eps = QH_EP_SPEED_LOW;
  else if (speed == USB_SPEED_FULL)
    eps = QH_EP_SPEED_FULL;
  else
    eps = QH_EP_SPEED_HIGH;

  uint32_t c_flag = (is_control && eps != QH_EP_SPEED_HIGH) ? (1U << 27) : 0U;
  qh->ep_char = (uint32_t)addr | ((uint32_t)(ep_num & 0x0F) << 8) | eps |
                (1U << 14) | ((uint32_t)mps << 16) | c_flag;

  uint32_t caps = (1U << 30); /* Mult = 1 */
  if (tt_hub && (speed == USB_SPEED_LOW || speed == USB_SPEED_FULL)) {
    caps |= ((uint32_t)(tt_hub->address & 0x7F) << 16) |
            ((uint32_t)(tt_port & 0x7F) << 23);
  }
  caps |= (uint32_t)s_mask | ((uint32_t)c_mask << 8);
  qh->ep_caps = caps;
}

static int ehci_control_xfer_internal(struct ehci_controller *hc, uint8_t addr,
                                      enum usb_speed speed, uint16_t mps,
                                      struct usb_device *tt_hub,
                                      uint8_t tt_port,
                                      struct usb_control_request *req,
                                      void *data, uint16_t len,
                                      bool *stalled) {
  if (stalled)
    *stalled = false;
  if (!hc || !hc->present || len > 4032)
    return -1;

  if (mps == 0)
    mps = (speed == USB_SPEED_LOW) ? 8 : 64;

  if (!ehci_async_lock(hc))
    return -1;

  struct ehci_qtd *setup_qtd = &hc->qtd_pool[0];
  struct ehci_qtd *data_qtd = (len > 0) ? &hc->qtd_pool[1] : NULL;
  struct ehci_qtd *status_qtd = (len > 0) ? &hc->qtd_pool[2] : &hc->qtd_pool[1];

  uint32_t setup_phys = hc->qtd_pool_phys + (0 * sizeof(struct ehci_qtd));
  uint32_t data_phys = hc->qtd_pool_phys + (1 * sizeof(struct ehci_qtd));
  uint32_t status_phys =
      hc->qtd_pool_phys + ((len > 0 ? 2 : 1) * sizeof(struct ehci_qtd));

  memset(hc->qtd_pool, 0, 3 * sizeof(struct ehci_qtd));
  memcpy(hc->transfer_buffer, req, sizeof(struct usb_control_request));

  setup_qtd->next = (len > 0) ? data_phys : status_phys;
  setup_qtd->alt_next = EHCI_PTR_TERMINATE;
  setup_qtd->token = (QTD_PID_SETUP << 8) | (3 << 10) |
                     (sizeof(struct usb_control_request) << 16) |
                     QTD_TOKEN_ACTIVE;
  setup_qtd->buffer[0] = hc->transfer_buffer_phys;

  if (data_qtd) {
    bool is_in = (req->request_type & 0x80) != 0;
    if (!is_in && data)
      memcpy((uint8_t *)hc->transfer_buffer + 64, data, len);
    else if (is_in)
      memset((uint8_t *)hc->transfer_buffer + 64, 0, len);
    data_qtd->next = status_phys;
    data_qtd->alt_next = status_phys;
    data_qtd->token = ((is_in ? QTD_PID_IN : QTD_PID_OUT) << 8) | (3 << 10) |
                      ((uint32_t)len << 16) | (1U << 31) | QTD_TOKEN_ACTIVE;
    uint32_t buf_phys = hc->transfer_buffer_phys + 64;
    data_qtd->buffer[0] = buf_phys;
    data_qtd->buffer[1] = (buf_phys & ~0xFFFU) + 0x1000U;
  }

  bool status_in = (len == 0 || !(req->request_type & 0x80));
  status_qtd->next = EHCI_PTR_TERMINATE;
  status_qtd->alt_next = EHCI_PTR_TERMINATE;
  status_qtd->token = ((status_in ? QTD_PID_IN : QTD_PID_OUT) << 8) |
                      (3 << 10) | (0 << 16) | (1U << 31) | QTD_TOKEN_ACTIVE;

  struct ehci_qh *qh = &hc->qh_pool[0];
  uint32_t qh_phys = hc->qh_pool_phys;
  memset(qh, 0, sizeof(struct ehci_qh));
  ehci_fill_qh_ep(qh, addr, 0, speed, mps, true, tt_hub, tt_port, 0, 0);
  qh->overlay.next = setup_phys;
  qh->overlay.alt_next = EHCI_PTR_TERMINATE;

  asm volatile("mfence" ::: "memory");
  qh->link = hc->async_qh->link;
  hc->async_qh->link = qh_phys | EHCI_PTR_QH;
  asm volatile("mfence" ::: "memory");

  bool success = false;
  uint64_t transfer_start = lapic_timer_get_ms();
  uint64_t transfer_deadline = transfer_start + 500;
  while (lapic_timer_get_ms() < transfer_deadline) {
    asm volatile("" ::: "memory");
    if (!(status_qtd->token & QTD_TOKEN_ACTIVE)) {
      if (!(status_qtd->token & 0x7C))
        success = true;
      break;
    }
    if ((setup_qtd->token & QTD_TOKEN_HALTED) ||
        (data_qtd && (data_qtd->token & QTD_TOKEN_HALTED))) {
      break;
    }
    ehci_poll_pause(transfer_start);
  }
  /* Halted with no error bit means the device answered STALL. */
  uint32_t tokens = setup_qtd->token | status_qtd->token |
                    (data_qtd ? data_qtd->token : 0);
  if (stalled && !success)
    *stalled = (tokens & QTD_TOKEN_HALTED) &&
               !(tokens & (QTD_TOKEN_BUFF_ERR | QTD_TOKEN_BABBLE |
                           QTD_TOKEN_XACT_ERR));

  hc->async_qh->link = qh->link;
  asm volatile("mfence" ::: "memory");
  ehci_async_doorbell(hc);

  /* Like the xHCI driver, report the bytes the data stage really moved. */
  uint32_t actual = 0;
  if (success && data_qtd) {
    uint32_t rem = (data_qtd->token >> 16) & 0x7FFFU;
    actual = rem <= len ? len - rem : 0;
  }

  if (success && data && len > 0 && (req->request_type & 0x80)) {
    memcpy(data, (uint8_t *)hc->transfer_buffer + 64, len);
  }

  ehci_async_unlock(hc);
  return success ? (int)actual : -1;
}

int ehci_control_transfer(struct ehci_controller *hc, uint8_t addr,
                          struct usb_control_request *req, void *data,
                          uint16_t len, bool low_speed) {
  return ehci_control_xfer_internal(
      hc, addr, low_speed ? USB_SPEED_LOW : USB_SPEED_HIGH,
      low_speed ? 8 : 64, NULL, 0, req, data, len, NULL);
}

int ehci_hcd_control_transfer(struct usb_hcd *hcd, uint8_t addr,
                                     struct usb_control_request *req,
                                     void *data, uint16_t len,
                                     enum usb_speed speed) {
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  return ehci_control_xfer_internal(
      hc, addr, speed, (speed == USB_SPEED_LOW) ? 8 : 64, NULL, 0, req, data,
      len, NULL);
}

/* Hub request CLEAR_TT_BUFFER (USB 2.0 11.24.2.3). When a split transaction
 * dies half way, the hub keeps the result in one of the translator's few
 * buffers and NAKs new splits for it; enough of those and every full- or
 * low-speed device behind the hub times out. */
void ehci_clear_tt_buffer(struct ehci_controller *hc,
                                 struct usb_device *dev, uint8_t endpoint,
                                 bool control) {
  struct usb_device *hub = dev->tt_hub;
  if (!hub || !hub->connected || !dev->connected ||
      dev->speed == USB_SPEED_HIGH)
    return;
  struct usb_control_request req = {
      .request_type = 0x23,
      .request = 8,
      .value = (uint16_t)((endpoint & 0x0FU) | ((dev->address & 0x7FU) << 4) |
                          ((control ? 0U : 2U) << 11) |
                          ((endpoint & 0x80U) ? 0x8000U : 0U)),
      .index = hub->multi_tt ? dev->tt_port : 1,
      .length = 0,
  };
  /* A control endpoint has a buffer per direction. */
  for (int i = 0; i < (control ? 2 : 1); i++) {
    (void)ehci_control_xfer_internal(hc, hub->address, hub->speed,
                                     hub->desc.max_packet_size, NULL, 0, &req,
                                     NULL, 0, NULL);
    req.value ^= 0x8000U;
  }
}

int ehci_hcd_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                                   struct usb_control_request *req, void *data,
                                   uint16_t len) {
  if (!hcd || !dev)
    return -1;
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  bool stalled = false;
  int result = ehci_control_xfer_internal(
      hc, dev->address, dev->speed, dev->desc.max_packet_size, dev->tt_hub,
      dev->tt_port, req, data, len, &stalled);
  if (result < 0 && !stalled)
    ehci_clear_tt_buffer(hc, dev, 0, true);
  return result;
}

/* The frame-list word that points at a stream's descriptor for `frame`, and
 * the link word inside that descriptor. */
uint32_t ehci_isoch_entry(struct ehci_isoch_state *state,
                                 uint32_t frame) {
  if (!state->high_speed)
    return ehci_sitd_entry(state, frame);
  return (state->itds_phys[frame / EHCI_ITDS_PER_PAGE] +
          (frame % EHCI_ITDS_PER_PAGE) * (uint32_t)sizeof(struct ehci_itd)) |
         EHCI_PTR_ITD;
}

/* The link word of `frame` that holds `entry`, or, when `entry` is not among
 * the isochronous descriptors, the word that starts the QH chain. Caller holds periodic_lock. */
volatile uint32_t *ehci_periodic_slot(struct ehci_controller *hc,
                                             uint32_t frame, uint32_t entry) {
  volatile uint32_t *slot = &hc->periodic_list[frame];
  while (*slot != entry && !(*slot & EHCI_PTR_TERMINATE) &&
         ((*slot & EHCI_PTR_FSTN) == EHCI_PTR_SITD ||
          (*slot & EHCI_PTR_FSTN) == EHCI_PTR_ITD)) {
    volatile uint32_t *next = NULL;
    for (int i = 0; i < EHCI_MAX_ISOCH_STREAMS; i++) {
      struct ehci_isoch_state *state = &isoch_streams[i];
      if (state->linked && state->hc == hc &&
          ehci_isoch_entry(state, frame) == *slot) {
        next = ehci_isoch_link(state, frame);
        break;
      }
    }
    if (!next)
      break;
    slot = next;
  }
  return slot;
}
