#include "xhci_internal.h"
#define XHCI_CRCR 0x18
#define XHCI_DCBAAP 0x30
#define XHCI_CONFIG 0x38
#define XHCI_CMD_RESET (1U << 1)
#define XHCI_STS_CNR (1U << 11)
#define XHCI_WAIT_LOOPS 5000000U

static bool xhci_wait_trylock(uint8_t *busy);

/* Heap-allocated on probe (~51 KiB each); slots are reused across
 * xhci_init() re-runs so pointers handed out earlier stay valid. */
struct xhci_controller *xhci_controllers[XHCI_MAX_CONTROLLERS];
int controller_count;
const char *last_probe_failure = "none";
const char *last_dma_object = "none";
bool last_ac64;
const char *last_dma_layer = "none";
uint32_t last_dma_flags;
uint64_t last_dma_phys;

int xhci_pm_probe(struct device *dev) {
  if (!dev)
    return -1;
  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = xhci_controllers[i];
    if (hc->pci && hc->pci->kernel_device == dev) {
      dev->driver_data = hc;
      return 0;
    }
  }
  return -1;
}

/* Put the function in D0 and enable memory decoding before touching its MMIO.
 * Firmware commonly leaves a secondary xHCI controller in D3hot with memory
 * space disabled; the capability reads then return 0xFFFFFFFF and the whole
 * controller (and every port behind it, e.g. a mouse) is silently skipped. */
bool xhci_pci_prepare(struct pci_device *pci) {
  uint16_t status = pci_config_read16(pci->bus, pci->slot, pci->func, 0x06);
  if (status & (1U << 4)) { /* capability list present */
    uint8_t cap = pci_config_read8(pci->bus, pci->slot, pci->func, 0x34) & 0xFC;
    for (int guard = 0; cap && guard < 48; guard++) {
      uint8_t id = pci_config_read8(pci->bus, pci->slot, pci->func, cap);
      uint8_t next =
          pci_config_read8(pci->bus, pci->slot, pci->func, (uint16_t)cap + 1) &
          0xFC;
      if (id == 0x01) { /* Power Management */
        uint16_t pmcsr =
            pci_config_read16(pci->bus, pci->slot, pci->func,
                              (uint16_t)cap + 4);
        pci_config_write16(pci->bus, pci->slot, pci->func,
                           (uint16_t)cap + 4, pmcsr & ~0x3U); /* D0 */
        for (int i = 0; i < 10000; i++)
          io_wait();
        break;
      }
      if (next == cap)
        break;
      cap = next;
    }
  }
  if (!pci_restore_bars(pci))
    return false;
  uint16_t command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     command | 0x0006U | (1U << 10));
  return true;
}

bool xhci_wait32(volatile void *base, uint32_t offset, uint32_t mask,
                        uint32_t expected) {
  /* Controller Not Ready may take up to 1s to clear during reset. */
  uint64_t deadline = lapic_timer_get_ms() + (2 * XHCI_WAIT_MS);
  while (lapic_timer_get_ms() < deadline) {
    if ((mmio_read32(base, offset) & mask) == expected)
      return true;
    io_wait();
  }
  return false;
}

/* USB timing requirements are wall-clock requirements. A loop count based on
   io_wait() is much shorter on physical machines than it is under emulation. */
