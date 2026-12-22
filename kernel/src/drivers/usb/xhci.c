#include "xhci.h"
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/isr.h>
#include <ascension/sched/sched.h>
#include "../../drivers/manager/device.h"
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../../smp/smp.h"
#include "../pci/pci.h"
#include "usb.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include <stddef.h>

#define XHCI_USBCMD 0x00
#define XHCI_USBSTS 0x04
#define XHCI_PAGESIZE 0x08
#define XHCI_CRCR 0x18
#define XHCI_DCBAAP 0x30
#define XHCI_CONFIG 0x38
#define XHCI_CMD_RUN (1U << 0)
#define XHCI_CMD_RESET (1U << 1)
#define XHCI_CMD_INTE (1U << 2)
#define XHCI_STS_HALTED (1U << 0)
#define XHCI_STS_CNR (1U << 11)
#define XHCI_IMAN_IP (1U << 0)
#define XHCI_IMAN_IE (1U << 1)
#define XHCI_TRB_CYCLE (1U << 0)
#define XHCI_TRB_TYPE(n) ((uint32_t)(n) << 10)
#define XHCI_TRB_LINK 6U
#define XHCI_TRB_ENABLE_SLOT 9U
#define XHCI_TRB_DISABLE_SLOT 10U
#define XHCI_TRB_ADDRESS_DEVICE 11U
#define XHCI_TRB_CONFIGURE_ENDPOINT 12U
#define XHCI_TRB_EVALUATE_CONTEXT 13U
#define XHCI_TRB_RESET_ENDPOINT 14U
#define XHCI_TRB_STOP_ENDPOINT 15U
#define XHCI_TRB_SET_TR_DEQUEUE 16U
#define XHCI_TRB_NOOP_CMD 23U
#define XHCI_TRB_NORMAL 1U
#define XHCI_TRB_ISOCH 5U
#define XHCI_TRB_TRANSFER_EVENT 32U
#define XHCI_TRB_COMMAND_COMPLETION 33U
#define XHCI_TRB_PORT_STATUS 34U
#define XHCI_TRB_SETUP_STAGE 2U
#define XHCI_TRB_DATA_STAGE 3U
#define XHCI_TRB_STATUS_STAGE 4U
#define XHCI_TRB_IOC (1U << 5)
#define XHCI_TRB_SIA (1U << 31)
#define XHCI_TRB_IDT (1U << 6)
#define XHCI_TRB_CHAIN (1U << 4)
#define XHCI_TRB_ISP (1U << 2)
#define XHCI_TRB_DIR_IN (1U << 16)
#define XHCI_PORTSC 0x400
#define XHCI_PORT_CCS (1U << 0)
#define XHCI_PORT_PED (1U << 1)
#define XHCI_PORT_PR (1U << 4)
#define XHCI_PORT_PP (1U << 9)
#define XHCI_PORT_SPEED(s) (((s) >> 10) & 0xFU)
#define XHCI_PORT_WPR (1U << 31)
#define XHCI_PORT_CHANGE_MASK (0x7FU << 17)
#define XHCI_TRB_TYPE_GET(c) (((c) >> 10) & 0x3FU)
#define XHCI_COMPLETION_GET(s) (((s) >> 24) & 0xFFU)
#define XHCI_COMPLETION_SUCCESS 1U
#define XHCI_COMPLETION_SHORT_PACKET 13U
#define XHCI_WAIT_LOOPS 5000000U
/* Wall-clock bound for polls that wait on hardware.  A count of io_wait()
   iterations is meaningless on real silicon: 5,000,000 port-0x80 writes take
   seconds, so a single NAKing device used to stall boot for ~15s.  Every wait
   is bounded by elapsed milliseconds instead. */
#define XHCI_WAIT_MS 500

/* Heap-allocated on probe (~51 KiB each); slots are reused across
 * xhci_init() re-runs so pointers handed out earlier stay valid. */
static struct xhci_controller *controllers[XHCI_MAX_CONTROLLERS];
static int controller_count;
static int matched_count;
static const char *last_probe_failure = "none";
static const char *last_dma_object = "none";
static bool last_ac64;
static const char *last_dma_layer = "none";
static uint32_t last_dma_flags;
static uint64_t last_dma_phys;

