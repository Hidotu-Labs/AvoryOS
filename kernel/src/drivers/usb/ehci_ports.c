#include "ehci_internal.h"

// Helpers
static void ehci_enumerate_ports(struct ehci_controller *hc);

static struct ehci_controller controllers[EHCI_MAX_CONTROLLERS];
static int ehci_count = 0;

// Global bulk pipe array (shared across all EHCI controllers)
static struct ehci_bulk_pipe bulk_pipes[EHCI_MAX_BULK_PIPES];

static inline uint8_t ehci_read_cap8(struct ehci_controller *hc, uint32_t reg) {
  return *(volatile uint8_t *)(hc->cap_base + reg);
}

static bool ehci_hcd_isoch_cancel(struct usb_hcd *hcd,
                                  struct usb_isoch_stream *stream) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  struct ehci_isoch_state *state = stream ? stream->hcd_data : NULL;
  if (!hc || !state)
    return false;

  spinlock_acquire(&hc->periodic_lock);
  if (!stream->active || state->stopping) {
    bool done = !stream->active;
    spinlock_release(&hc->periodic_lock);
    return done;
  }
  state->stopping = true;
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++) {
    uint32_t entry = ehci_isoch_entry(state, i);
    volatile uint32_t *slot = ehci_periodic_slot(hc, i, entry);
    if (*slot == entry)
      *slot = *ehci_isoch_link(state, i);
    if (!state->high_speed) {
      ehci_sitd_at(state, i)->token = 0;
      continue;
    }
    for (int t = 0; t < 8; t++)
      ehci_itd_at(state, i)->transaction[t] = 0;
  }
  state->linked = false;
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);

  /* After this the controller owns neither the siTDs nor the payloads. */
  ehci_periodic_quiesce(hc);

  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++) {
    struct usb_isoch_packet *packet = state->packets[i];
    if (!packet)
      continue;
    state->packets[i] = NULL;
    packet->actual_length = 0;
    packet->completion_code = 0xFFU; /* cancelled by host */
    __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
  }
  for (uint32_t i = 0; state->high_speed && i < EHCI_ITD_FIFO; i++) {
    struct usb_isoch_packet *packet = state->fifo[i].packet;
    if (!packet)
      continue;
    state->fifo[i].packet = NULL;
    packet->actual_length = 0;
    packet->completion_code = 0xFFU;
    __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
  }
  state->inflight = 0;
  __atomic_store_n(&stream->active, false, __ATOMIC_RELEASE);
  __atomic_store_n(&stream->dev, NULL, __ATOMIC_RELEASE);
  hcd->stats.cancellations++;
  return true;
}

// Bulk Transfers (Asynchronous Schedule)

static struct usb_bulk_pipe *ehci_hcd_bulk_open(struct usb_hcd *hcd,
                                                struct usb_device *dev,
                                                uint8_t endpoint,
                                                uint16_t max_packet,
                                                uint8_t max_burst) {
  (void)max_burst;
  if (!hcd || !dev || !max_packet)
    return NULL;
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  if (!hc || !hc->present)
    return NULL;

  struct ehci_bulk_pipe *pipe = NULL;
  for (int i = 0; i < EHCI_MAX_BULK_PIPES; i++) {
    if (!bulk_pipes[i].active) {
      pipe = &bulk_pipes[i];
      break;
    }
  }
  if (!pipe)
    return NULL;

  uint64_t page_phys = 0;
  void *page = dma_alloc_page(&page_phys);
  if (!page || page_phys >= 0x100000000ULL)
    return NULL;
  memset(page, 0, 4096);

  pipe->active = true;
  pipe->hc = hc;
  pipe->qh = (struct ehci_qh *)page;
  pipe->qh_phys = (uint32_t)page_phys;
  pipe->qtds = (struct ehci_qtd *)((uint8_t *)page + 128);
  pipe->qtds_phys = (uint32_t)page_phys + 128;
  pipe->toggle = 0;

  pipe->usb_pipe.dev = dev;
  pipe->usb_pipe.hcd_data = pipe;
  pipe->usb_pipe.endpoint = endpoint;
  pipe->usb_pipe.max_packet = max_packet;
  pipe->usb_pipe.active = true;
  return &pipe->usb_pipe;
}