void xhci_delay_ms(uint32_t ms) {
  uint64_t deadline = lapic_timer_get_ms() + ms;
  struct thread *self = sched_get_current();
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  if (ms && self && !self->is_idle && (flags & SPINLOCK_RFLAGS_IF)) {
    while (lapic_timer_get_ms() < deadline) {
      hal_irq_state_t iflags = hal_irq_save();
      uint64_t now = lapic_timer_get_ms();
      if (now >= deadline) {
        hal_irq_restore(iflags);
        break;
      }
      uint64_t rem = deadline - now;
      self->wakeup_ticks = lapic_timer_get_ticks() + rem;
      self->state = THREAD_SLEEPING;
      lapic_timer_rearm_if_earlier(deadline);
      hal_irq_restore(iflags);
      sched_yield();
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
    }
    return;
  }
  while (lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
}

void xhci_wait_event_or_relax(struct xhci_controller *hc,
                                     uint64_t seen_seq) {
  struct thread *self = sched_get_current();
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  if (!hc || !hc->probed || hc->irq_vector == 0xFF || !self ||
      self->is_idle || !(flags & SPINLOCK_RFLAGS_IF)) {
    hal_cpu_relax();
    return;
  }
  wait_queue_entry_t wqe = {.thread = self};
  hal_irq_state_t iflags = hal_irq_save();
  self->wakeup_ticks = lapic_timer_get_ticks() + 10;
  self->state = THREAD_BLOCKED;
  wait_queue_add_tail(&hc->event_wq, &wqe);
  if (__atomic_load_n(&hc->events_seen, __ATOMIC_ACQUIRE) != seen_seq) {
    self->state = THREAD_RUNNING;
    self->wakeup_ticks = 0;
    hal_irq_restore(iflags);
    wait_queue_remove(&hc->event_wq, &wqe);
    return;
  }
  hal_irq_restore(iflags);
  sched_yield();
  self->wakeup_ticks = 0;
  self->state = THREAD_RUNNING;
  wait_queue_remove(&hc->event_wq, &wqe);
}

void xhci_legacy_handoff(struct xhci_controller *hc,
                                uint32_t hccparams1) {
  uint32_t offset = ((hccparams1 >> 16) & 0xFFFFU) * 4U;
  for (uint32_t guard = 0; offset && guard < 64; guard++) {
    uint32_t cap = mmio_read32(hc->cap, offset);
    uint8_t id = cap & 0xFFU;
    uint32_t next = ((cap >> 8) & 0xFFU) * 4U;
    if (id == 1) {
      mmio_write32(hc->cap, offset, cap | (1U << 24));
      uint64_t handoff_deadline = lapic_timer_get_ms() + XHCI_WAIT_MS;
      while (lapic_timer_get_ms() < handoff_deadline) {
        if (!(mmio_read32(hc->cap, offset) & (1U << 16)))
          break;
        io_wait();
      }
      mmio_write32(hc->cap, offset + 4, 0);
      return;
    }
    if (!next)
      return;
    /* xECP Next is an absolute DWORD offset from the capability base, not an
       offset relative to the current extended capability. */
    offset = next;
  }
}

bool xhci_intel_has_mux(const struct pci_device *pci) {
  if (!pci || pci->vendor_id != 0x8086)
    return false;
  /* Later chipsets have no EHCI and reuse these offsets for something else. */
  uint32_t count = pci_get_device_count();
  for (uint32_t i = 0; i < count; i++) {
    struct pci_device *other = asc_pci_get_device(i);
    if (other && other->vendor_id == 0x8086 && other->class_code == 0x0C &&
        other->subclass == 0x03 && other->prog_if == 0x20)
      return true;
  }
  return false;
}

/* Move the shared ports to xHCI, or back to EHCI. Returns true when a USB 2
 * port changed hands: its device disconnects from the old controller and shows
 * up on the new one. Boot with xhci_intel_switch=0 to leave the mux alone. */
bool xhci_intel_route_ports(struct pci_device *pci, bool to_xhci) {
  if (!xhci_intel_has_mux(pci) ||
      usb_cmdline_has_option("xhci_intel_switch=0"))
    return false;
  uint8_t b = pci->bus, d = pci->slot, f = pci->func;
  uint32_t before = pci_config_read32(b, d, f, XHCI_INTEL_XUSB2PR);
  if (to_xhci) {
    /* SuperSpeed first, so a USB 3 device trains there at once. */
    pci_config_write32(b, d, f, XHCI_INTEL_USB3_PSSEN,
                       pci_config_read32(b, d, f, XHCI_INTEL_USB3PRM));
    pci_config_write32(b, d, f, XHCI_INTEL_XUSB2PR,
                       pci_config_read32(b, d, f, XHCI_INTEL_XUSB2PRM));
  } else {
    pci_config_write32(b, d, f, XHCI_INTEL_USB3_PSSEN, 0);
    pci_config_write32(b, d, f, XHCI_INTEL_XUSB2PR, 0);
  }
  uint32_t after = pci_config_read32(b, d, f, XHCI_INTEL_XUSB2PR);
  kprintf("[XHCI] Intel port mux: USB2 0x%X -> 0x%X, SuperSpeed 0x%X\n", before,
          after, pci_config_read32(b, d, f, XHCI_INTEL_USB3_PSSEN));
  return before != after;
}

bool xhci_halt_reset(struct xhci_controller *hc) {
  uint32_t cmd = mmio_read32(hc->op, XHCI_USBCMD);
  mmio_write32(hc->op, XHCI_USBCMD, cmd & ~XHCI_CMD_RUN);
  if (!xhci_wait32(hc->op, XHCI_USBSTS, XHCI_STS_HALTED,
                   XHCI_STS_HALTED)) {
    hc->timeouts++;
    return false;
  }
  mmio_write32(hc->op, XHCI_USBCMD, XHCI_CMD_RESET);
  if (!xhci_wait32(hc->op, XHCI_USBCMD, XHCI_CMD_RESET, 0) ||
      !xhci_wait32(hc->op, XHCI_USBSTS, XHCI_STS_CNR, 0)) {
    hc->timeouts++;
    return false;
  }
  hc->running = false;
  return true;
}

static bool xhci_alloc_pages(struct xhci_controller *hc, size_t count,
                             void **virt, uint64_t *phys) {
  uint32_t flags = hc->ac64 ? DMA_FLAG_ANYWHERE : DMA_FLAG_32BIT;
  *virt = dma_alloc_pages_flags(count, flags, phys);
  return *virt != NULL && ((*phys & 0xFFFU) == 0);
}

bool xhci_alloc_runtime(struct xhci_controller *hc) {
  last_dma_object = "DCBAA";
  if (!xhci_alloc_page(hc, &hc->dcbaa, &hc->dcbaa_phys))
    return false;
  last_dma_object = "command ring";
  if (!xhci_alloc_page(hc, (void **)&hc->command_ring,
                       &hc->command_ring_phys))
    return false;
  last_dma_object = "event ring";
  if (!xhci_alloc_page(hc, (void **)&hc->event_ring, &hc->event_ring_phys))
    return false;
  last_dma_object = "ERST";
  if (!xhci_alloc_page(hc, (void **)&hc->erst, &hc->erst_phys))
    return false;

  if (hc->scratchpad_count) {
    last_dma_object = "scratchpad array";
    size_t array_pages =
        ((size_t)hc->scratchpad_count * sizeof(uint64_t) + 4095U) / 4096U;
    if (!xhci_alloc_pages(hc, array_pages, &hc->scratchpad_array,
                          &hc->scratchpad_array_phys))
      return false;
    uint64_t *array = (uint64_t *)hc->scratchpad_array;
    for (uint16_t i = 0; i < hc->scratchpad_count; i++) {
      last_dma_object = "scratchpad page";
      void *scratchpad;
      uint64_t scratchpad_phys;
      if (!xhci_alloc_page(hc, &scratchpad, &scratchpad_phys))
        return false;
      array[i] = scratchpad_phys;
    }
    ((uint64_t *)hc->dcbaa)[0] = hc->scratchpad_array_phys;
  }

  hc->command_cycle = 1;
  hc->event_cycle = 1;
  hc->command_ring[XHCI_RING_TRBS - 1].parameter = hc->command_ring_phys;
  hc->command_ring[XHCI_RING_TRBS - 1].control =
      XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_CYCLE | (1U << 1);
  hc->erst[0].base = hc->event_ring_phys;
  hc->erst[0].size = XHCI_RING_TRBS;
  last_dma_object = "none";
  return true;
}

static void xhci_program_runtime(struct xhci_controller *hc) {
  mmio_write64(hc->op, XHCI_DCBAAP, hc->dcbaa_phys);
  uint64_t command_dequeue = hc->command_ring_phys +
                             hc->command_enqueue * sizeof(struct xhci_trb);
  mmio_write64(hc->op, XHCI_CRCR, command_dequeue | hc->command_cycle);
  mmio_write32(hc->op, XHCI_CONFIG, hc->max_slots);
  volatile uint8_t *ir = hc->runtime + 0x20;
  mmio_write32(ir, 0x08, 1);
  mmio_write64(ir, 0x10, hc->erst_phys);
  uint64_t event_dequeue = hc->event_ring_phys +
                           hc->event_dequeue * sizeof(struct xhci_trb);
  mmio_write64(ir, 0x18, event_dequeue | (1U << 3));
  mmio_write32(ir, 0x04, 0);
  mmio_write32(ir, 0x00, XHCI_IMAN_IP | XHCI_IMAN_IE);
}

bool xhci_start(struct xhci_controller *hc) {
  xhci_program_runtime(hc);
  mmio_write32(hc->op, XHCI_USBCMD, XHCI_CMD_RUN | XHCI_CMD_INTE);
  if (!xhci_wait32(hc->op, XHCI_USBSTS, XHCI_STS_HALTED, 0)) {
    hc->timeouts++;
    return false;
  }
  hc->running = true;
  return true;
}

static bool xhci_pm_has_active_isoch(struct xhci_controller *hc) {
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *state = &hc->isoch_streams[i];
    if (__atomic_load_n(&state->stream.active, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&state->submitting, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&state->reserved, __ATOMIC_ACQUIRE))
      return true;
  }
  for (uint16_t i = 1; i <= hc->max_slots; i++) {
    struct xhci_slot *slot = &hc->slots[i];
    if (__atomic_load_n(&slot->isoch_transition, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&slot->removal_pending, __ATOMIC_ACQUIRE))
      return true;
  }
  return false;
}

