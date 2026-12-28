#include "xhci_internal.h"
/* Enumeration runs the whole class-driver probe chain, which is deep for the
 * default 16 KiB kernel stack. */
#define XHCI_PORT_WORKER_STACK (64 * 1024)
static int matched_count;

static struct device_id xhci_device_ids[] = {{
    .type = ID_PCI,
    .pci = {.class = 0x0C,
            .subclass = 0x03,
            .prog_if = 0x30,
            .match_class = true},
}};

static struct driver xhci_device_driver = {
    .name = "xhci",
    .ids = xhci_device_ids,
    .id_count = sizeof(xhci_device_ids) / sizeof(xhci_device_ids[0]),
    .probe = xhci_pm_probe,
    .suspend = xhci_pm_suspend,
    .resume = xhci_pm_resume,
    .kind = DRIVER_KERNEL,
};

static void xhci_start_port_worker(void) {
  if (xhci_port_worker_started || !controller_count)
    return;
  wait_queue_init(&xhci_port_wait);
  struct thread *worker = sched_create_kernel_thread_sized(
      xhci_port_worker, NULL, false, XHCI_PORT_WORKER_STACK);
  if (!worker) {
    kprintf("%s", ("[XHCI] no port worker thread; USB hotplug disabled\n"));
    return;
  }
  strcpy(worker->comm, "xhci-ports");
  __atomic_store_n(&xhci_port_worker_started, true, __ATOMIC_RELEASE);
  sched_enqueue_thread(worker, cpu_get_current());
}

void xhci_init(void) {
  controller_count = 0;
  matched_count = 0;
  last_probe_failure = "no xHCI PCI function";
  last_dma_object = "none";
  last_ac64 = false;
  last_dma_layer = "none";
  last_dma_flags = 0;
  last_dma_phys = 0;
  uint32_t count = pci_get_device_count();
  for (uint32_t i = 0; i < count; i++) {
    struct pci_device *pci = asc_pci_get_device(i);
    if (pci && pci->class_code == 0x0C && pci->subclass == 0x03 &&
        pci->prog_if == 0x30) {
      matched_count++;
      xhci_probe(pci);
    }
  }
  dm_register_driver(&xhci_device_driver);
  if (!controller_count)
    kprintf("%s", ("[XHCI] No operational xHCI controller found\n"));
  xhci_start_port_worker();
}

/* Some Panther Point firmware reboots or wakes right after power-off when the
 * ports are still routed to xHCI. */
void xhci_shutdown(void) {
  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = xhci_controllers[i];
    if (!hc->running)
      continue;
    __atomic_store_n(&hc->suspending, true, __ATOMIC_RELEASE);
    (void)xhci_intel_route_ports(hc->pci, false);
    uint32_t cmd = mmio_read32(hc->op, XHCI_USBCMD);
    mmio_write32(hc->op, XHCI_USBCMD, cmd & ~(XHCI_CMD_RUN | XHCI_CMD_INTE));
    (void)xhci_wait32(hc->op, XHCI_USBSTS, XHCI_STS_HALTED, XHCI_STS_HALTED);
    hc->running = false;
  }
}

int xhci_get_matched_count(void) { return matched_count; }

const char *xhci_get_last_probe_failure(void) { return last_probe_failure; }

const char *xhci_get_last_dma_object(void) { return last_dma_object; }

bool xhci_get_last_ac64(void) { return last_ac64; }

const char *xhci_get_last_dma_layer(void) { return last_dma_layer; }

uint32_t xhci_get_last_dma_flags(void) { return last_dma_flags; }

uint64_t xhci_get_last_dma_phys(void) { return last_dma_phys; }

int xhci_get_controller_count(void) { return controller_count; }

struct xhci_controller *xhci_get_controller(int index) {
  if (index < 0 || index >= controller_count)
    return NULL;
  return xhci_controllers[index];
}

bool xhci_phase2_stress(uint32_t reset_cycles, uint32_t command_count) {
  if (!controller_count)
    return false;
  for (int c = 0; c < controller_count; c++) {
    struct xhci_controller *hc = xhci_controllers[c];
    for (uint32_t i = 0; i < command_count; i++)
      if (!xhci_noop_command(hc))
        return false;
    for (uint32_t i = 0; i < reset_cycles; i++) {
      if (hc->msix_enabled)
        pci_msix_mask(&hc->msix, 0, true);
      if (!xhci_halt_reset(hc))
        return false;
      memset(hc->command_ring, 0, 4096);
      memset(hc->event_ring, 0, 4096);
      hc->command_enqueue = 0;
      hc->event_dequeue = 0;
      hc->command_cycle = 1;
      hc->event_cycle = 1;
      hc->last_command_trb = 0;
      hc->command_ring[XHCI_RING_TRBS - 1].parameter = hc->command_ring_phys;
      hc->command_ring[XHCI_RING_TRBS - 1].control =
          XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);
      if (!xhci_start(hc))
        return false;
      if (hc->msix_enabled)
        pci_msix_mask(&hc->msix, 0, false);
      if (!xhci_noop_command(hc))
        return false;
    }
  }
  return true;
}