static int ehci_hcd_bulk_transfer(struct usb_hcd *hcd,
                                  struct usb_bulk_pipe *usb_pipe, void *buf,
                                  uint64_t phys, uint32_t len,
                                  uint32_t *actual, uint32_t timeout_ms) {
  (void)buf;
  if (actual)
    *actual = 0;
  if (!hcd || !usb_pipe || !usb_pipe->active || !usb_pipe->dev)
    return USB_BULK_ERR;
  if (!usb_pipe->dev->connected)
    return USB_BULK_GONE;
  if (len > 0 && (!phys || phys >= 0x100000000ULL))
    return USB_BULK_ERR;

  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  struct ehci_bulk_pipe *pipe = (struct ehci_bulk_pipe *)usb_pipe->hcd_data;
  if (!hc || !hc->present || !pipe || !pipe->active)
    return USB_BULK_ERR;

  bool is_in = (usb_pipe->endpoint & 0x80U) != 0;
  uint8_t pid = is_in ? QTD_PID_IN : QTD_PID_OUT;
  uint16_t mps = usb_pipe->max_packet ? usb_pipe->max_packet : 512;

  /* Build chained qTDs: each qTD covers up to 16 KiB (safe across any page
   * alignment using buffer[0..4]). */
  uint32_t num_qtds = 0;
  uint32_t remaining = len;
  uint32_t cur_phys = (uint32_t)phys;
  uint32_t qtd_len[EHCI_BULK_MAX_QTDS];

  if (len == 0) {
    num_qtds = 1;
    qtd_len[0] = 0;
  } else {
    while (remaining > 0) {
      if (num_qtds >= EHCI_BULK_MAX_QTDS)
        return USB_BULK_ERR;
      uint32_t chunk = (remaining > 16384U) ? 16384U : remaining;
      qtd_len[num_qtds++] = chunk;
      remaining -= chunk;
    }
  }

  if (!ehci_async_lock(hc))
    return USB_BULK_ERR;

  memset(pipe->qtds, 0, num_qtds * sizeof(struct ehci_qtd));
  uint32_t toggle = pipe->toggle ? 1U : 0U;
  for (uint32_t i = 0; i < num_qtds; i++) {
    struct ehci_qtd *q = &pipe->qtds[i];
    uint32_t chunk = qtd_len[i];
    uint32_t next_phys = (i + 1 < num_qtds)
                             ? (pipe->qtds_phys + (i + 1) * sizeof(struct ehci_qtd))
                             : EHCI_PTR_TERMINATE;
    q->next = next_phys;
    q->alt_next = EHCI_PTR_TERMINATE;
    q->token = ((uint32_t)pid << 8) | (3U << 10) |
               ((i + 1 == num_qtds) ? (1U << 15) : 0U) |
               (chunk << 16) | (toggle << 31) | QTD_TOKEN_ACTIVE;
    if (chunk > 0) {
      q->buffer[0] = cur_phys;
      uint32_t page = (cur_phys & ~0xFFFU) + 0x1000U;
      for (int b = 1; b < 5; b++) {
        q->buffer[b] = page;
        page += 0x1000U;
      }
      cur_phys += chunk;
    }
    /* Advance expected toggle for subsequent qTDs in the chain. */
    uint32_t pkts = (chunk == 0) ? 1U : ((chunk + mps - 1U) / mps);
    if (pkts & 1U)
      toggle ^= 1U;
  }

  memset(pipe->qh, 0, sizeof(struct ehci_qh));
  ehci_fill_qh_ep(pipe->qh, usb_pipe->dev->address, usb_pipe->endpoint,
                  usb_pipe->dev->speed, mps, false, usb_pipe->dev->tt_hub,
                  usb_pipe->dev->tt_port, 0, 0);
  pipe->qh->overlay.next = pipe->qtds_phys;
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;

  asm volatile("mfence" ::: "memory");
  pipe->qh->link = hc->async_qh->link;
  hc->async_qh->link = pipe->qh_phys | EHCI_PTR_QH;
  asm volatile("mfence" ::: "memory");

  uint32_t eff_timeout = timeout_ms ? timeout_ms : 2000;
  uint64_t transfer_start = lapic_timer_get_ms();
  uint64_t deadline = transfer_start + eff_timeout;
  bool timed_out = false;
  bool halted = false;
  uint32_t err_token = 0;

  for (;;) {
    asm volatile("" ::: "memory");
    if (!usb_pipe->dev->connected) {
      break;
    }
    struct ehci_qtd *last = &pipe->qtds[num_qtds - 1];
    if (!(last->token & QTD_TOKEN_ACTIVE)) {
      break;
    }
    /* Check for early halt/short-packet stop on any earlier qTD */
    bool stopped = false;
    for (uint32_t i = 0; i < num_qtds; i++) {
      uint32_t tok = pipe->qtds[i].token;
      if (tok & QTD_TOKEN_ACTIVE)
        break;
      if (tok & (QTD_TOKEN_HALTED | QTD_TOKEN_BUFF_ERR | QTD_TOKEN_BABBLE |
                 QTD_TOKEN_XACT_ERR)) {
        halted = true;
        err_token = tok;
        stopped = true;
        break;
      }
      uint32_t rem = (tok >> 16) & 0x7FFFU;
      if (rem > 0) {
        /* Short packet: alt_next is TERMINATE so HC stopped here */
        stopped = true;
        break;
      }
    }
    if (stopped)
      break;

    if (lapic_timer_get_ms() >= deadline) {
      timed_out = true;
      break;
    }
    ehci_poll_pause(transfer_start);
  }

  hc->async_qh->link = pipe->qh->link;
  asm volatile("mfence" ::: "memory");
  ehci_async_doorbell(hc);

  uint32_t xferred = 0;
  for (uint32_t i = 0; i < num_qtds; i++) {
    uint32_t tok = pipe->qtds[i].token;
    if (tok & QTD_TOKEN_ACTIVE)
      break;
    uint32_t rem = (tok >> 16) & 0x7FFFU;
    if (rem <= qtd_len[i])
      xferred += (qtd_len[i] - rem);
    pipe->toggle = (uint8_t)((tok >> 31) & 1U);
    if (tok & (QTD_TOKEN_HALTED | QTD_TOKEN_BUFF_ERR | QTD_TOKEN_BABBLE |
               QTD_TOKEN_XACT_ERR)) {
      halted = true;
      err_token = tok;
      break;
    }
    if (rem > 0)
      break;
  }
  if (actual)
    *actual = xferred;

  ehci_async_unlock(hc);

  if (!usb_pipe->dev->connected)
    return USB_BULK_GONE;
  if (timed_out) {
    ehci_clear_tt_buffer(hc, usb_pipe->dev, usb_pipe->endpoint, false);
    return USB_BULK_TIMEOUT;
  }
  if (halted) {
    if ((err_token & QTD_TOKEN_HALTED) &&
        !(err_token & (QTD_TOKEN_XACT_ERR | QTD_TOKEN_BUFF_ERR |
                       QTD_TOKEN_BABBLE))) {
      return USB_BULK_STALL;
    }
    ehci_clear_tt_buffer(hc, usb_pipe->dev, usb_pipe->endpoint, false);
    return USB_BULK_ERR;
  }
  return USB_BULK_OK;
}

