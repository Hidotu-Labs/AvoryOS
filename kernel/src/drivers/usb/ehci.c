#include "ehci.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/irq.h>
#include <ascension/sched/sched.h>
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../pci/pci.h"
#include "usb.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include <stddef.h>

static struct ehci_controller controllers[EHCI_MAX_CONTROLLERS];
static int ehci_count = 0;

// Global interrupt pipe array (shared across all EHCI controllers)
static struct ehci_int_pipe int_pipes[EHCI_MAX_INT_PIPES];
static int int_pipe_count = 0;

// Global bulk pipe array (shared across all EHCI controllers)
static struct ehci_bulk_pipe bulk_pipes[EHCI_MAX_BULK_PIPES];

// Global isochronous stream array (shared across all EHCI controllers)
static struct ehci_isoch_state isoch_streams[EHCI_MAX_ISOCH_STREAMS];

// Helpers
static void ehci_enumerate_ports(struct ehci_controller *hc);

/* io_wait() writes to legacy port 0x80 and therefore causes a VM exit for
 * every iteration under KVM.  EHCI waits are measured in real milliseconds;
 * use the already calibrated monotonic clock and PAUSE while polling. */
static void ehci_sleep_or_relax(uint32_t ms) {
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

static void ehci_delay_ms(uint32_t ms) {
  uint64_t deadline = lapic_timer_get_ms() + ms;
  if (ms && sched_get_current()) {
    ehci_sleep_or_relax(ms);
    if (lapic_timer_get_ms() >= deadline)
      return;
  }
  while (lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
}

static inline uint32_t ehci_read_cap32(struct ehci_controller *hc,
                                       uint32_t reg) {
  return *(volatile uint32_t *)(hc->cap_base + reg);
}

static inline uint8_t ehci_read_cap8(struct ehci_controller *hc, uint32_t reg) {
  return *(volatile uint8_t *)(hc->cap_base + reg);
}

static inline uint32_t ehci_read_op(struct ehci_controller *hc, uint32_t reg) {
  return *(volatile uint32_t *)(hc->op_base + reg);
}

static inline void ehci_write_op(struct ehci_controller *hc, uint32_t reg,
                                 uint32_t val) {
  *(volatile uint32_t *)(hc->op_base + reg) = val;
}

// BIOS Handover (EECP)

static void ehci_bios_handover(struct ehci_controller *hc) {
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

static void ehci_controller_reset(struct ehci_controller *hc) {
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

static void ehci_init_schedule(struct ehci_controller *hc) {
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

static void ehci_reset_port(struct ehci_controller *hc, uint8_t port) {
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
static void ehci_async_doorbell(struct ehci_controller *hc) {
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

static void ehci_fill_qh_ep(struct ehci_qh *qh, uint8_t addr, uint8_t ep_num,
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
                                      void *data, uint16_t len) {
  if (!hc || !hc->present || len > 4032)
    return -1;

  if (mps == 0)
    mps = (speed == USB_SPEED_LOW) ? 8 : 64;

  spinlock_acquire(&hc->async_lock);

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
  uint64_t transfer_deadline = lapic_timer_get_ms() + 500;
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
    ehci_sleep_or_relax(1);
  }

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

  spinlock_release(&hc->async_lock);
  return success ? (int)actual : -1;
}

int ehci_control_transfer(struct ehci_controller *hc, uint8_t addr,
                          struct usb_control_request *req, void *data,
                          uint16_t len, bool low_speed) {
  return ehci_control_xfer_internal(
      hc, addr, low_speed ? USB_SPEED_LOW : USB_SPEED_HIGH,
      low_speed ? 8 : 64, NULL, 0, req, data, len);
}

static int ehci_hcd_control_transfer(struct usb_hcd *hcd, uint8_t addr,
                                     struct usb_control_request *req,
                                     void *data, uint16_t len,
                                     enum usb_speed speed) {
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  return ehci_control_xfer_internal(
      hc, addr, speed, (speed == USB_SPEED_LOW) ? 8 : 64, NULL, 0, req, data,
      len);
}

static int ehci_hcd_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                                   struct usb_control_request *req, void *data,
                                   uint16_t len) {
  if (!hcd || !dev)
    return -1;
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  return ehci_control_xfer_internal(
      hc, dev->address, dev->speed, dev->desc.max_packet_size, dev->tt_hub,
      dev->tt_port, req, data, len);
}


// Periodic Schedule
//
// Every frame-list entry reads: siTDs of the open isochronous streams, then
// the interrupt QHs.  The QH chain is shared by the frames that poll it, so
// siTDs, which are private to one frame, must come first.

#define EHCI_INT_FRAME_STEP 4 // Every interrupt QH is polled each 4 ms

static struct ehci_sitd *ehci_sitd_at(struct ehci_isoch_state *state,
                                      uint32_t frame) {
  return &state->sitds[frame / EHCI_SITDS_PER_PAGE]
                      [frame % EHCI_SITDS_PER_PAGE];
}

static uint32_t ehci_sitd_entry(struct ehci_isoch_state *state,
                                uint32_t frame) {
  return (state->sitds_phys[frame / EHCI_SITDS_PER_PAGE] +
          (frame % EHCI_SITDS_PER_PAGE) * (uint32_t)sizeof(struct ehci_sitd)) |
         EHCI_PTR_SITD;
}

/* The link word of `frame` that holds `entry`, or, when `entry` is not among
 * the siTDs, the word that starts the QH chain. Caller holds periodic_lock. */
static volatile uint32_t *ehci_periodic_slot(struct ehci_controller *hc,
                                             uint32_t frame, uint32_t entry) {
  volatile uint32_t *slot = &hc->periodic_list[frame];
  while (*slot != entry && !(*slot & EHCI_PTR_TERMINATE) &&
         (*slot & EHCI_PTR_FSTN) == EHCI_PTR_SITD) {
    volatile uint32_t *next = NULL;
    for (int i = 0; i < EHCI_MAX_ISOCH_STREAMS; i++) {
      struct ehci_isoch_state *state = &isoch_streams[i];
      if (state->linked && state->hc == hc &&
          ehci_sitd_entry(state, frame) == *slot) {
        next = &ehci_sitd_at(state, frame)->next;
        break;
      }
    }
    if (!next)
      break;
    slot = next;
  }
  return slot;
}

static void ehci_periodic_link_qh(struct ehci_controller *hc,
                                  struct ehci_qh *qh, uint32_t qh_phys) {
  uint32_t entry = qh_phys | EHCI_PTR_QH;
  spinlock_acquire(&hc->periodic_lock);
  qh->link = *ehci_periodic_slot(hc, 0, entry);
  asm volatile("mfence" ::: "memory");
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i += EHCI_INT_FRAME_STEP)
    *ehci_periodic_slot(hc, i, entry) = entry;
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
}

/* Unlink a QH wherever it sits. Only the chain head is referenced by the
 * frame list; a QH opened before others is referenced by its successor's link.
 * Leaving that link behind turned the chain into a loop once the QH was
 * reused. */
static void ehci_periodic_unlink_qh(struct ehci_controller *hc,
                                    struct ehci_qh *qh, uint32_t qh_phys) {
  uint32_t entry = qh_phys | EHCI_PTR_QH;
  spinlock_acquire(&hc->periodic_lock);
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT;
       i += EHCI_INT_FRAME_STEP) {
    volatile uint32_t *slot = ehci_periodic_slot(hc, i, entry);
    if (*slot == entry)
      *slot = qh->link;
  }
  for (int i = 0; i < EHCI_MAX_INT_PIPES; i++) {
    struct ehci_int_pipe *other = &int_pipes[i];
    if (other->active && other->hc == hc && other->qh != qh &&
        other->qh->link == entry)
      other->qh->link = qh->link;
  }
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
}

static uint32_t ehci_current_frame(struct ehci_controller *hc) {
  return (ehci_read_op(hc, EHCI_REG_FRINDEX) >> 3) %
         EHCI_PERIODIC_FRAME_COUNT;
}

/* Wait until the controller can no longer hold a pointer to something that
 * was just unlinked: two frame boundaries, or a stopped schedule. */
static void ehci_periodic_quiesce(struct ehci_controller *hc) {
  uint32_t start = ehci_current_frame(hc);
  uint64_t deadline = lapic_timer_get_ms() + 10;
  while (lapic_timer_get_ms() < deadline) {
    if (!(ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_PSS))
      return;
    if ((ehci_current_frame(hc) - start) % EHCI_PERIODIC_FRAME_COUNT >= 2)
      return;
    hal_cpu_relax();
  }
}

static void ehci_periodic_enable(struct ehci_controller *hc) {
  uint32_t cmd = ehci_read_op(hc, EHCI_REG_USBCMD);
  if (cmd & EHCI_CMD_PSE)
    return;
  ehci_write_op(hc, EHCI_REG_USBCMD, cmd | EHCI_CMD_PSE);
  uint64_t deadline = lapic_timer_get_ms() + 100;
  while (!(ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_PSS) &&
         lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
}

//
// EHCI Periodic Schedule uses QHs linked into the Periodic Frame List.
// Each QH points to a qTD that performs an IN transfer from the device's
// interrupt endpoint. We use a ping-pong scheme (2 qTDs) for clean resubmit.

struct ehci_int_pipe *ehci_setup_int_in(struct ehci_controller *hc,
                                        uint8_t dev_addr, uint8_t ep_num,
                                        uint16_t max_packet, uint8_t interval,
                                        bool low_speed, void *buffer,
                                        uint32_t buffer_phys) {
  (void)low_speed; // EHCI only handles high-speed devices

  if (int_pipe_count >= EHCI_MAX_INT_PIPES)
    return NULL;

  struct ehci_int_pipe *pipe = &int_pipes[int_pipe_count];
  pipe->hc = hc;
  pipe->data_buf = buffer;
  pipe->data_buf_phys = buffer_phys;
  pipe->max_packet = max_packet;
  pipe->interval = interval;
  pipe->active = true;
  pipe->cur_idx = 0;

  // Allocate QH and 2 qTDs from the dedicated interrupt pools
  int pipe_idx = int_pipe_count;

  pipe->qh = &hc->int_qh_pool[pipe_idx];
  pipe->qh_phys = hc->int_qh_pool_phys + (pipe_idx * sizeof(struct ehci_qh));

  pipe->qtd[0] = &hc->int_qtd_pool[pipe_idx * 2];
  pipe->qtd_phys[0] =
      hc->int_qtd_pool_phys + (pipe_idx * 2 * sizeof(struct ehci_qtd));

  pipe->qtd[1] = &hc->int_qtd_pool[pipe_idx * 2 + 1];
  pipe->qtd_phys[1] =
      hc->int_qtd_pool_phys + ((pipe_idx * 2 + 1) * sizeof(struct ehci_qtd));

  // Build the QH
  memset(pipe->qh, 0, sizeof(struct ehci_qh));

  // ep_char: device address, endpoint number, high speed, max packet size
  // Bit 14 = DTC (Data Toggle Control from qTD)
  /* DTC = 0: the QH overlay carries the data toggle and the HC advances it
   * per transaction; resubmit preserves it (see ehci_int_pipe_resubmit). */
  pipe->qh->ep_char = ((uint32_t)dev_addr) | ((uint32_t)ep_num << 8) |
                      QH_EP_SPEED_HIGH | ((uint32_t)max_packet << 16);

  // ep_caps: Mult = 1 (one transaction per microframe minimum)
  // High-speed interrupt endpoints: S-mask determines which microframes to
  // schedule. We use microframe 0 (bit 0 of S-mask) for simplicity.
  pipe->qh->ep_caps = (1 << 30) | // Mult = 1
                      (0x01);     // S-mask = microframe 0

  // Build qTD[0] as the active transfer
  memset(pipe->qtd[0], 0, sizeof(struct ehci_qtd));
  pipe->qtd[0]->next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->alt_next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->token = (QTD_PID_IN << 8) | (3 << 10) | // C_ERR = 3
                        (1 << 15) | // IOC = generate interrupt
                        ((uint32_t)max_packet << 16) | // Total bytes
                        QTD_TOKEN_ACTIVE; // Data toggle = 0 (first xfer)
  pipe->qtd[0]->buffer[0] = buffer_phys;

  // qTD[1] is the inactive spare (for ping-pong resubmit)
  memset(pipe->qtd[1], 0, sizeof(struct ehci_qtd));

  // Link QH overlay to our active qTD
  pipe->qh->overlay.next = pipe->qtd_phys[0];
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  pipe->qh->overlay.token = 0; // HC will override this from qtd[0]

  ehci_periodic_link_qh(hc, pipe->qh, pipe->qh_phys);
  ehci_periodic_enable(hc);

  int_pipe_count++;

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Interrupt IN pipe: addr="));
  kprintf("%llu", (unsigned long long)(dev_addr));
  kprintf("%s", (", ep="));
  kprintf("%llu", (unsigned long long)(ep_num));
  kprintf("%s", (", mps="));
  kprintf("%llu", (unsigned long long)(max_packet));
  kprintf("%s", (", interval="));
  kprintf("%llu", (unsigned long long)(EHCI_INT_FRAME_STEP));
  kprintf("%s", ("ms\n"));

  return pipe;
}

/* Completion is read from the qTD the HC retires (it writes the final
 * token back there), never from the QH overlay: software zeroes the overlay
 * on open and on every resubmit, so an inactive overlay only means "not
 * fetched yet". Reading it reported an empty report before the HC had run
 * the transfer, then resubmitted on top of the real one. */
static inline uint32_t ehci_int_pipe_token(const struct ehci_int_pipe *pipe) {
  asm volatile("" ::: "memory");
  return *(volatile uint32_t *)&pipe->qtd[pipe->cur_idx]->token;
}

/* Self-heal: an Active qTD the HC can never reach (idle overlay whose next
 * pointer is terminated) would silence the endpoint for good. In that state
 * the HC does not write the overlay, so relinking it is race-free. */
static void ehci_int_pipe_kick(struct ehci_int_pipe *pipe) {
  volatile struct ehci_qh *qh = pipe->qh;
  if ((qh->overlay.token & QTD_TOKEN_ACTIVE) || !(qh->overlay.next & 1U))
    return;
  if (qh->overlay.token & (1U << 6)) /* Halted: resubmit clears it */
    return;
  asm volatile("mfence" ::: "memory");
  qh->overlay.next = pipe->qtd_phys[pipe->cur_idx];
  asm volatile("mfence" ::: "memory");
}

bool ehci_int_pipe_completed(struct ehci_int_pipe *pipe) {
  if (!pipe || !pipe->active)
    return false;
  if (ehci_int_pipe_token(pipe) & QTD_TOKEN_ACTIVE) {
    ehci_int_pipe_kick(pipe);
    return false;
  }
  return true;
}

void ehci_int_pipe_resubmit(struct ehci_int_pipe *pipe) {
  if (!pipe || !pipe->active)
    return;

  int old_active = pipe->cur_idx;
  int new_active = 1 - old_active;

  /* With DTC = 0 the toggle lives in the overlay and the HC has already
   * advanced it for the packet it just accepted. Keep it as-is: flipping it
   * again made every other report look like a retransmission. */
  uint32_t toggle = pipe->qh->overlay.token & (1U << 31);

  // Build the new active qTD
  struct ehci_qtd *qtd = pipe->qtd[new_active];
  memset(qtd, 0, sizeof(struct ehci_qtd));
  qtd->next = EHCI_PTR_TERMINATE;
  qtd->alt_next = EHCI_PTR_TERMINATE;
  qtd->token = (QTD_PID_IN << 8) | (3 << 10) |      // C_ERR = 3
               (1 << 15) |                          // IOC = generate interrupt
               ((uint32_t)pipe->max_packet << 16) | // Total bytes
               QTD_TOKEN_ACTIVE;
  qtd->buffer[0] = pipe->data_buf_phys;
  qtd->buffer[1] = (pipe->data_buf_phys & ~0xFFFU) + 0x1000U;

  pipe->cur_idx = new_active;

  asm volatile("mfence" ::: "memory");

  /* The QH stays linked in the periodic schedule, so the HC can visit it
   * between any two of these stores. Write the idle, unhalted token (only the
   * toggle kept, like Linux qh_update(); this also clears a Halted overlay
   * after a split-transaction error) while overlay.next still has the T-bit
   * from the retired qTD, and publish overlay.next last. The old order
   * (next, then token) let the HC advance onto the new qTD in between; the
   * token store then overwrote the now-active overlay with an idle one whose
   * next is TERMINATE, the qTD stayed Active forever, the keyboard went
   * silent, and software repeat kept typing the last held key. */
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  pipe->qh->overlay.token = toggle;
  asm volatile("mfence" ::: "memory");
  pipe->qh->overlay.next = pipe->qtd_phys[new_active];

  asm volatile("mfence" ::: "memory");
}

static struct usb_interrupt_pipe *ehci_hcd_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer, uint64_t buffer_phys) {
  if (!hcd || !dev || !(endpoint & 0x80U) || !max_packet || !buffer ||
      !buffer_phys || buffer_phys >= 0x100000000ULL) {
    return NULL;
  }
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  if (!hc || !hc->present)
    return NULL;

  int pipe_idx = -1;
  for (int i = 0; i < EHCI_MAX_INT_PIPES; i++) {
    if (!int_pipes[i].active) {
      pipe_idx = i;
      break;
    }
  }
  if (pipe_idx < 0)
    return NULL;
  if (pipe_idx >= int_pipe_count)
    int_pipe_count = pipe_idx + 1;

  struct ehci_int_pipe *pipe = &int_pipes[pipe_idx];
  memset(pipe, 0, sizeof(*pipe));
  pipe->hc = hc;
  pipe->data_buf = buffer;
  pipe->data_buf_phys = (uint32_t)buffer_phys;
  pipe->max_packet = max_packet;
  pipe->interval = interval;
  pipe->active = true;
  pipe->cur_idx = 0;

  pipe->qh = &hc->int_qh_pool[pipe_idx];
  pipe->qh_phys = hc->int_qh_pool_phys + (pipe_idx * sizeof(struct ehci_qh));
  pipe->qtd[0] = &hc->int_qtd_pool[pipe_idx * 2];
  pipe->qtd_phys[0] =
      hc->int_qtd_pool_phys + (pipe_idx * 2 * sizeof(struct ehci_qtd));
  pipe->qtd[1] = &hc->int_qtd_pool[pipe_idx * 2 + 1];
  pipe->qtd_phys[1] =
      hc->int_qtd_pool_phys + ((pipe_idx * 2 + 1) * sizeof(struct ehci_qtd));

  memset(pipe->qh, 0, sizeof(struct ehci_qh));
  uint8_t c_mask = (dev->speed == USB_SPEED_HIGH) ? 0x00 : 0x1C;
  ehci_fill_qh_ep(pipe->qh, dev->address, endpoint, dev->speed, max_packet,
                  false, dev->tt_hub, dev->tt_port, 0x01, c_mask);
  /* Interrupt QHs keep the toggle in the overlay (DTC = 0); see
   * ehci_int_pipe_resubmit(). Bulk keeps DTC = 1 and tracks it in software. */
  pipe->qh->ep_char &= ~(1U << 14);

  memset(pipe->qtd[0], 0, sizeof(struct ehci_qtd));
  pipe->qtd[0]->next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->alt_next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->token = (QTD_PID_IN << 8) | (3 << 10) | (1 << 15) |
                        ((uint32_t)max_packet << 16) | QTD_TOKEN_ACTIVE;
  pipe->qtd[0]->buffer[0] = (uint32_t)buffer_phys;
  pipe->qtd[0]->buffer[1] = ((uint32_t)buffer_phys & ~0xFFFU) + 0x1000U;

  memset(pipe->qtd[1], 0, sizeof(struct ehci_qtd));

  pipe->qh->overlay.next = pipe->qtd_phys[0];
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  pipe->qh->overlay.token = 0;

  /* bInterval is not honoured: a uniform cadence lets all interrupt QHs share
   * one chain. */
  ehci_periodic_link_qh(hc, pipe->qh, pipe->qh_phys);
  ehci_periodic_enable(hc);

  pipe->usb_pipe.dev = dev;
  pipe->usb_pipe.hcd_data = pipe;
  pipe->usb_pipe.buffer = buffer;
  pipe->usb_pipe.buffer_phys = buffer_phys;
  pipe->usb_pipe.buffer_len = max_packet;
  pipe->usb_pipe.endpoint = endpoint;
  pipe->usb_pipe.active = true;
  return &pipe->usb_pipe;
}

static bool ehci_hcd_interrupt_completed(struct usb_hcd *hcd,
                                         struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe || !usb_pipe->active)
    return false;
  struct ehci_int_pipe *pipe = (struct ehci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return false;
  uint32_t token = ehci_int_pipe_token(pipe);
  if (token & QTD_TOKEN_ACTIVE) {
    ehci_int_pipe_kick(pipe);
    return false;
  }

  uint32_t rem = (token >> 16) & 0x7FFFU;
  uint16_t actual = (rem <= pipe->max_packet)
                        ? (uint16_t)(pipe->max_packet - rem)
                        : 0;
  usb_pipe->actual_length = actual;
  usb_pipe->last_length = actual;
  usb_pipe->last_completion = (token & 0x7CU) ? 1 : 0;
  return true;
}

static int ehci_hcd_interrupt_resubmit(struct usb_hcd *hcd,
                                       struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe || !usb_pipe->active)
    return -1;
  struct ehci_int_pipe *pipe = (struct ehci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return -1;
  ehci_int_pipe_resubmit(pipe);
  return 0;
}

static void ehci_hcd_interrupt_cancel(struct usb_hcd *hcd,
                                      struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe)
    return;
  struct ehci_int_pipe *pipe = (struct ehci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return;
  struct ehci_controller *hc = pipe->hc;
  ehci_periodic_unlink_qh(hc, pipe->qh, pipe->qh_phys);
  ehci_periodic_quiesce(hc);
  pipe->active = false;
  usb_pipe->active = false;
}

// Isochronous OUT (full-speed devices behind a high-speed hub)

#define EHCI_ISOCH_LEAD_FRAMES 4 // First packet lands this far ahead
#define EHCI_ISOCH_MAX_INFLIGHT 256U

static uint32_t ehci_frame_distance(uint32_t from, uint32_t to) {
  return (to - from) % EHCI_PERIODIC_FRAME_COUNT;
}

/* Hand finished packets back to their owner. A siTD the controller never
 * reached keeps its Active bit; once its frame is over it is dead for a whole
 * lap of the frame list, so software retires it. Caller holds periodic_lock. */
static void ehci_isoch_reap_locked(struct ehci_isoch_state *state) {
  uint32_t now = ehci_current_frame(state->hc);
  while (state->inflight) {
    uint32_t frame = state->reap_frame;
    struct usb_isoch_packet *packet = state->packets[frame];
    if (packet) {
      struct ehci_sitd *sitd = ehci_sitd_at(state, frame);
      uint32_t token = sitd->token;
      bool missed = false;
      if (token & SITD_TOKEN_ACTIVE) {
        uint32_t age = ehci_frame_distance(frame, now);
        if (age < 2 || age >= EHCI_PERIODIC_FRAME_COUNT / 2)
          break;
        sitd->token = 0;
        missed = true;
      }
      uint32_t rem = (token >> 16) & 0x3FFU;
      packet->actual_length =
          rem <= packet->length ? (uint16_t)(packet->length - rem) : 0;
      /* Completion codes follow xHCI: 1 success, 4 transaction error. */
      packet->completion_code =
          (missed || (token & SITD_TOKEN_ERRORS)) ? 4 : 1;
      state->packets[frame] = NULL;
      state->inflight--;
      __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
    }
    state->reap_frame = (uint16_t)((frame + 1) % EHCI_PERIODIC_FRAME_COUNT);
  }
}

static struct usb_isoch_stream *ehci_hcd_isoch_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  if (!hc || !hc->present || !dev || !dev->connected ||
      dev->speed != USB_SPEED_FULL || !dev->tt_hub || (endpoint & 0x80U) ||
      !(endpoint & 0x0FU) || !max_packet || max_packet > 1023 || interval != 1)
    return NULL;

  /* Claiming sets stream.dev; active is set once the siTDs are linked. */
  struct ehci_isoch_state *state = NULL;
  for (int i = 0; i < EHCI_MAX_ISOCH_STREAMS && !state; i++) {
    struct usb_device *expected = NULL;
    if (__atomic_compare_exchange_n(&isoch_streams[i].stream.dev, &expected,
                                    dev, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED))
      state = &isoch_streams[i];
  }
  if (!state) {
    kprintf("%s", ("[EHCI] no free isochronous stream\n"));
    return NULL;
  }
  for (uint32_t i = 0; i < EHCI_ISOCH_PAGES; i++) {
    if (!state->sitds[i]) {
      uint64_t phys = 0;
      void *page = dma_alloc_page_flags(DMA_FLAG_32BIT, &phys);
      if (!page || !phys || phys >= 0x100000000ULL) {
        if (page)
          dma_free_page(page);
        kprintf("%s", ("[EHCI] isochronous descriptor allocation failed\n"));
        /* Pages allocated so far stay with the slot for the next open. */
        __atomic_store_n(&state->stream.dev, NULL, __ATOMIC_RELEASE);
        return NULL;
      }
      state->sitds[i] = page;
      state->sitds_phys[i] = (uint32_t)phys;
    }
    memset(state->sitds[i], 0, 4096);
  }

  state->hc = hc;
  state->max_packet = max_packet;
  state->inflight = 0;
  state->next_frame = 0;
  state->reap_frame = 0;
  state->stopping = false;
  memset(state->packets, 0, sizeof(state->packets));
  uint32_t ep_char = ((uint32_t)(dev->tt_port & 0x7F) << 24) |
                     ((uint32_t)(dev->tt_hub->address & 0x7F) << 16) |
                     ((uint32_t)(endpoint & 0x0F) << 8) |
                     (uint32_t)(dev->address & 0x7F);

  spinlock_acquire(&hc->periodic_lock);
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++) {
    struct ehci_sitd *sitd = ehci_sitd_at(state, i);
    sitd->ep_char = ep_char;
    sitd->back = EHCI_PTR_TERMINATE;
    sitd->next = hc->periodic_list[i];
  }
  asm volatile("mfence" ::: "memory");
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++)
    ((volatile uint32_t *)hc->periodic_list)[i] = ehci_sitd_entry(state, i);
  state->linked = true;
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
  ehci_periodic_enable(hc);

  state->stream.hcd_data = state;
  state->stream.endpoint = endpoint;
  __atomic_store_n(&state->stream.active, true, __ATOMIC_RELEASE);
  return &state->stream;
}