static void xhci_pm_unquiesce(struct xhci_controller *hc) {
  volatile uint8_t *ir = hc->runtime + 0x20;
  mmio_write32(ir, 0x00, XHCI_IMAN_IE | XHCI_IMAN_IP);
  __atomic_store_n(&hc->suspending, false, __ATOMIC_RELEASE);
}

int xhci_pm_suspend(struct device *dev) {
  struct xhci_controller *hc = dev ? dev->driver_data : NULL;
  if (!hc || !hc->running || hc->suspended)
    return -16;

  __atomic_store_n(&hc->suspending, true, __ATOMIC_RELEASE);
  volatile uint8_t *ir = hc->runtime + 0x20;
  uint32_t iman = mmio_read32(ir, 0x00);
  mmio_write32(ir, 0x00, iman & ~XHCI_IMAN_IE);

  uint64_t activity_deadline = lapic_timer_get_ms() + XHCI_WAIT_MS;
  while (__atomic_load_n(&hc->pm_activity, __ATOMIC_ACQUIRE) &&
         lapic_timer_get_ms() < activity_deadline)
    io_wait();
  if (__atomic_load_n(&hc->pm_activity, __ATOMIC_ACQUIRE)) {
    xhci_pm_unquiesce(hc);
    return -16;
  }

  /* Do not strand a synchronous command/control waiter or an event-ring
   * drainer when the controller stops producing interrupts. */
  if (!xhci_wait_trylock(&hc->command_busy)) {
    xhci_pm_unquiesce(hc);
    return -16;
  }
  xhci_wait_unlock(&hc->command_busy);
  if (!xhci_wait_trylock(&hc->control_busy)) {
    xhci_pm_unquiesce(hc);
    return -16;
  }
  xhci_wait_unlock(&hc->control_busy);
  if (!xhci_wait_trylock(&hc->bulk_busy)) {
    xhci_pm_unquiesce(hc);
    return -16;
  }
  xhci_wait_unlock(&hc->bulk_busy);
  if (!spinlock_try_acquire(&hc->event_lock)) {
    xhci_pm_unquiesce(hc);
    return -16;
  }
  spinlock_release(&hc->event_lock);
  uint64_t dispatch_deadline = lapic_timer_get_ms() + XHCI_WAIT_MS;
  while (__atomic_load_n(&hc->event_dispatching, __ATOMIC_ACQUIRE) &&
         lapic_timer_get_ms() < dispatch_deadline)
    io_wait();
  if (__atomic_load_n(&hc->event_dispatching, __ATOMIC_ACQUIRE) ||
      xhci_pm_has_active_isoch(hc)) {
    xhci_pm_unquiesce(hc);
    return -16;
  }

  uint32_t command = mmio_read32(hc->op, XHCI_USBCMD);
  mmio_write32(hc->op, XHCI_USBCMD,
               command & ~(XHCI_CMD_RUN | XHCI_CMD_INTE));
  if (!xhci_wait32(hc->op, XHCI_USBSTS, XHCI_STS_HALTED,
                   XHCI_STS_HALTED)) {
    /* A failed halt must not leave the USB stack believing the controller
     * was suspended. Restore its previous running configuration. */
    mmio_write32(hc->op, XHCI_USBCMD,
                 command | XHCI_CMD_RUN | XHCI_CMD_INTE);
    xhci_pm_unquiesce(hc);
    return -16;
  }
  hc->running = false;
  hc->suspended = true;
  kprintf("%s", ("[XHCI] Controller halted for S3\n"));
  return 0;
}

static bool xhci_wait_trylock(uint8_t *busy) {
  sched_hold_enter();
  if (!__atomic_test_and_set(busy, __ATOMIC_ACQUIRE))
    return true;
  sched_hold_exit();
  return false;
}