// Diagnostics (/proc/usb)

void xhci_diag(struct usb_diag *d) {
  usb_diag_printf(d, "xHCI driver build: %s %s\n", __DATE__, __TIME__);
  usb_diag_printf(d, "xHCI controllers: %d\n", controller_count);
  for (int c = 0; c < controller_count; c++) {
    struct xhci_controller *hc = xhci_controllers[c];
    usb_diag_printf(d,
                    "  xhci%d: running=%u ports=%u slots=%u irq=%u msix=%u "
                    "msi=%u events=%llu timeouts=%llu cmd=%llu/%llu\n",
                    c, hc->running ? 1 : 0, hc->max_ports, hc->max_slots,
                    hc->irq_vector, hc->msix_enabled ? 1 : 0,
                    hc->msi_enabled ? 1 : 0,
                    (unsigned long long)hc->events_seen,
                    (unsigned long long)hc->timeouts,
                    (unsigned long long)hc->commands_submitted,
                    (unsigned long long)hc->commands_completed);
    usb_diag_printf(d, "    last_stage=\"%s\" last_cmd=%u cc=%u slot=%u\n",
                    hc->debug_stage ? hc->debug_stage : "?",
                    hc->debug_last_command_type, hc->last_completion_code,
                    hc->last_command_slot);
    usb_diag_printf(d,
                    "    xfer_events=%llu orphan_events=%llu irqs=%llu "
                    "last_evt_status=0x%08X last_evt_control=0x%08X "
                    "last_evt_trb=0x%llX\n",
                    (unsigned long long)hc->transfer_events,
                    (unsigned long long)hc->orphan_transfer_events,
                    (unsigned long long)hc->irq_count,
                    hc->last_transfer_event_status,
                    hc->last_transfer_event_control,
                    (unsigned long long)hc->last_transfer_event_parameter);
    /* Live interrupt path, read from the device: where an MSI-X that never
     * arrives stops. EINT/IP set with no irqs = raised but not delivered
     * (check the table entry and pending bit); EHB stuck at 1 = the device
     * believes the previous interrupt is still being handled. */
    {
      uint32_t usbcmd = mmio_read32(hc->op, XHCI_USBCMD);
      uint32_t usbsts = mmio_read32(hc->op, XHCI_USBSTS);
      uint32_t iman = mmio_read32(hc->runtime + 0x20, 0x00);
      uint32_t imod = mmio_read32(hc->runtime + 0x20, 0x04);
      uint32_t erdp = mmio_read32(hc->runtime + 0x20, 0x18);
      usb_diag_printf(d,
                      "    irq: vector=%u usbcmd=0x%08X(INTE=%u) usbsts=0x%08X(EINT=%u) "
                      "iman=0x%08X(IP=%u IE=%u) imod=0x%08X erdp_lo=0x%08X(EHB=%u)\n",
                      hc->irq_vector, usbcmd, (usbcmd >> 2) & 1U, usbsts,
                      (usbsts >> 3) & 1U, iman, iman & 1U, (iman >> 1) & 1U, imod, erdp,
                      (erdp >> 3) & 1U);
      if (hc->msix.initialized && hc->pci) {
        struct pci_device *p = hc->pci;
        uint16_t cap = hc->msix.capability;
        uint16_t ctrl = pci_config_read16(p->bus, p->slot, p->func, cap + 2);
        uint32_t pba_info = pci_config_read32(p->bus, p->slot, p->func, cap + 8);
        uint16_t pcicmd = pci_config_read16(p->bus, p->slot, p->func, 0x04);
        volatile uint32_t *e = hc->msix.table;
        uint64_t pba_phys = pci_bar_phys(p, (uint8_t)(pba_info & 7U)) + (pba_info & ~7U);
        uint64_t table_virt = (uint64_t)(uintptr_t)e;
        uint64_t table_phys = vmm_virt_to_phys(vmm_get_active_pml4(), table_virt);
        uint32_t pba = 0;
        if (vmm_virt_to_phys(vmm_get_active_pml4(), pba_phys + pmm_get_hhdm_offset()))
          pba = *(volatile uint32_t *)(uintptr_t)(pba_phys + pmm_get_hhdm_offset());
        usb_diag_printf(d,
                        "    msix: ctrl=0x%04X(EN=%u FMASK=%u size=%u) pcicmd=0x%04X(BME=%u "
                        "INTxDIS=%u) entry0 addr=0x%08X:%08X data=0x%08X vctl=0x%08X(mask=%u) "
                        "pba0=0x%08X table_virt=0x%llX->phys=0x%llX\n",
                        ctrl, (ctrl >> 15) & 1U, (ctrl >> 14) & 1U, (ctrl & 0x7FFU) + 1U,
                        pcicmd, (pcicmd >> 2) & 1U, (pcicmd >> 10) & 1U, e[1], e[0], e[2],
                        e[3], e[3] & 1U, pba, (unsigned long long)table_virt,
                        (unsigned long long)table_phys);
        /* Does vector delivery reach a CPU, is our handler still installed,
         * and could the table writes be sitting in a cacheable mapping?
         * (PAT-normalized cache bits; the register page is the UC baseline.) */
        uint64_t deliveries = 0;
        for (uint32_t c = 0; c < MAX_CPUS; c++)
          deliveries += isr_get_vector_count(c, hc->irq_vector);
        usb_diag_printf(d,
                        "    vector%u: deliveries=%llu handler_is_xhci=%u "
                        "table_cache=0x%llX regs_cache=0x%llX\n",
                        hc->irq_vector, (unsigned long long)deliveries,
                        interrupt_vector_handler(hc->irq_vector) == xhci_irq ? 1U : 0U,
                        (unsigned long long)vmm_debug_cache_flags(vmm_get_active_pml4(),
                                                                  table_virt),
                        (unsigned long long)vmm_debug_cache_flags(
                            vmm_get_active_pml4(), (uint64_t)(uintptr_t)hc->cap));
      }
    }
    if (xhci_intel_has_mux(hc->pci)) {
      struct pci_device *p = hc->pci;
      usb_diag_printf(
          d,
          "    intel mux: usb2=0x%X (movable 0x%X) superspeed=0x%X "
          "(movable 0x%X)\n",
          pci_config_read32(p->bus, p->slot, p->func, XHCI_INTEL_XUSB2PR),
          pci_config_read32(p->bus, p->slot, p->func, XHCI_INTEL_XUSB2PRM),
          pci_config_read32(p->bus, p->slot, p->func, XHCI_INTEL_USB3_PSSEN),
          pci_config_read32(p->bus, p->slot, p->func, XHCI_INTEL_USB3PRM));
    }
    for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
      struct xhci_isoch_state *s = &hc->isoch_streams[i];
      if (!s->stream.active && !s->submitted)
        continue;
      usb_diag_printf(d,
                      "    isoch%u: active=%u dci=%u maxpkt=%u submitted=%u "
                      "completed=%u errors=%u ring_empty=%u "
                      "quarantined=%u\n",
                      i, s->stream.active ? 1 : 0, s->endpoint_id,
                      s->max_packet, s->submitted, s->completed, s->errors,
                      s->ring_empty, s->quarantined ? 1 : 0);
    }
    uint8_t limit = hc->max_ports < 16 ? hc->max_ports : 16;
    for (uint8_t port = 0; port < limit; port++) {
      uint32_t ps = mmio_read32(hc->op, XHCI_PORTSC + port * 0x10U);
      usb_diag_printf(d,
                      "    port %u: PORTSC=0x%08X CCS=%u PED=%u speed=%u "
                      "reset_result=%u\n",
                      port + 1, ps, (ps & XHCI_PORT_CCS) ? 1 : 0,
                      (ps & XHCI_PORT_PED) ? 1 : 0, XHCI_PORT_SPEED(ps),
                      hc->debug_port_result[port]);
    }
    for (uint32_t i = 0; i < XHCI_MAX_INTERRUPT_PIPES; i++) {
      struct xhci_interrupt_state *s = &hc->interrupt_pipes[i];
      if (!s->pipe.active && !s->completions && !s->pipe_errors &&
          !s->submitted)
        continue;
      /* Endpoint State from the output device context: 0=Disabled,
       * 1=Running, 2=Halted, 3=Stopped, 4=Error.  Running + zero
       * completions means the device is NAKing (nothing to send), which is
       * how a dead/unpaired wireless mouse looks from the host side. */
      uint32_t ep_state = 0xFF;
      struct xhci_slot *slot = s->pipe.dev ? s->pipe.dev->hcd_data : NULL;
      if (slot && slot->enabled) {
        uint32_t *out_ep = xhci_context(slot->output_context, s->endpoint_id,
                                        hc->context_64);
        ep_state = out_ep[0] & 7U;
      }
      usb_diag_printf(d,
                      "    int ep=0x%02X dci=%u dev=%u active=%u ep_state=%u "
                      "completions=%llu errors=%u last_cc=%u last_len=%u\n",
                      s->pipe.endpoint, s->endpoint_id,
                      s->pipe.dev ? s->pipe.dev->address : 0,
                      s->pipe.active ? 1 : 0, ep_state,
                      (unsigned long long)s->completions, s->pipe_errors,
                      s->completion_code, s->pipe.actual_length);
      usb_diag_printf(d,
                      "      submitted=%u doorbells=%u ok=%u short=%u "
                      "errors=%u resubmits=%u logged=%u orphan=%u "
                      "last_residual=%u last_len=%u last_evt_status=0x%08X "
                      "last_evt_control=0x%08X\n",
                      s->submitted, s->doorbell_rings, s->completions_ok,
                      s->completions_short, s->errors, s->resubmits,
                      s->logged_events, s->orphan_events, s->last_residual,
                      s->last_length, s->last_event_status,
                      s->last_event_control);
    }
  }
}