static int ehci_hcd_bulk_clear_halt(struct usb_hcd *hcd,
                                    struct usb_bulk_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe || !usb_pipe->active)
    return -1;
  struct ehci_bulk_pipe *pipe = (struct ehci_bulk_pipe *)usb_pipe->hcd_data;
  if (!pipe)
    return -1;
  pipe->toggle = 0;
  return 0;
}

static int ehci_hcd_hub_configure(struct usb_hcd *hcd, struct usb_device *hub,
                                  uint8_t nports, bool multi_tt,
                                  uint8_t tt_think_time) {
  (void)hcd;
  (void)hub;
  (void)nports;
  (void)multi_tt;
  (void)tt_think_time;
  /* EHCI has no controller-level hub slot context; TT hub/port are programmed
   * per child endpoint QH in ehci_fill_qh_ep(). */
  return 0;
}

static void ehci_hcd_bulk_close(struct usb_hcd *hcd,
                                struct usb_bulk_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe)
    return;
  struct ehci_bulk_pipe *pipe = (struct ehci_bulk_pipe *)usb_pipe->hcd_data;
  if (pipe)
    pipe->active = false;
  usb_pipe->active = false;
}

// IRQ Handler

static struct thread *port_worker_thread;

static void ehci_irq_handler(struct registers *regs) {
  (void)regs;
  for (int i = 0; i < ehci_count; i++) {
    struct ehci_controller *hc = &controllers[i];
    if (!hc->present)
      continue;

    uint32_t status = ehci_read_op(hc, EHCI_REG_USBSTS);
    uint32_t enabled = ehci_read_op(hc, EHCI_REG_USBINTR);
    uint32_t active = status & enabled;

    if (active == 0)
      continue;

    hc->interrupts++;
    // Acknowledge by writing back the active bits
    ehci_write_op(hc, EHCI_REG_USBSTS, active);

    if (active & EHCI_STS_USBINT) {
      // USB Interrupt — a transfer completed (IOC)
      // Poll HID devices to check their pipe status
      usb_kbd_poll();
      usb_mouse_poll();
      usb_video_poll();
    }

    /* Every transaction that fails raises this: thousands a second while a
     * stream runs to an unplugged device. The drivers see each error in its
     * transfer; here it is only counted, for /proc/usb. */
    if (active & EHCI_STS_ERROR)
      hc->error_interrupts++;

    if (active & EHCI_STS_HSE) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " EHCI: Host System Error!\n"));
    }

    if (active & EHCI_STS_PCD) {
      struct thread *worker =
          __atomic_load_n(&port_worker_thread, __ATOMIC_ACQUIRE);
      if (worker)
        sched_wakeup(worker);
    }
  }
}

