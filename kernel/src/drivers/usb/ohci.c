/*
 * OHCI (Open Host Controller Interface) — USB 1.x Driver
 *
 * Interrupt schedule: every HCCA slot points at one of six permanent, skipped
 * EDs, one per polling interval (32 ms down to 1 ms), each linked to the next
 * shorter one.  An interrupt pipe is inserted behind the ED of its interval.
 */

#include "ohci.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include "../../lib/string.h"
#include "../pci/pci.h"
#include "usb.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include <ascension/cpu/irq.h>
#include <ascension/io/io.h>
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <stddef.h>

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

#define OHCI_CONTROL_TIMEOUT_MS 500
#define OHCI_ERROR_RUN_LIMIT 3   // Immediate retries before backing off
#define OHCI_ERROR_BACKOFF_MS 100
#define OHCI_FRAME_INTERVAL 0x2EDF // 12000 bit times - 1
#define OHCI_ALL_INTERRUPTS 0xC000007FU

static struct ohci_controller controllers[OHCI_MAX_CONTROLLERS];
static int controller_count = 0;

// Register access.  scripts/tests/usb replaces it with a controller model.

#ifdef USB_HC_HOST_TEST
uint32_t ohci_read32(struct ohci_controller *hc, uint16_t reg);
void ohci_write32(struct ohci_controller *hc, uint16_t reg, uint32_t val);
#else
static inline uint32_t ohci_read32(struct ohci_controller *hc, uint16_t reg) {
  return *(volatile uint32_t *)(hc->mmio_base + reg);
}

static inline void ohci_write32(struct ohci_controller *hc, uint16_t reg,
                                uint32_t val) {
  *(volatile uint32_t *)(hc->mmio_base + reg) = val;
}
#endif

static inline void ohci_mb(void) { asm volatile("mfence" ::: "memory"); }

/* Transfers are polled with interrupts masked, so keep answering the requests
 * other CPUs may be waiting on. */
static inline void ohci_poll_relax(void) {
  tlb_shootdown_poll();
  vfs_rcu_poll();
  hal_cpu_relax();
}

/* Wait for the next frame: list enables and links changed before the call are
 * in effect after it, and the controller holds no stale descriptor. */
static void ohci_wait_frame(struct ohci_controller *hc) {
  uint32_t start = ohci_read32(hc, OHCI_REG_FM_NUMBER) & 0xFFFF;
  uint64_t deadline = lapic_timer_get_ms() + 4;
  while ((ohci_read32(hc, OHCI_REG_FM_NUMBER) & 0xFFFF) == start &&
         lapic_timer_get_ms() < deadline)
    ohci_poll_relax();
}

static uint32_t ohci_ed_phys(struct ohci_controller *hc, int index) {
  return hc->ed_pool_phys + (uint32_t)(index * sizeof(struct ohci_ed));
}

static uint32_t ohci_td_phys(struct ohci_controller *hc, int index) {
  return hc->td_pool_phys + (uint32_t)(index * sizeof(struct ohci_td));
}