static void xhci_wait_event_dispatch(struct xhci_controller *hc);
static bool xhci_wait_lock(uint8_t *busy);
static bool xhci_wait_trylock(uint8_t *busy);
static void xhci_wait_unlock(uint8_t *busy);
static void xhci_isoch_finish_pending(struct xhci_isoch_state *state);
static int xhci_pm_probe(struct device *dev);
static int xhci_pm_suspend(struct device *dev);
static int xhci_pm_resume(struct device *dev);
static bool xhci_setup_msi(struct xhci_controller *hc);
static void xhci_enumerate_ports(struct xhci_controller *hc);
static void xhci_power_ports(struct xhci_controller *hc);
static void xhci_reset_runtime_state(struct xhci_controller *hc);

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

static int xhci_pm_probe(struct device *dev) {
  if (!dev)
    return -1;
  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = controllers[i];
    if (hc->pci && hc->pci->kernel_device == dev) {
      dev->driver_data = hc;
      return 0;
    }
  }
  return -1;
}

static inline uint32_t mmio_read32(volatile void *base, uint32_t offset) {
  return *(volatile uint32_t *)((volatile uint8_t *)base + offset);
}

static inline void mmio_write32(volatile void *base, uint32_t offset,
                                uint32_t value) {
  *(volatile uint32_t *)((volatile uint8_t *)base + offset) = value;
}

static inline void mmio_write64(volatile void *base, uint32_t offset,
                                uint64_t value) {
  *(volatile uint64_t *)((volatile uint8_t *)base + offset) = value;
}

static uint64_t xhci_bar0(struct pci_device *pci) {
  if (!pci || (pci->bar[0] & 1U))
    return 0;
  uint64_t result = pci->bar[0] & ~0xFULL;
  if (((pci->bar[0] >> 1) & 3U) == 2U)
    result |= (uint64_t)pci->bar[1] << 32;
  return result;
}

/* Put the function in D0 and enable memory decoding before touching its MMIO.
 * Firmware commonly leaves a secondary xHCI controller in D3hot with memory
 * space disabled; the capability reads then return 0xFFFFFFFF and the whole
 * controller (and every port behind it, e.g. a mouse) is silently skipped. */