// Initialization Entry

void ehci_init(void) {
  ehci_count = 0;
  int_pipe_count = 0;
  memset(int_pipes, 0, sizeof(int_pipes));
  memset(bulk_pipes, 0, sizeof(bulk_pipes));
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " Searching for EHCI controllers...\n"));

  for (uint32_t i = 0; i < pci_get_device_count(); i++) {
    struct pci_device *pdev = asc_pci_get_device(i);
    if (pdev->class_code == 0x0C && pdev->subclass == 0x03 &&
        pdev->prog_if == 0x20) {
      if (ehci_count >= EHCI_MAX_CONTROLLERS)
        break;

      struct ehci_controller *hc = &controllers[ehci_count++];
      hc->pci_bus = pdev->bus;
      hc->pci_slot = pdev->slot;
      hc->pci_func = pdev->func;
      hc->vendor_id = pdev->vendor_id;
      hc->device_id = pdev->device_id;
      hc->irq_line = pdev->irq_line;

      /* Power the function to D0 and enable memory decoding before reading
       * its MMIO.  A controller left in D3hot by firmware otherwise reads as
       * 0xFFFFFFFF and is skipped (same fix as xhci_probe). */
      uint16_t pci_status =
          pci_config_read16(hc->pci_bus, hc->pci_slot, hc->pci_func, 0x06);
      if (pci_status & (1U << 4)) {
        uint8_t cap =
            pci_config_read8(hc->pci_bus, hc->pci_slot, hc->pci_func, 0x34) &
            0xFC;
        for (int guard = 0; cap && guard < 48; guard++) {
          uint8_t id =
              pci_config_read8(hc->pci_bus, hc->pci_slot, hc->pci_func, cap);
          uint8_t next =
              pci_config_read8(hc->pci_bus, hc->pci_slot, hc->pci_func,
                               (uint16_t)cap + 1) &
              0xFC;
          if (id == 0x01) {
            uint16_t pmcsr = pci_config_read16(
                hc->pci_bus, hc->pci_slot, hc->pci_func, (uint16_t)cap + 4);
            pci_config_write16(hc->pci_bus, hc->pci_slot, hc->pci_func,
                               (uint16_t)cap + 4, pmcsr & ~0x3U);
            for (int i = 0; i < 10000; i++)
              io_wait();
            break;
          }
          if (next == cap)
            break;
          cap = next;
        }
      }
      uint32_t pci_cmd =
          pci_config_read32(hc->pci_bus, hc->pci_slot, hc->pci_func, 0x04);
      pci_config_write32(hc->pci_bus, hc->pci_slot, hc->pci_func, 0x04,
                         pci_cmd | 0x06);
      kprintf("[EHCI] probing %02x:%02x.%u vendor=0x%04X device=0x%04X\n",
            hc->pci_bus, hc->pci_slot, hc->pci_func, hc->vendor_id,
            hc->device_id);

      uintptr_t phys_base = pdev->bar[0] & 0xFFFFFFF0ULL;
      if ((pdev->bar[0] & 0x06U) == 0x04U) {
        phys_base |= ((uint64_t)pdev->bar[1] << 32);
      }
      uintptr_t virt_base = phys_base + pmm_get_hhdm_offset();

      /* The kernel HHDM already covers physical MMIO addresses. Reinstalling
       * these mappings is both redundant and unsafe during SMP early boot: it
       * turns a simple probe into a synchronous global TLB shootdown before
       * the APs are doing useful work. */

      hc->cap_base = virt_base;
      uint8_t cap_len = ehci_read_cap8(hc, EHCI_CAP_CAPLENGTH);
      hc->op_base = hc->cap_base + cap_len;

      uint32_t hcsparams = ehci_read_cap32(hc, EHCI_CAP_HCSPARAMS);
      hc->num_ports = hcsparams & 0x0F;

      ehci_bios_handover(hc);

      kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Resetting controller...\n"));
      ehci_controller_reset(hc);
      ehci_write_op(hc, EHCI_REG_USBSTS, 0x3F);

      // Clear segment register before programming ASYNCLISTADDR/PERIODICLISTBASE
      ehci_write_op(hc, EHCI_REG_CTRLDSSEGMENT, 0);

      kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Initializing schedules...\n"));
      ehci_init_schedule(hc);

      // Register IRQ handler for EHCI interrupts
      hc->irq_registered =
          irq_install_handler(hc->irq_line, ehci_irq_handler, 0x000F);
      if (hc->irq_registered) {
        // Enable USB Interrupt, Error, Port Change, and Host System Error
        ehci_write_op(hc, EHCI_REG_USBINTR,
                      EHCI_INTR_USBINT | EHCI_INTR_ERROR | EHCI_INTR_PCD |
                          EHCI_INTR_HSE);
      }

      uint32_t cmd = ehci_read_op(hc, EHCI_REG_USBCMD);
      cmd |= EHCI_CMD_RS | EHCI_CMD_ASE;
      ehci_write_op(hc, EHCI_REG_USBCMD, cmd);

      // Wait for controller to start running
      uint64_t run_deadline = lapic_timer_get_ms() + 100;
      while (lapic_timer_get_ms() < run_deadline) {
        if (!(ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_HALTED))
          break;
        hal_cpu_relax();
      }

      // Route all ports to EHCI first, then hand low-speed to companion UHCI
      // This MUST happen before UHCI probes ports
      ehci_write_op(hc, EHCI_REG_CONFIGFLAG, 1);

      // If Port Power Control (PPC) is set in HCSPARAMS, power on all root ports
      if (hcsparams & EHCI_HCS_PPC) {
        for (uint8_t p = 0; p < hc->num_ports; p++) {
          uint32_t reg = EHCI_REG_PORTSC + (p * 4);
          uint32_t portsc = ehci_read_op(hc, reg);
          if (!(portsc & EHCI_PORT_POWER)) {
            ehci_write_op(hc, reg, portsc | EHCI_PORT_POWER);
          }
        }
      }

      // Wait 200ms for ports to detect connections after CONFIGFLAG/PP is set.
      // The USB 2.0 spec requires time for port routing and device detection.
      // Without this delay, port enumeration may find no connected devices.
      ehci_delay_ms(200);

      hc->async_busy = 0;
      spinlock_init(&hc->periodic_lock);
      hc->hcd.priv = hc;
      hc->hcd.name = "ehci";
      hc->hcd.control_transfer = ehci_hcd_control_transfer;
      hc->hcd.control_device = ehci_hcd_control_device;
      hc->hcd.address_device = NULL;
      hc->hcd.device_removed = NULL;
      hc->hcd.interrupt_open = ehci_hcd_interrupt_open;
      hc->hcd.interrupt_completed = ehci_hcd_interrupt_completed;
      hc->hcd.interrupt_resubmit = ehci_hcd_interrupt_resubmit;
      hc->hcd.interrupt_cancel = ehci_hcd_interrupt_cancel;
      hc->hcd.isoch_open = ehci_hcd_isoch_open;
      hc->hcd.isoch_open_in = ehci_hcd_isoch_open_in;
      hc->hcd.isoch_submit = ehci_hcd_isoch_submit;
      hc->hcd.isoch_poll = ehci_hcd_isoch_poll;
      hc->hcd.isoch_cancel = ehci_hcd_isoch_cancel;
      hc->hcd.hub_configure = ehci_hcd_hub_configure;
      hc->hcd.bulk_open = ehci_hcd_bulk_open;
      hc->hcd.bulk_transfer = ehci_hcd_bulk_transfer;
      hc->hcd.bulk_clear_halt = ehci_hcd_bulk_clear_halt;
      hc->hcd.bulk_close = ehci_hcd_bulk_close;

      hc->present = true;
    }
  }

  for (int i = 0; i < ehci_count; i++) {
    ehci_enumerate_ports(&controllers[i]);
  }
}