static int ehci_hcd_isoch_submit(struct usb_hcd *hcd,
                                 struct usb_isoch_stream *stream,
                                 struct usb_isoch_packet *packet) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  struct ehci_isoch_state *state = stream ? stream->hcd_data : NULL;
  if (!hc || !state || !packet || packet->length > state->max_packet ||
      packet->buffer_phys + packet->length > 0x100000000ULL)
    return -1;

  spinlock_acquire(&hc->periodic_lock);
  if (!stream->active || state->stopping || !stream->dev->connected) {
    spinlock_release(&hc->periodic_lock);
    return -1;
  }
  ehci_isoch_reap_locked(state);

  /* Queue behind the previous packet, unless the stream is starting or ran
   * dry: the controller may already have fetched the current and next frame. */
  uint32_t now = ehci_current_frame(hc);
  uint32_t frame = state->next_frame;
  uint32_t ahead = ehci_frame_distance(now, frame);
  if (!state->inflight || ahead < 2 || ahead > EHCI_PERIODIC_FRAME_COUNT / 2)
    frame = (now + EHCI_ISOCH_LEAD_FRAMES) % EHCI_PERIODIC_FRAME_COUNT;
  if (state->inflight >= EHCI_ISOCH_MAX_INFLIGHT || state->packets[frame]) {
    spinlock_release(&hc->periodic_lock);
    return -1;
  }

  /* An OUT payload needs one start-split per 188 bytes in consecutive
   * microframes, and no complete-splits. */
  uint32_t phys = (uint32_t)packet->buffer_phys;
  uint32_t splits =
      (packet->length + SITD_SPLIT_BYTES - 1U) / SITD_SPLIT_BYTES;
  struct ehci_sitd *sitd = ehci_sitd_at(state, frame);
  sitd->masks = (1U << splits) - 1U;
  sitd->buffer[0] = phys;
  sitd->buffer[1] = ((phys & ~0xFFFU) + 0x1000U) |
                    (splits > 1 ? SITD_TP_BEGIN : 0U) | splits;
  asm volatile("mfence" ::: "memory");
  sitd->token = ((uint32_t)packet->length << 16) | SITD_TOKEN_ACTIVE;
  asm volatile("mfence" ::: "memory");

  state->packets[frame] = packet;
  if (!state->inflight)
    state->reap_frame = (uint16_t)frame;
  state->inflight++;
  state->next_frame = (uint16_t)((frame + 1) % EHCI_PERIODIC_FRAME_COUNT);
  spinlock_release(&hc->periodic_lock);
  return 0;
}