void xhci_interrupt_pipe_diag(struct usb_diag *d,
                              struct usb_interrupt_pipe *pipe) {
  if (!d || !pipe || !pipe->dev || !pipe->dev->hcd)
    return;
  const char *name = pipe->dev->hcd->name;
  if (!name || strcmp(name, "xhci") != 0 || !pipe->hcd_data) {
    usb_diag_printf(d, "    (non-xHCI pipe transport=%s)\n",
                    name ? name : "?");
    return;
  }
  struct xhci_interrupt_state *s = pipe->hcd_data;
  struct xhci_controller *hc = pipe->dev->hcd->priv;
  uint32_t ep_state = 0xFF;
  struct xhci_slot *slot = pipe->dev->hcd_data;
  if (hc && slot && slot->enabled) {
    uint32_t *out_ep =
        xhci_context(slot->output_context, s->endpoint_id, hc->context_64);
    ep_state = out_ep[0] & 7U;
  }
  usb_diag_printf(d,
                  "    xhci pipe ep=0x%02X dci=%u slot=%u active=%u "
                  "ep_state=%u\n",
                  pipe->endpoint, s->endpoint_id, slot ? slot->id : 0,
                  pipe->active ? 1 : 0, ep_state);
  usb_diag_printf(d,
                  "      submitted=%u doorbells=%u resubmits=%u ok=%u "
                  "short=%u errors=%u completions=%llu\n",
                  s->submitted, s->doorbell_rings, s->resubmits,
                  s->completions_ok, s->completions_short, s->errors,
                  (unsigned long long)s->completions);
  usb_diag_printf(d,
                  "      last_cc=%u last_len=%u last_residual=%u "
                  "last_evt_status=0x%08X last_evt_control=0x%08X "
                  "expected_trb=0x%llX enqueue=%u cycle=%u\n",
                  s->completion_code, s->last_length, s->last_residual,
                  s->last_event_status, s->last_event_control,
                  (unsigned long long)s->expected_trb, s->enqueue, s->cycle);
}

bool xhci_interrupt_pipe_healthy(const struct usb_interrupt_pipe *pipe) {
  if (!pipe || !pipe->active || !pipe->dev || !pipe->dev->hcd ||
      !pipe->dev->hcd->name || strcmp(pipe->dev->hcd->name, "xhci") != 0 ||
      !pipe->hcd_data)
    return false;
  const struct xhci_interrupt_state *s = pipe->hcd_data;
  const struct xhci_controller *hc = pipe->dev->hcd->priv;
  const struct xhci_slot *slot = pipe->dev->hcd_data;
  if (!hc)
    return false;
  if (hc->suspending || hc->suspended || hc->recovering)
    return true;
  if (!hc->running || !slot || !slot->enabled || !slot->output_context ||
      s->endpoint_id < 2 || s->endpoint_id >= 32)
    return false;
  if (s->submitted == 0 || s->errors != 0)
    return false;
  const uint32_t *out_ep =
      xhci_context(slot->output_context, s->endpoint_id, hc->context_64);
  return (out_ep[0] & 0x7U) == 1U;
}