void ehci_hand_to_companion(void) {
  // Hand low-speed/full-speed ports to companion UHCI/OHCI controllers.
  // Ports with ENABLED devices must stay under EHCI ownership.
  // Ports with NO device connected should also stay under EHCI ownership
  // (so hot-plug detection still works through EHCI).
  // Only hand over ports that have a CONNECTED device but failed to ENABLE
  // (indicating a FS/LS device that EHCI can't handle natively).
  for (int i = 0; i < ehci_count; i++) {
    struct ehci_controller *hc = &controllers[i];
    for (uint8_t p = 0; p < hc->num_ports; p++) {
      uint32_t portsc = ehci_read_op(hc, EHCI_REG_PORTSC + (p * 4));

      // Skip ports that are already enabled (device is working under EHCI)
      if (portsc & EHCI_PORT_ENABLE)
        continue;

      // Skip ports with no device connected — keep them under EHCI
      if (!(portsc & EHCI_PORT_CONNECT))
        continue;

      // Skip ports already owned by companion
      if (portsc & EHCI_PORT_OWNER)
        continue;

      // This port has a connected device that didn't enable under EHCI
      // (FS/LS device). Hand it to the companion controller.
       kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Handing port "));
      kprintf("%llu", (unsigned long long)(p));
      kprintf("%s", (" to companion controller\n"));
      portsc |= EHCI_PORT_OWNER;
      ehci_write_op(hc, EHCI_REG_PORTSC + (p * 4), portsc);
    }
  }
}