static void ehci_hcd_isoch_poll(struct usb_hcd *hcd,
                                struct usb_isoch_stream *stream) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  struct ehci_isoch_state *state = stream ? stream->hcd_data : NULL;
  if (!hc || !state)
    return;
  spinlock_acquire(&hc->periodic_lock);
  if (stream->active && !state->stopping)
    ehci_isoch_reap_locked(state);
  spinlock_release(&hc->periodic_lock);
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
    uint32_t entry = ehci_sitd_entry(state, i);
    struct ehci_sitd *sitd = ehci_sitd_at(state, i);
    volatile uint32_t *slot = ehci_periodic_slot(hc, i, entry);
    if (*slot == entry)
      *slot = sitd->next;
    sitd->token = 0;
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

  spinlock_acquire(&hc->async_lock);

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
  uint64_t deadline = lapic_timer_get_ms() + eff_timeout;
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
    ehci_sleep_or_relax(1);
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

  spinlock_release(&hc->async_lock);

  if (!usb_pipe->dev->connected)
    return USB_BULK_GONE;
  if (timed_out)
    return USB_BULK_TIMEOUT;
  if (halted) {
    if ((err_token & QTD_TOKEN_HALTED) &&
        !(err_token & (QTD_TOKEN_XACT_ERR | QTD_TOKEN_BUFF_ERR |
                       QTD_TOKEN_BABBLE))) {
      return USB_BULK_STALL;
    }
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
    }

    if (active & EHCI_STS_ERROR) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " EHCI USB Error Interrupt\n"));
    }

    if (active & EHCI_STS_HSE) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " EHCI: Host System Error!\n"));
    }

    if (active & EHCI_STS_PCD) {
      // Port Change Detect — could handle hot-plug here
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

      spinlock_init(&hc->async_lock);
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
    usb_diag_printf(d, "  ehci%d: %02x:%02x.%u ports=%u present=%u\n", i,
                    hc->pci_bus, hc->pci_slot, hc->pci_func, hc->num_ports,
                    hc->present ? 1 : 0);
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