static bool ohci_init_pools(struct ohci_controller *hc) {
  uint64_t hcca_phys, ed_phys, td_phys, buf_phys;
  hc->hcca = (struct ohci_hcca *)dma_alloc_page(&hcca_phys);
  hc->ed_pool = (struct ohci_ed *)dma_alloc_page(&ed_phys);
  hc->td_pool = (struct ohci_td *)dma_alloc_page(&td_phys);
  hc->transfer_buffer = dma_alloc_page(&buf_phys);
  if (!hc->hcca || !hc->ed_pool || !hc->td_pool || !hc->transfer_buffer)
    return false;
  hc->hcca_phys = (uint32_t)hcca_phys;
  hc->ed_pool_phys = (uint32_t)ed_phys;
  hc->td_pool_phys = (uint32_t)td_phys;
  hc->transfer_buffer_phys = (uint32_t)buf_phys;

  memset(hc->hcca, 0, 4096);
  memset(hc->ed_pool, 0, 4096);
  memset(hc->td_pool, 0, 4096);
  memset(hc->transfer_buffer, 0, 4096);

  hc->ed_pool[OHCI_ED_CONTROL].control = OHCI_ED_SKIP;
  for (int level = 0; level < OHCI_SKEL_LEVELS; level++) {
    struct ohci_ed *ed = &hc->ed_pool[OHCI_ED_SKEL + level];
    ed->control = OHCI_ED_SKIP;
    ed->next_ed = level ? ohci_ed_phys(hc, OHCI_ED_SKEL + level - 1) : 0;
  }
  /* Slot i starts at the longest interval that divides it. */
  for (int i = 0; i < 32; i++) {
    int level = i ? __builtin_ctz((unsigned)i) : OHCI_SKEL_LEVELS - 1;
    hc->hcca->interrupt_table[i] = ohci_ed_phys(hc, OHCI_ED_SKEL + level);
  }
  return true;
}

/* Bytes moved by a TD that finished without error: buffer_p is 0 after a full
 * transfer, else the address of the next byte. */
static uint16_t ohci_td_actual(const struct ohci_td *td, uint32_t start,
                               uint16_t len) {
  uint32_t next = td->buffer_p;
  if (next < start || next - start >= len)
    return len;
  return (uint16_t)(next - start);
}

// Control transfers