// After resetting ports, enumerate high-speed devices through the USB core
// which will trigger HID driver probe (keyboard/mouse).

static void ehci_enumerate_ports(struct ehci_controller *hc) {
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Scanning "));
  kprintf("%llu", (unsigned long long)(hc->num_ports));
  kprintf("%s", (" ports...\n"));

  for (uint8_t p = 0; p < hc->num_ports; p++) {
    uint32_t portsc = ehci_read_op(hc, EHCI_REG_PORTSC + (p * 4));

    /* Empty root ports are the normal case.  Avoid six misleading failure
     * lines (and slow serial output) on every boot. */
    if (!(portsc & EHCI_PORT_CONNECT))
      continue;

    kprintf("%s", ("       Port "));
    kprintf("%llu", (unsigned long long)(p));
    kprintf("%s", (" connected (PORTSC="));
    kprintf("0x%08X", (unsigned)(portsc));
    kprintf("%s", ("); resetting...\n"));
    ehci_reset_port(hc, p);

    // After reset, if it's still EHCI-enabled, enumerate it
    portsc = ehci_read_op(hc, EHCI_REG_PORTSC + (p * 4));
    if (portsc & EHCI_PORT_ENABLE) {
      // Device is enabled — enumerate through USB core
      // This will call usb_device_discovered → usb_enumerate_device →
      // usb_kbd_probe / usb_mouse_probe
      usb_device_discovered(&hc->hcd, p, USB_SPEED_HIGH);
    } else {
      kprintf("%s", ("       Port "));
      kprintf("%llu", (unsigned long long)(p));
      kprintf("%s", (": Not enabled after reset (PORTSC="));
      kprintf("0x%08X", (unsigned)(portsc));
      kprintf("%s", (")\n"));
    }
  }
}

// Hotplug on root ports