static bool xhci_pci_prepare(struct pci_device *pci) {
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

static bool xhci_map_mmio(uint64_t phys, uint64_t length) {
  return pci_map_mmio(phys, length) != NULL;
}

static bool xhci_wait32(volatile void *base, uint32_t offset, uint32_t mask,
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
static void xhci_delay_ms(uint32_t ms) {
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

static void xhci_wait_event_or_relax(struct xhci_controller *hc,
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

static void xhci_legacy_handoff(struct xhci_controller *hc,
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

static bool xhci_halt_reset(struct xhci_controller *hc) {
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

static bool xhci_alloc_page(struct xhci_controller *hc, void **virt,
                            uint64_t *phys) {
  uint32_t flags = hc->ac64 ? DMA_FLAG_ANYWHERE : DMA_FLAG_32BIT;
  *virt = dma_alloc_page_flags(flags, phys);
  return *virt != NULL && ((*phys & 0xFFFU) == 0);
}

static bool xhci_alloc_pages(struct xhci_controller *hc, size_t count,
                             void **virt, uint64_t *phys) {
  uint32_t flags = hc->ac64 ? DMA_FLAG_ANYWHERE : DMA_FLAG_32BIT;
  *virt = dma_alloc_pages_flags(count, flags, phys);
  return *virt != NULL && ((*phys & 0xFFFU) == 0);
}

static bool xhci_alloc_runtime(struct xhci_controller *hc) {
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

static bool xhci_start(struct xhci_controller *hc) {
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

static int xhci_pm_suspend(struct device *dev) {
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

static int xhci_pm_resume(struct device *dev) {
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

static uint32_t xhci_drain_events(struct xhci_controller *hc,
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
              !state->ring ||
              trb_phys < state->ring_phys ||
              trb_phys >= state->ring_phys +
                              XHCI_ISOCH_RING_TRBS * sizeof(*state->ring) ||
              ((trb_phys - state->ring_phys) % sizeof(*state->ring)) != 0)
            continue;
          uint16_t index =
              (uint16_t)((trb_phys - state->ring_phys) / sizeof(*state->ring));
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
          if (ev_cc == XHCI_COMPLETION_SUCCESS)
            state->completed++;
          else
            state->errors++;
          __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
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

static bool xhci_submit_command(struct xhci_controller *hc, uint64_t parameter,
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

static bool xhci_noop_command(struct xhci_controller *hc) {
  return xhci_submit_command(hc, 0, 0, XHCI_TRB_TYPE(XHCI_TRB_NOOP_CMD),
                             NULL);
}

static uint32_t *xhci_context(void *base, uint8_t index, bool context_64) {
  return (uint32_t *)((uint8_t *)base + index * (context_64 ? 64U : 32U));
}

static enum usb_speed xhci_usb_speed(uint8_t speed_id) {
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
static int xhci_prepare_device(struct usb_hcd *hcd, struct usb_device *dev) {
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

static int xhci_address_device(struct usb_hcd *hcd, struct usb_device *dev,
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

/* Reset a halted endpoint and move its dequeue pointer to `dequeue_phys` with
 * cycle `cycle`.  Reset Endpoint deliberately preserves the old dequeue
 * pointer, so Set TR Dequeue is required before the endpoint can make
 * progress again.  Callers pass the position just past the failed TD. */
static bool xhci_set_endpoint_dequeue(struct xhci_controller *hc,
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

static bool xhci_recover_endpoint(struct xhci_controller *hc, uint8_t slot_id,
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

static int xhci_control_device(struct usb_hcd *hcd, struct usb_device *dev,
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

static uint32_t xhci_port_neutral(uint32_t portsc) {
  return portsc & (XHCI_PORT_CCS | (1U << 3) | (0xFU << 10) |
                   XHCI_PORT_PP | (3U << 14) | (7U << 25));
}

static void xhci_parse_protocols(struct xhci_controller *hc, uint32_t hcc1) {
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

static bool xhci_reset_port(struct xhci_controller *hc, uint8_t port) {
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

static void xhci_enumerate_ports(struct xhci_controller *hc) {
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
static void xhci_power_ports(struct xhci_controller *hc) {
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
static uint8_t xhci_bulk_max_dci(struct xhci_controller *hc,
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
static uint8_t xhci_endpoint_max_dci(struct xhci_controller *hc,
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

static int xhci_hub_configure(struct usb_hcd *hcd, struct usb_device *hub,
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

static struct usb_bulk_pipe *xhci_bulk_open(struct usb_hcd *hcd,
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

static int xhci_bulk_transfer(struct usb_hcd *hcd, struct usb_bulk_pipe *pipe,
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

static int xhci_bulk_clear_halt(struct usb_hcd *hcd,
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

static void xhci_bulk_close(struct usb_hcd *hcd, struct usb_bulk_pipe *pipe) {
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

static void xhci_remove_device(struct usb_hcd *hcd, struct usb_device *dev) {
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

static void xhci_service_ports(struct xhci_controller *hc) {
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

static int xhci_interrupt_submit(struct xhci_controller *hc,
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

static struct usb_interrupt_pipe *xhci_interrupt_open(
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

static int xhci_interrupt_resubmit(struct usb_hcd *hcd,
                                   struct usb_interrupt_pipe *pipe);

static bool xhci_interrupt_completed(struct usb_hcd *hcd,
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

static int xhci_interrupt_resubmit(struct usb_hcd *hcd,
                                   struct usb_interrupt_pipe *pipe) {
  struct xhci_interrupt_state *state = pipe ? pipe->hcd_data : NULL;
  if (!state || !pipe->active)
    return -1;
  state->resubmits++;
  return xhci_interrupt_submit(hcd->priv, state);
}

static void xhci_interrupt_cancel(struct usb_hcd *hcd,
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

static struct usb_isoch_stream *xhci_isoch_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval) {
  struct xhci_controller *hc = hcd ? hcd->priv : NULL;
  struct xhci_slot *slot = dev ? dev->hcd_data : NULL;
  /* The first milestone deliberately supports only directly attached,
   * full-speed, isochronous OUT endpoints. */
  if (!hc || !dev || !dev->connected || dev->speed != USB_SPEED_FULL ||
      !slot || !slot->enabled ||
      (endpoint & 0x80U) || !(endpoint & 0x0FU) || !max_packet ||
      max_packet > 1023 || interval != 1)
    return NULL;
  uint32_t expected_transition = 0;
  if (!__atomic_compare_exchange_n(&slot->isoch_transition,
                                   &expected_transition, 1, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return NULL;
  uint8_t requested_dci = (endpoint & 0x0FU) * 2U;
  if (slot->isoch_quarantined_mask & (1U << requested_dci)) {
    __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
    return NULL;
  }
  for (uint32_t i = 0; i < XHCI_MAX_ISOCH_STREAMS; i++) {
    struct xhci_isoch_state *existing = &hc->isoch_streams[i];
    if (existing->stream.dev == dev &&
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
  state->max_packet = max_packet;
  state->interval = interval;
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
  ep[0] = xhci_interval_value(USB_SPEED_FULL, interval) << 16;
  ep[1] = (1U << 3) | ((uint32_t)max_packet << 16); /* CErr=0 for isoch */
  uint64_t dequeue = state->ring_phys | state->cycle;
  ep[2] = (uint32_t)dequeue;
  ep[3] = (uint32_t)(dequeue >> 32);
  ep[4] = max_packet | ((uint32_t)max_packet << 16);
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
  state->stream.endpoint = endpoint;
  __atomic_store_n(&state->stopping, false, __ATOMIC_RELEASE);
  __atomic_store_n(&state->disconnected, false, __ATOMIC_RELEASE);
  __atomic_store_n(&state->stream.active, true, __ATOMIC_RELEASE);
  __atomic_store_n(&slot->isoch_transition, 0, __ATOMIC_RELEASE);
  return &state->stream;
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
      packet->length > state->max_packet) {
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
  trb->control = XHCI_TRB_TYPE(XHCI_TRB_ISOCH) | XHCI_TRB_IOC |
                 XHCI_TRB_SIA | state->cycle;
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
static bool xhci_wait_lock(uint8_t *busy) {
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  bool may_wait = (flags & SPINLOCK_RFLAGS_IF) != 0;
  while (__atomic_test_and_set(busy, __ATOMIC_ACQUIRE)) {
    if (!may_wait)
      return false;
    hal_cpu_relax();
  }
  return true;
}

static bool xhci_wait_trylock(uint8_t *busy) {
  return !__atomic_test_and_set(busy, __ATOMIC_ACQUIRE);
}

static void xhci_wait_unlock(uint8_t *busy) {
  __atomic_clear(busy, __ATOMIC_RELEASE);
}

static void xhci_wait_event_dispatch(struct xhci_controller *hc) {
  while (__atomic_load_n(&hc->event_dispatching, __ATOMIC_ACQUIRE))
    io_wait();
}

static void xhci_isoch_finish_pending(struct xhci_isoch_state *state) {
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

static void xhci_irq(struct registers *regs) {
  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = controllers[i];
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
/* Enumeration runs the whole class-driver probe chain, which is deep for the
 * default 16 KiB kernel stack. */
#define XHCI_PORT_WORKER_STACK (64 * 1024)

static wait_queue_t xhci_port_wait;
static volatile bool xhci_port_kick;
static bool xhci_port_worker_started;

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
static void xhci_port_worker(void) {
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
          __atomic_load_n(&controllers[i]->suspending, __ATOMIC_ACQUIRE);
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
      struct xhci_controller *hc = controllers[i];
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
    if (__atomic_load_n(&controllers[i]->suspending, __ATOMIC_ACQUIRE)) {
      __atomic_clear(&checking, __ATOMIC_RELEASE);
      return;
    }
  }

  for (int i = 0; i < controller_count; i++) {
    struct xhci_controller *hc = controllers[i];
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

static bool xhci_probe(struct pci_device *pci) {
  last_probe_failure = "controller limit";
  if (controller_count >= XHCI_MAX_CONTROLLERS)
    return false;
  if (!controllers[controller_count]) {
    last_probe_failure = "controller allocation";
    controllers[controller_count] = kmalloc(sizeof(struct xhci_controller));
    if (!controllers[controller_count])
      return false;
  }
  struct xhci_controller *hc = controllers[controller_count];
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
  hc->version = *(volatile uint16_t *)(hc->cap + 2);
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
  return controllers[index];
}

bool xhci_phase2_stress(uint32_t reset_cycles, uint32_t command_count) {
  if (!controller_count)
    return false;
  for (int c = 0; c < controller_count; c++) {
    struct xhci_controller *hc = controllers[c];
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
    struct xhci_controller *hc = controllers[c];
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