static int ohci_control_locked(struct ohci_controller *hc,
                               struct usb_device *dev,
                               struct usb_control_request *req, void *data,
                               uint16_t len) {
  bool is_in = (req->request_type & 0x80) != 0;
  uint8_t *dma_data = (uint8_t *)hc->transfer_buffer + OHCI_CTRL_DATA_OFFSET;
  uint32_t data_phys = hc->transfer_buffer_phys + OHCI_CTRL_DATA_OFFSET;

  memcpy(hc->transfer_buffer, req, sizeof(*req));
  if (len && is_in)
    memset(dma_data, 0, len);
  else if (len && data)
    memcpy(dma_data, data, len);

  struct ohci_td *setup_td = &hc->td_pool[OHCI_TD_CONTROL];
  struct ohci_td *data_td = &hc->td_pool[OHCI_TD_CONTROL + 1];
  struct ohci_td *status_td = &hc->td_pool[OHCI_TD_CONTROL + 2];
  uint32_t data_td_phys = ohci_td_phys(hc, OHCI_TD_CONTROL + 1);
  uint32_t status_td_phys = ohci_td_phys(hc, OHCI_TD_CONTROL + 2);
  uint32_t tail_phys = ohci_td_phys(hc, OHCI_TD_CONTROL + 3);

  setup_td->control = OHCI_TD_CC_NOT_ACCESSED | OHCI_TD_DP_SETUP |
                      OHCI_TD_DI_NONE | OHCI_TD_TOGGLE_0;
  setup_td->buffer_p = hc->transfer_buffer_phys;
  setup_td->buffer_end = hc->transfer_buffer_phys + sizeof(*req) - 1;
  setup_td->next_td = len ? data_td_phys : status_td_phys;

  // One TD covers the whole stage: the controller splits it into packets.
  if (len) {
    data_td->control = OHCI_TD_CC_NOT_ACCESSED | OHCI_TD_DI_NONE |
                       OHCI_TD_ROUNDING | OHCI_TD_TOGGLE_1 |
                       (is_in ? OHCI_TD_DP_IN : OHCI_TD_DP_OUT);
    data_td->buffer_p = data_phys;
    data_td->buffer_end = data_phys + len - 1;
    data_td->next_td = status_td_phys;
  }

  status_td->control = OHCI_TD_CC_NOT_ACCESSED | OHCI_TD_DI_NONE |
                       OHCI_TD_TOGGLE_1 |
                       ((len && is_in) ? OHCI_TD_DP_OUT : OHCI_TD_DP_IN);
  status_td->buffer_p = 0;
  status_td->buffer_end = 0;
  status_td->next_td = tail_phys;

  struct ohci_ed *ed = &hc->ed_pool[OHCI_ED_CONTROL];
  ed->head_p = ohci_td_phys(hc, OHCI_TD_CONTROL);
  ed->tail_p = tail_phys;
  ohci_mb();
  ed->control =
      ((uint32_t)dev->address << OHCI_ED_FA_SHIFT) | OHCI_ED_DIR_TD |
      OHCI_ED_FMT_GEN |
      ((uint32_t)usb_ep0_max_packet(dev) << OHCI_ED_MPS_SHIFT) |
      (usb_speed_is_low(dev->speed) ? OHCI_ED_SPEED_LOW : OHCI_ED_SPEED_FULL);
  ohci_mb();
  ohci_write32(hc, OHCI_REG_CONTROL,
               ohci_read32(hc, OHCI_REG_CONTROL) | OHCI_CTRL_CLE);
  ohci_write32(hc, OHCI_REG_COMMAND_STATUS, OHCI_CMD_CLF);

  bool timed_out = false;
  uint64_t deadline = lapic_timer_get_ms() + OHCI_CONTROL_TIMEOUT_MS;
  for (;;) {
    uint32_t head = ed->head_p;
    if ((head & OHCI_ED_HEAD_HALT) || (head & OHCI_ED_PTR_MASK) == tail_phys)
      break;
    if (lapic_timer_get_ms() >= deadline) {
      timed_out = true;
      break;
    }
    ohci_poll_relax();
  }

  // Take the ED back before its TDs are read or reused.
  ed->control |= OHCI_ED_SKIP;
  ohci_mb();
  ohci_write32(hc, OHCI_REG_CONTROL,
               ohci_read32(hc, OHCI_REG_CONTROL) & ~(uint32_t)OHCI_CTRL_CLE);
  ohci_wait_frame(hc);
  ohci_write32(hc, OHCI_REG_CONTROL_CURRENT_ED, 0);

  uint32_t setup_cc = OHCI_TD_CC(setup_td->control);
  uint32_t data_cc = len ? OHCI_TD_CC(data_td->control) : 0;
  uint32_t status_cc = OHCI_TD_CC(status_td->control);
  if (timed_out || setup_cc || data_cc || status_cc) {
    kprintf("[OHCI] control addr=%u req=%02X/%02X failed:%s "
            "CC setup=%u data=%u status=%u\n",
            dev->address, req->request_type, req->request,
            timed_out ? " timeout" : "", setup_cc, data_cc, status_cc);
    return -2;
  }

  if (data && len && is_in)
    memcpy(data, dma_data, len);
  return len ? ohci_td_actual(data_td, data_phys, len) : 0;
}

static int ohci_hcd_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                                   struct usb_control_request *req, void *data,
                                   uint16_t len) {
  if (!hcd || !dev || !req || len > OHCI_CTRL_MAX_DATA)
    return -1;
  struct ohci_controller *hc = (struct ohci_controller *)hcd->priv;
  spinlock_acquire(&hc->lock);
  int result = ohci_control_locked(hc, dev, req, data, len);
  spinlock_release(&hc->lock);
  return result;
}

// Interrupt pipes

static void ohci_int_fill(struct ohci_int_pipe *pipe, int index) {
  struct ohci_td *td = pipe->td[index];
  uint32_t start = (uint32_t)pipe->usb_pipe.buffer_phys;
  td->control = OHCI_TD_CC_NOT_ACCESSED | OHCI_TD_DP_IN | OHCI_TD_DI_IMM |
                OHCI_TD_ROUNDING | OHCI_TD_TOGGLE_ED;
  td->buffer_p = start;
  td->buffer_end = start + pipe->usb_pipe.buffer_len - 1;
  td->next_td = pipe->td_phys[1 - index];
}

/* Queue the next transfer.  The queue is empty here (head == tail), so the
 * controller ignores the tail TD until tail_p moves past it.  It owns head_p,
 * except while the ED is halted. */