#define EHCI_PORT_CHANGES (EHCI_PORT_EN_CHANGE | (1U << 3) | (1U << 5))
#define EHCI_PORT_POLL_MS 1000U /* INTx never fires on some laptops */
#define EHCI_PORT_DEBOUNCE_MS 100U
#define EHCI_PORT_WORKER_STACK (64U * 1024U)

static void ehci_service_port(struct ehci_controller *hc, uint8_t port) {
  uint32_t reg = EHCI_REG_PORTSC + (port * 4);
  uint32_t portsc = ehci_read_op(hc, reg);
  if (!(portsc & EHCI_PORT_EN_CHANGE) || (portsc & EHCI_PORT_OWNER))
    return;
  /* The change bits are write-one-to-clear: acknowledge only this one. */
  ehci_write_op(hc, reg,
                (portsc & ~EHCI_PORT_CHANGES) | EHCI_PORT_EN_CHANGE);
  /* Whatever was here is gone, even if something is connected again. */
  usb_device_removed(&hc->hcd, port);
  ehci_delay_ms(EHCI_PORT_DEBOUNCE_MS);
  portsc = ehci_read_op(hc, reg);
  /* Changed again: the next pass starts over. */
  if (!(portsc & EHCI_PORT_CONNECT) || (portsc & EHCI_PORT_EN_CHANGE))
    return;
  ehci_reset_port(hc, port);
  if (ehci_read_op(hc, reg) & EHCI_PORT_ENABLE)
    usb_device_discovered(&hc->hcd, port, USB_SPEED_HIGH);
}

static void ehci_port_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    for (int i = 0; i < ehci_count; i++) {
      struct ehci_controller *hc = &controllers[i];
      /* Also skips a controller that lost its state in S3. */
      if (!hc->present || (ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_HALTED))
        continue;
      for (uint8_t p = 0; p < hc->num_ports; p++)
        ehci_service_port(hc, p);
    }
    sched_prepare_sleep(self, lapic_timer_get_ticks() + EHCI_PORT_POLL_MS);
    sched_yield();
    self->wakeup_ticks = 0;
  }
}

void ehci_start_port_worker(void) {
  if (port_worker_thread || !ehci_count)
    return;
  struct thread *worker = sched_create_kernel_thread_sized(
      ehci_port_worker, NULL, false, EHCI_PORT_WORKER_STACK);
  if (!worker) {
    kprintf("%s", "[EHCI] no port worker thread; USB hotplug disabled\n");
    return;
  }
  strcpy(worker->comm, "ehci-ports");
  __atomic_store_n(&port_worker_thread, worker, __ATOMIC_RELEASE);
  sched_enqueue_thread(worker, cpu_get_current());
}

// Public API

int ehci_get_controller_count(void) { return ehci_count; }

struct ehci_controller *ehci_get_controller(int index) {
  if (index < 0 || index >= ehci_count)
    return NULL;
  return &controllers[index];
}

// Diagnostics (/proc/usb)
void ehci_diag(struct usb_diag *d) {
  usb_diag_printf(d, "EHCI controllers: %d\n", ehci_count);
  for (int i = 0; i < ehci_count; i++) {
    struct ehci_controller *hc = &controllers[i];
    usb_diag_printf(d,
                    "  ehci%d: %02x:%02x.%u ports=%u present=%u "
                    "interrupts=%llu errors=%llu\n",
                    i, hc->pci_bus, hc->pci_slot, hc->pci_func, hc->num_ports,
                    hc->present ? 1 : 0, (unsigned long long)hc->interrupts,
                    (unsigned long long)hc->error_interrupts);
    uint8_t limit = hc->num_ports < 16 ? hc->num_ports : 16;
    for (uint8_t p = 0; p < limit; p++) {
      uint32_t portsc = ehci_read_op(hc, EHCI_REG_PORTSC + (p * 4));
      usb_diag_printf(d,
                      "    port %u: PORTSC=0x%08X connect=%u enable=%u "
                      "owner=%u\n",
                      p + 1, portsc, (portsc & EHCI_PORT_CONNECT) ? 1 : 0,
                      (portsc & EHCI_PORT_ENABLE) ? 1 : 0,
                      (portsc & EHCI_PORT_OWNER) ? 1 : 0);
    }
  }
}