static void ohci_int_arm(struct ohci_int_pipe *pipe) {
  int next = 1 - pipe->cur_idx;
  pipe->retry_pending = false;
  ohci_int_fill(pipe, next);
  uint32_t head = pipe->ed->head_p;
  ohci_mb();
  pipe->ed->tail_p = pipe->td_phys[pipe->cur_idx];
  ohci_mb();
  pipe->cur_idx = next;
  if (head & OHCI_ED_HEAD_HALT) {
    pipe->ed->head_p = pipe->td_phys[next] | (head & OHCI_ED_HEAD_CARRY);
    ohci_mb();
  }
}

static struct usb_interrupt_pipe *ohci_hcd_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer, uint64_t buffer_phys) {
  if (!hcd || !dev || !(endpoint & 0x80U) || !max_packet || max_packet > 64 ||
      !buffer || !buffer_phys || buffer_phys >= 0x100000000ULL)
    return NULL;
  struct ohci_controller *hc = (struct ohci_controller *)hcd->priv;

  spinlock_acquire(&hc->lock);
  int index = 0;
  while (index < OHCI_MAX_INT_PIPES && hc->int_pipes[index].active)
    index++;
  if (index == OHCI_MAX_INT_PIPES) {
    spinlock_release(&hc->lock);
    return NULL;
  }

  struct ohci_int_pipe *pipe = &hc->int_pipes[index];
  memset(pipe, 0, sizeof(*pipe));
  pipe->hc = hc;
  pipe->ed = &hc->ed_pool[OHCI_ED_INT + index];
  pipe->ed_phys = ohci_ed_phys(hc, OHCI_ED_INT + index);
  for (int i = 0; i < 2; i++) {
    pipe->td[i] = &hc->td_pool[OHCI_TD_INT + index * 2 + i];
    pipe->td_phys[i] = ohci_td_phys(hc, OHCI_TD_INT + index * 2 + i);
  }
  // Round down: poll at least as often as the device asks.
  if (interval == 0)
    interval = 8;
  while (pipe->level + 1 < OHCI_SKEL_LEVELS &&
         (2U << pipe->level) <= interval)
    pipe->level++;

  pipe->usb_pipe.dev = dev;
  pipe->usb_pipe.hcd_data = pipe;
  pipe->usb_pipe.buffer = buffer;
  pipe->usb_pipe.buffer_phys = buffer_phys;
  pipe->usb_pipe.buffer_len = max_packet;
  pipe->usb_pipe.endpoint = endpoint;
  pipe->usb_pipe.active = true;
  pipe->active = true;

  ohci_int_fill(pipe, 0);
  pipe->ed->head_p = pipe->td_phys[0]; // toggleCarry 0: first packet is DATA0
  pipe->ed->tail_p = pipe->td_phys[1];
  pipe->ed->control =
      ((uint32_t)dev->address << OHCI_ED_FA_SHIFT) |
      ((uint32_t)(endpoint & 0x0F) << OHCI_ED_EN_SHIFT) | OHCI_ED_DIR_IN |
      OHCI_ED_FMT_GEN | ((uint32_t)max_packet << OHCI_ED_MPS_SHIFT) |
      (usb_speed_is_low(dev->speed) ? OHCI_ED_SPEED_LOW : OHCI_ED_SPEED_FULL);

  struct ohci_ed *skel = &hc->ed_pool[OHCI_ED_SKEL + pipe->level];
  pipe->ed->next_ed = skel->next_ed;
  ohci_mb();
  skel->next_ed = pipe->ed_phys;
  ohci_mb();
  spinlock_release(&hc->lock);

  kprintf("[OHCI] Interrupt IN pipe: addr=%u ep=%u mps=%u interval=%ums\n",
          dev->address, endpoint & 0x0F, max_packet, 1U << pipe->level);
  return &pipe->usb_pipe;
}

/* True only when a report with data arrived.  Errors and empty packets are
 * handled here, so a caller never decodes a buffer the device did not fill. */
static bool ohci_hcd_interrupt_completed(struct usb_hcd *hcd,
                                         struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  struct ohci_int_pipe *pipe = (struct ohci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return false;
  if (pipe->retry_pending) {
    if (lapic_timer_get_ms() >= pipe->retry_at_ms)
      ohci_int_arm(pipe);
    return false;
  }

  struct ohci_td *td = pipe->td[pipe->cur_idx];
  uint32_t cc = OHCI_TD_CC(td->control);
  if (cc >= 0xE) // Not accessed yet
    return false;
  /* The ED leaves the TD after the TD is retired; until then the TD cannot
   * become the queue tail. */
  uint32_t head = pipe->ed->head_p;
  if (!(head & OHCI_ED_HEAD_HALT) &&
      (head & OHCI_ED_PTR_MASK) == pipe->td_phys[pipe->cur_idx])
    return false;

  if (cc != 0) {
    usb_pipe->errors++;
    usb_pipe->last_completion = (uint8_t)cc;
    if (pipe->error_run < OHCI_ERROR_RUN_LIMIT) {
      pipe->error_run++;
      ohci_int_arm(pipe);
    } else {
      usb_pipe->failing = true;
      pipe->retry_pending = true;
      pipe->retry_at_ms = lapic_timer_get_ms() + OHCI_ERROR_BACKOFF_MS;
    }
    return false;
  }

  pipe->error_run = 0;
  usb_pipe->failing = false;
  usb_pipe->last_completion = 0;
  usb_pipe->actual_length = ohci_td_actual(
      td, (uint32_t)usb_pipe->buffer_phys, usb_pipe->buffer_len);
  if (usb_pipe->actual_length == 0) {
    usb_pipe->zero_length++;
    ohci_int_arm(pipe);
    return false;
  }
  return true;
}

static int ohci_hcd_interrupt_resubmit(struct usb_hcd *hcd,
                                       struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  struct ohci_int_pipe *pipe = (struct ohci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return -1;
  ohci_int_arm(pipe);
  return 0;
}

static void ohci_hcd_interrupt_cancel(struct usb_hcd *hcd,
                                      struct usb_interrupt_pipe *usb_pipe) {
  struct ohci_controller *hc = (struct ohci_controller *)hcd->priv;
  struct ohci_int_pipe *pipe = (struct ohci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return;

  spinlock_acquire(&hc->lock);
  pipe->ed->control |= OHCI_ED_SKIP;
  struct ohci_ed *prev = &hc->ed_pool[OHCI_ED_SKEL + pipe->level];
  while (prev->next_ed) {
    if (prev->next_ed == pipe->ed_phys) {
      prev->next_ed = pipe->ed->next_ed;
      break;
    }
    prev = &hc->ed_pool[(prev->next_ed - hc->ed_pool_phys) /
                        sizeof(struct ohci_ed)];
  }
  ohci_mb();
  ohci_wait_frame(hc);
  pipe->active = false;
  usb_pipe->active = false;
  spinlock_release(&hc->lock);
}

// Root hub

static bool ohci_reset_port(struct ohci_controller *hc, uint8_t port) {
  uint16_t reg = OHCI_REG_RH_PORT_STATUS + (port * 4);

  // The controller times one reset at 10 ms; a root port needs 50 ms.
  for (int pulse = 0; pulse < 5; pulse++) {
    ohci_write32(hc, reg, OHCI_PORT_PRS);
    usb_delay_ms(10);
    uint64_t deadline = lapic_timer_get_ms() + 20;
    while ((ohci_read32(hc, reg) & OHCI_PORT_PRS) &&
           lapic_timer_get_ms() < deadline)
      hal_cpu_relax();
    ohci_write32(hc, reg, OHCI_PORT_PRSC);
    if (!(ohci_read32(hc, reg) & OHCI_PORT_CCS))
      return false;
  }
  if (!(ohci_read32(hc, reg) & OHCI_PORT_PES)) {
    ohci_write32(hc, reg, OHCI_PORT_PES);
    usb_delay_ms(1);
  }
  ohci_write32(hc, reg, OHCI_PORT_CSC | OHCI_PORT_PESC);
  return (ohci_read32(hc, reg) & OHCI_PORT_PES) != 0;
}

static void ohci_probe_ports(struct ohci_controller *hc) {
  for (uint8_t i = 0; i < hc->num_ports; i++) {
    uint16_t reg = OHCI_REG_RH_PORT_STATUS + (i * 4);
    if (!(ohci_read32(hc, reg) & OHCI_PORT_CCS))
      continue;
    if (!ohci_reset_port(hc, i)) {
      kprintf("[OHCI] Port %u reset failed (status=0x%08X)\n", i + 1,
              ohci_read32(hc, reg));
      continue;
    }
    bool low_speed = (ohci_read32(hc, reg) & OHCI_PORT_LSDA) != 0;
    usb_device_discovered(&hc->hcd, i,
                          low_speed ? USB_SPEED_LOW : USB_SPEED_FULL);
  }
}

// Interrupt Handler

static void ohci_irq_handler(struct registers *regs) {
  (void)regs;
  for (int i = 0; i < controller_count; i++) {
    struct ohci_controller *hc = &controllers[i];
    if (!hc->present)
      continue;

    uint32_t status = ohci_read32(hc, OHCI_REG_INTERRUPT_STATUS);
    if (status == 0xFFFFFFFF)
      continue;
    status &= ohci_read32(hc, OHCI_REG_INTERRUPT_ENABLE);
    if (status == 0)
      continue;

    hc->interrupts++;
    /* Clearing WDH lets the controller write the next done head, so the old
     * one goes first.  Completions are read from each pipe's TD instead. */
    if (status & OHCI_INTR_WDH) {
      hc->hcca->done_head = 0;
      ohci_mb();
    }
    ohci_write32(hc, OHCI_REG_INTERRUPT_STATUS, status);

    if (status & OHCI_INTR_WDH) {
      usb_kbd_poll();
      usb_mouse_poll();
    }
    if (status & OHCI_INTR_UE) {
      ohci_write32(hc, OHCI_REG_INTERRUPT_DISABLE, OHCI_INTR_UE);
      kprintf("%s", ("[OHCI] Unrecoverable error, controller stopped\n"));
    }
  }
}

// Controller Initialization

/* Ask SMM firmware that drives the controller for legacy keyboard emulation
 * to let go of it. */
static void ohci_take_ownership(struct ohci_controller *hc) {
  if (!(ohci_read32(hc, OHCI_REG_CONTROL) & OHCI_CTRL_IR))
    return;
  kprintf("%s", ("[OHCI] BIOS owns controller, requesting handover\n"));
  ohci_write32(hc, OHCI_REG_INTERRUPT_ENABLE, OHCI_INTR_OC);
  ohci_write32(hc, OHCI_REG_COMMAND_STATUS, OHCI_CMD_OCR);
  uint64_t deadline = lapic_timer_get_ms() + 1000;
  while (ohci_read32(hc, OHCI_REG_CONTROL) & OHCI_CTRL_IR) {
    if (lapic_timer_get_ms() >= deadline) {
      kprintf("%s", ("[OHCI] BIOS did not respond, taking over\n"));
      break;
    }
    hal_cpu_relax();
  }
}

static bool ohci_start(struct ohci_controller *hc) {
  uint32_t keep = ohci_read32(hc, OHCI_REG_CONTROL) & OHCI_CTRL_RWC;
  uint32_t interval = ohci_read32(hc, OHCI_REG_FM_INTERVAL);

  // Drive reset on the bus; this also drops Interrupt Routing.
  ohci_write32(hc, OHCI_REG_INTERRUPT_DISABLE, OHCI_ALL_INTERRUPTS);
  ohci_write32(hc, OHCI_REG_CONTROL, keep | OHCI_CTRL_HCFS_RESET);
  usb_delay_ms(50);

  /* A software reset leaves the bus suspended, and it must be operational
   * again within 2 ms or a resume sequence is needed. */
  hal_irq_state_t flags = hal_irq_save();
  ohci_write32(hc, OHCI_REG_COMMAND_STATUS, OHCI_CMD_HCR);
  bool reset_done = false;
  for (int i = 0; i < 100 && !reset_done; i++) {
    io_wait();
    reset_done =
        !(ohci_read32(hc, OHCI_REG_COMMAND_STATUS) & OHCI_CMD_HCR);
  }
  if (!reset_done) {
    hal_irq_restore(flags);
    return false;
  }

  // Keep the firmware's frame length calibration when it looks sane.
  uint32_t fi = interval & 0x3FFF;
  if (fi < OHCI_FRAME_INTERVAL - 64 || fi > OHCI_FRAME_INTERVAL + 64)
    fi = OHCI_FRAME_INTERVAL;
  uint32_t toggle =
      (ohci_read32(hc, OHCI_REG_FM_INTERVAL) & (1U << 31)) ^ (1U << 31);
  ohci_write32(hc, OHCI_REG_FM_INTERVAL,
               toggle | ((((fi - 210) * 6) / 7) << 16) | fi);
  ohci_write32(hc, OHCI_REG_PERIODIC_START, (fi * 9) / 10);
  ohci_write32(hc, OHCI_REG_HCCA, hc->hcca_phys);
  ohci_write32(hc, OHCI_REG_CONTROL_HEAD_ED, ohci_ed_phys(hc, OHCI_ED_CONTROL));
  ohci_write32(hc, OHCI_REG_CONTROL_CURRENT_ED, 0);
  ohci_write32(hc, OHCI_REG_BULK_HEAD_ED, 0);
  ohci_write32(hc, OHCI_REG_BULK_CURRENT_ED, 0);
  ohci_write32(hc, OHCI_REG_INTERRUPT_STATUS, OHCI_ALL_INTERRUPTS);
  ohci_write32(hc, OHCI_REG_CONTROL,
               keep | OHCI_CTRL_HCFS_OPERATIONAL | OHCI_CTRL_PLE);
  hal_irq_restore(flags);
  return true;
}

/* The handler walks every controller, so one registration per line is enough. */
static bool ohci_install_irq(struct ohci_controller *hc) {
  for (int i = 0; i < controller_count; i++)
    if (&controllers[i] != hc && controllers[i].irq_registered &&
        controllers[i].irq_line == hc->irq_line)
      return true;
  return irq_install_handler(hc->irq_line, ohci_irq_handler, 0x000F);
}

static bool ohci_probe_pci_device(struct pci_device *pci) {
  if (controller_count >= OHCI_MAX_CONTROLLERS)
    return false;

  uint64_t mmio_phys = pci->bar[0] & ~0xFULL;
  if (mmio_phys == 0)
    return false;

  struct ohci_controller *hc = &controllers[controller_count];
  memset(hc, 0, sizeof(*hc));
  spinlock_init(&hc->lock);
  hc->mmio_base = (uintptr_t)PHYS_TO_VIRT(mmio_phys);
  hc->irq_line = pci->irq_line;
  hc->pci_bus = pci->bus;
  hc->pci_slot = pci->slot;
  hc->pci_func = pci->func;
  hc->vendor_id = pci->vendor_id;
  hc->device_id = pci->device_id;

  /* Memory decode before the first register access, and bus mastering before
   * the controller runs: a refused DMA is an unrecoverable error.  INTx stays
   * off until the handler is ready. */
  uint16_t cmd = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  cmd |= (1 << 10) | 0x06;
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, cmd);

  // The controller BAR may be outside the physical span covered by the HHDM.
  vmm_map_page(vmm_get_active_pml4(), hc->mmio_base & ~(uintptr_t)0xFFF,
               mmio_phys & ~0xFFFULL, PAGE_FLAG_RW | PAGE_FLAG_PRESENT);

  uint32_t rev = ohci_read32(hc, OHCI_REG_REVISION);
  if (rev == 0xFFFFFFFF) {
    kprintf("[OHCI] %02x:%02x.%u does not respond\n", pci->bus, pci->slot,
            pci->func);
    return false;
  }

  if (!ohci_init_pools(hc)) {
    kprintf("%s", ("[OHCI] DMA allocation failed\n"));
    return false;
  }
  ohci_take_ownership(hc);
  if (!ohci_start(hc)) {
    kprintf("%s", ("[OHCI] Controller reset timed out\n"));
    return false;
  }

  uint32_t desc_a = ohci_read32(hc, OHCI_REG_RH_DESCRIPTOR_A);
  uint32_t ports = desc_a & OHCI_RHA_NDP_MASK;
  hc->num_ports = (uint8_t)(ports > OHCI_MAX_PORTS ? OHCI_MAX_PORTS : ports);

  hc->hcd.priv = hc;
  hc->hcd.name = "ohci";
  hc->hcd.control_device = ohci_hcd_control_device;
  hc->hcd.interrupt_open = ohci_hcd_interrupt_open;
  hc->hcd.interrupt_completed = ohci_hcd_interrupt_completed;
  hc->hcd.interrupt_resubmit = ohci_hcd_interrupt_resubmit;
  hc->hcd.interrupt_cancel = ohci_hcd_interrupt_cancel;

  /* The handler must be able to find this controller before its first
   * interrupt, or a level-triggered line would never be released.  Root hub
   * changes stay disabled: nothing handles hotplug, and some controllers hold
   * the line until the port change bits are cleared. */
  hc->present = true;
  controller_count++;
  hc->irq_registered = ohci_install_irq(hc);
  if (hc->irq_registered) {
    pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                       cmd & (uint16_t)~(1 << 10));
    ohci_write32(hc, OHCI_REG_INTERRUPT_ENABLE,
                 OHCI_INTR_MIE | OHCI_INTR_WDH | OHCI_INTR_UE);
  }

  // Global power covers ganged ports, port power the individually switched ones
  if (!(desc_a & OHCI_RHA_NPS)) {
    ohci_write32(hc, OHCI_REG_RH_STATUS, 1U << 16); // SetGlobalPower
    for (uint8_t i = 0; i < hc->num_ports; i++)
      ohci_write32(hc, OHCI_REG_RH_PORT_STATUS + i * 4, OHCI_PORT_PPS);
  }
  // Power-good time, then connection debounce (USB 2.0 TATTDB)
  usb_delay_ms(OHCI_RHA_POTPGT(desc_a) + 100);

  kprintf("[OK] ohci%d: PCI %02x:%02x.%u rev=0x%02X IRQ=%u%s ports=%u\n",
          controller_count - 1, hc->pci_bus, hc->pci_slot, hc->pci_func,
          rev & 0xFF, hc->irq_line,
          hc->irq_registered ? "" : " (not registered)", hc->num_ports);
  ohci_probe_ports(hc);
  return true;
}

// Public API

void ohci_init(void) {
  controller_count = 0;
  kprintf("%s", ("[OHCI] Initializing controllers...\n"));

  uint32_t pci_count = pci_get_device_count();
  for (uint32_t i = 0; i < pci_count; i++) {
    struct pci_device *dev = asc_pci_get_device(i);
    if (dev && dev->class_code == 0x0C && dev->subclass == 0x03 &&
        dev->prog_if == 0x10)
      ohci_probe_pci_device(dev);
  }
}

int ohci_get_controller_count(void) { return controller_count; }

struct ohci_controller *ohci_get_controller(int index) {
  if (index < 0 || index >= controller_count)
    return NULL;
  return &controllers[index];
}
