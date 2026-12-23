/*
 * UHCI (Universal Host Controller Interface) — USB 1.x Driver
 *
 * Schedule: every frame-list entry points at one of eight permanent QHs, one
 * per polling interval (128 ms down to 1 ms).  Each links to the next shorter
 * interval and the 1 ms QH links to the control QH.  An interrupt pipe is
 * inserted behind the QH of its interval, so adding or removing one never
 * touches the links of another.
 */

#include "uhci.h"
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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UHCI_CONTROL_TIMEOUT_MS 500
#define UHCI_ERROR_RUN_LIMIT 3   // Immediate retries before backing off
#define UHCI_ERROR_BACKOFF_MS 100
#define UHCI_STS_IRQ_MASK 0x1F // Every USBSTS bit except HCHalted

static struct uhci_controller controllers[UHCI_MAX_CONTROLLERS];
static int controller_count = 0;

// Register access.  scripts/tests/usb replaces it with a controller model.

#ifdef USB_HC_HOST_TEST
uint16_t uhci_read16(struct uhci_controller *hc, uint16_t reg);
void uhci_write16(struct uhci_controller *hc, uint16_t reg, uint16_t val);
void uhci_write32(struct uhci_controller *hc, uint16_t reg, uint32_t val);
#else
static inline uint16_t uhci_read16(struct uhci_controller *hc, uint16_t reg) {
  return inw(hc->io_base + reg);
}

static inline void uhci_write16(struct uhci_controller *hc, uint16_t reg,
                                uint16_t val) {
  outw(hc->io_base + reg, val);
}

static inline void uhci_write32(struct uhci_controller *hc, uint16_t reg,
                                uint32_t val) {
  outl(hc->io_base + reg, val);
}
#endif

static inline void uhci_mb(void) { asm volatile("mfence" ::: "memory"); }

/* Transfers are polled with interrupts masked, so keep answering the requests
 * other CPUs may be waiting on. */
static inline void uhci_poll_relax(void) {
  tlb_shootdown_poll();
  vfs_rcu_poll();
  hal_cpu_relax();
}

/* Wait for the next frame.  The controller holds no descriptor pointer across
 * a frame boundary, so memory unlinked before the call is free after it. */
static void uhci_wait_frame(struct uhci_controller *hc) {
  uint16_t start = uhci_read16(hc, UHCI_REG_FRNUM) & 0x7FF;
  uint64_t deadline = lapic_timer_get_ms() + 4;
  while (lapic_timer_get_ms() < deadline) {
    if ((uhci_read16(hc, UHCI_REG_FRNUM) & 0x7FF) != start ||
        (uhci_read16(hc, UHCI_REG_USBSTS) & UHCI_STS_HCH))
      return;
    uhci_poll_relax();
  }
}

// Schedule

static uint32_t uhci_qh_phys(struct uhci_controller *hc, int index) {
  return hc->qh_pool_phys + (uint32_t)(index * sizeof(struct uhci_qh));
}

static uint32_t uhci_td_phys(struct uhci_controller *hc, int index) {
  return hc->td_pool_phys + (uint32_t)(index * sizeof(struct uhci_td));
}

static bool uhci_init_pools(struct uhci_controller *hc) {
  uint64_t fl_phys, td_phys, qh_phys, buf_phys;

  hc->frame_list = (uint32_t *)dma_alloc_pages(1, &fl_phys);
  hc->td_pool = (struct uhci_td *)dma_alloc_pages(UHCI_TD_POOL_PAGES, &td_phys);
  hc->qh_pool = (struct uhci_qh *)dma_alloc_pages(1, &qh_phys);
  hc->transfer_buffer = dma_alloc_pages(1, &buf_phys);
  if (!hc->frame_list || !hc->td_pool || !hc->qh_pool || !hc->transfer_buffer)
    return false;

  hc->frame_list_phys = (uint32_t)fl_phys;
  hc->td_pool_phys = (uint32_t)td_phys;
  hc->qh_pool_phys = (uint32_t)qh_phys;
  hc->transfer_buffer_phys = (uint32_t)buf_phys;

  memset(hc->td_pool, 0, UHCI_TD_POOL_PAGES * 4096);
  memset(hc->transfer_buffer, 0, 4096);
  for (int i = 0; i < 256; i++) {
    hc->qh_pool[i].head = QH_LINK_TERMINATE;
    hc->qh_pool[i].element = QH_LINK_TERMINATE;
  }

  for (int level = 0; level < UHCI_SKEL_LEVELS; level++) {
    int next = level ? UHCI_QH_SKEL + level - 1 : UHCI_QH_CONTROL;
    hc->qh_pool[UHCI_QH_SKEL + level].head =
        uhci_qh_phys(hc, next) | QH_LINK_QH;
  }
  /* Frame i starts at the longest interval that divides it. */
  for (int i = 0; i < UHCI_FRAMES; i++) {
    int level = i ? __builtin_ctz((unsigned)i) : UHCI_SKEL_LEVELS - 1;
    if (level >= UHCI_SKEL_LEVELS)
      level = UHCI_SKEL_LEVELS - 1;
    hc->frame_list[i] = uhci_qh_phys(hc, UHCI_QH_SKEL + level) | TD_LINK_QH;
  }
  return true;
}

// Control transfers

/* Take a failed control transfer away from the controller.  It may still be
 * working on one TD, whose status and QH element it can write back once; the
 * second pass undoes that write. */
static void uhci_control_abort(struct uhci_controller *hc, int td_count) {
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < td_count; i++)
      hc->td_pool[i].status = 0;
    hc->qh_pool[UHCI_QH_CONTROL].element = QH_LINK_TERMINATE;
    uhci_mb();
    uhci_wait_frame(hc);
  }
}

static int uhci_control_locked(struct uhci_controller *hc,
                               struct usb_device *dev,
                               struct usb_control_request *req, void *data,
                               uint16_t len) {
  if (uhci_read16(hc, UHCI_REG_USBSTS) & UHCI_STS_HCH)
    return -1;

  uint16_t mps = usb_ep0_max_packet(dev);
  bool is_in = (req->request_type & 0x80) != 0;
  uint8_t *dma_data = (uint8_t *)hc->transfer_buffer + UHCI_CTRL_DATA_OFFSET;
  uint32_t data_phys = hc->transfer_buffer_phys + UHCI_CTRL_DATA_OFFSET;
  uint32_t flags = TD_STATUS_ACTIVE | TD_STATUS_C_ERR;
  if (usb_speed_is_low(dev->speed))
    flags |= TD_STATUS_LS;

  memcpy(hc->transfer_buffer, req, sizeof(*req));
  if (len && is_in)
    memset(dma_data, 0, len);
  else if (len && data)
    memcpy(dma_data, data, len);

  // One TD per packet: a TD never spans packets.
  struct uhci_td *tds = hc->td_pool;
  int count = 0;
  tds[count].token =
      TD_TOKEN(sizeof(*req), 0, 0, dev->address, TD_PID_SETUP);
  tds[count].buffer = hc->transfer_buffer_phys;
  tds[count++].status = flags;

  uint8_t toggle = 1;
  for (uint16_t off = 0; off < len;) {
    uint16_t chunk = (uint16_t)(len - off) < mps ? (uint16_t)(len - off) : mps;
    tds[count].token = TD_TOKEN(chunk, toggle, 0, dev->address,
                                is_in ? TD_PID_IN : TD_PID_OUT);
    tds[count].buffer = data_phys + off;
    // Stop the queue on a short packet; the loop below resumes at STATUS.
    tds[count++].status = flags | (is_in ? TD_STATUS_SPD : 0);
    toggle ^= 1;
    off += chunk;
  }

  int status_index = count;
  tds[count].token = TD_TOKEN(0, 1, 0, dev->address,
                              (len && is_in) ? TD_PID_OUT : TD_PID_IN);
  tds[count].buffer = 0;
  tds[count++].status = flags;

  for (int i = 0; i < status_index; i++)
    tds[i].link = uhci_td_phys(hc, i + 1) | TD_LINK_VF;
  tds[status_index].link = TD_LINK_TERMINATE;

  struct uhci_qh *qh = &hc->qh_pool[UHCI_QH_CONTROL];
  uhci_mb();
  qh->element = uhci_td_phys(hc, 0);
  uhci_mb();

  int current = 0;
  int actual = 0;
  bool failed = false;
  uint64_t deadline = lapic_timer_get_ms() + UHCI_CONTROL_TIMEOUT_MS;
  while (current < count) {
    uint32_t status = tds[current].status;
    if (status & TD_STATUS_ACTIVE) {
      if (lapic_timer_get_ms() >= deadline) {
        failed = true;
        break;
      }
      uhci_poll_relax();
      continue;
    }
    // Set on a STALL, babble, or once the retries run out, in any stage.
    if (status & TD_STATUS_HALTED) {
      failed = true;
      break;
    }
    if (current > 0 && current < status_index) {
      uint32_t moved = TD_ACT_LEN(status);
      actual += (int)moved;
      if (is_in && moved < TD_MAX_LEN(tds[current].token)) {
        current = status_index;
        qh->element = uhci_td_phys(hc, status_index);
        uhci_mb();
        continue;
      }
    }
    current++;
  }

  if (failed) {
    kprintf("[UHCI] control addr=%u req=%02X/%02X failed: stage %d/%d "
            "TD=0x%08X USBSTS=0x%04X\n",
            dev->address, req->request_type, req->request, current,
            status_index, (unsigned)tds[current].status,
            uhci_read16(hc, UHCI_REG_USBSTS));
    uhci_control_abort(hc, count);
    return -2;
  }

  /* The controller retires the TD first and advances the QH after it.  Wait
   * for that write, or it could land on top of the next transfer. */
  deadline = lapic_timer_get_ms() + 4;
  while (!(qh->element & QH_LINK_TERMINATE)) {
    if (lapic_timer_get_ms() >= deadline) {
      uhci_control_abort(hc, count);
      break;
    }
    uhci_poll_relax();
  }

  if (data && len && is_in)
    memcpy(data, dma_data, len);
  return actual > len ? len : actual;
}

static int uhci_hcd_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                                   struct usb_control_request *req, void *data,
                                   uint16_t len) {
  if (!hcd || !dev || !req || len > UHCI_CTRL_MAX_DATA)
    return -1;
  struct uhci_controller *hc = (struct uhci_controller *)hcd->priv;
  spinlock_acquire(&hc->lock);
  int result = uhci_control_locked(hc, dev, req, data, len);
  spinlock_release(&hc->lock);
  return result;
}

// Interrupt pipes

static void uhci_int_arm(struct uhci_int_pipe *pipe) {
  struct usb_device *dev = pipe->usb_pipe.dev;
  uint32_t status = TD_STATUS_ACTIVE | TD_STATUS_IOC | TD_STATUS_C_ERR;
  if (usb_speed_is_low(dev->speed))
    status |= TD_STATUS_LS;

  pipe->retry_pending = false;
  /* After an error the QH still points at this TD, so Active goes last. */
  pipe->td->link = TD_LINK_TERMINATE;
  pipe->td->token =
      TD_TOKEN(pipe->usb_pipe.buffer_len, pipe->toggle,
               pipe->usb_pipe.endpoint & 0x0F, dev->address, TD_PID_IN);
  pipe->td->buffer = (uint32_t)pipe->usb_pipe.buffer_phys;
  uhci_mb();
  pipe->td->status = status;
  uhci_mb();
  pipe->qh->element = pipe->td_phys;
  uhci_mb();
}

static struct usb_interrupt_pipe *uhci_hcd_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer, uint64_t buffer_phys) {
  if (!hcd || !dev || !(endpoint & 0x80U) || !max_packet || max_packet > 64 ||
      !buffer || !buffer_phys || buffer_phys >= 0x100000000ULL)
    return NULL;
  struct uhci_controller *hc = (struct uhci_controller *)hcd->priv;

  spinlock_acquire(&hc->lock);
  int index = 0;
  while (index < UHCI_MAX_INT_PIPES && hc->int_pipes[index].active)
    index++;
  if (index == UHCI_MAX_INT_PIPES) {
    spinlock_release(&hc->lock);
    return NULL;
  }

  struct uhci_int_pipe *pipe = &hc->int_pipes[index];
  memset(pipe, 0, sizeof(*pipe));
  pipe->hc = hc;
  pipe->td = &hc->td_pool[UHCI_TD_INT + index];
  pipe->td_phys = uhci_td_phys(hc, UHCI_TD_INT + index);
  pipe->qh = &hc->qh_pool[UHCI_QH_INT + index];
  pipe->qh_phys = uhci_qh_phys(hc, UHCI_QH_INT + index);
  // Round down: poll at least as often as the device asks.
  if (interval == 0)
    interval = 8;
  while (pipe->level + 1 < UHCI_SKEL_LEVELS &&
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
  uhci_int_arm(pipe);

  struct uhci_qh *skel = &hc->qh_pool[UHCI_QH_SKEL + pipe->level];
  pipe->qh->head = skel->head;
  uhci_mb();
  skel->head = pipe->qh_phys | QH_LINK_QH;
  uhci_mb();
  spinlock_release(&hc->lock);

  kprintf("[UHCI] Interrupt IN pipe: addr=%u ep=%u mps=%u interval=%ums\n",
          dev->address, endpoint & 0x0F, max_packet, 1U << pipe->level);
  return &pipe->usb_pipe;
}

/* True only when a report with data arrived.  Errors and empty packets are
 * handled here, so a caller never decodes a buffer the device did not fill. */
static bool uhci_hcd_interrupt_completed(struct usb_hcd *hcd,
                                         struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  struct uhci_int_pipe *pipe = (struct uhci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return false;
  if (pipe->retry_pending) {
    if (lapic_timer_get_ms() >= pipe->retry_at_ms)
      uhci_int_arm(pipe);
    return false;
  }

  uint32_t status = pipe->td->status;
  if (status & TD_STATUS_ACTIVE)
    return false;

  if (status & TD_STATUS_HALTED) {
    // No packet was accepted, so the toggle stays as it is.
    usb_pipe->errors++;
    usb_pipe->last_completion = 1;
    if (pipe->error_run < UHCI_ERROR_RUN_LIMIT) {
      pipe->error_run++;
      uhci_int_arm(pipe);
    } else {
      usb_pipe->failing = true;
      pipe->retry_pending = true;
      pipe->retry_at_ms = lapic_timer_get_ms() + UHCI_ERROR_BACKOFF_MS;
    }
    return false;
  }

  /* The QH is advanced after the TD is retired.  Rearming before that write
   * would lose the new TD. */
  if (!(pipe->qh->element & QH_LINK_TERMINATE))
    return false;

  pipe->error_run = 0;
  usb_pipe->failing = false;
  usb_pipe->last_completion = 0;
  usb_pipe->actual_length = (uint16_t)TD_ACT_LEN(status);
  if (usb_pipe->actual_length == 0) {
    usb_pipe->zero_length++;
    pipe->toggle ^= 1;
    uhci_int_arm(pipe);
    return false;
  }
  return true;
}

static int uhci_hcd_interrupt_resubmit(struct usb_hcd *hcd,
                                       struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  struct uhci_int_pipe *pipe = (struct uhci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return -1;
  pipe->toggle ^= 1;
  uhci_int_arm(pipe);
  return 0;
}

static void uhci_hcd_interrupt_cancel(struct usb_hcd *hcd,
                                      struct usb_interrupt_pipe *usb_pipe) {
  struct uhci_controller *hc = (struct uhci_controller *)hcd->priv;
  struct uhci_int_pipe *pipe = (struct uhci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return;

  spinlock_acquire(&hc->lock);
  struct uhci_qh *prev = &hc->qh_pool[UHCI_QH_SKEL + pipe->level];
  while (!(prev->head & QH_LINK_TERMINATE)) {
    if ((prev->head & ~0xFU) == pipe->qh_phys) {
      prev->head = pipe->qh->head;
      break;
    }
    prev = &hc->qh_pool[((prev->head & ~0xFU) - hc->qh_pool_phys) /
                        sizeof(struct uhci_qh)];
  }
  uhci_mb();
  uhci_wait_frame(hc);
  pipe->td->status = 0;
  pipe->qh->element = QH_LINK_TERMINATE;
  pipe->active = false;
  usb_pipe->active = false;
  spinlock_release(&hc->lock);
}

// IRQ handler

static void uhci_irq_handler(struct registers *regs) {
  (void)regs;
  for (int i = 0; i < controller_count; i++) {
    struct uhci_controller *hc = &controllers[i];
    if (!hc->present)
      continue;

    uint16_t sts = uhci_read16(hc, UHCI_REG_USBSTS);
    if (sts == 0xFFFF || !(sts & UHCI_STS_IRQ_MASK))
      continue;

    uhci_write16(hc, UHCI_REG_USBSTS, sts & UHCI_STS_IRQ_MASK);
    hc->interrupts++;

    if (sts & (UHCI_STS_HSE | UHCI_STS_HCPE))
      kprintf("[UHCI] Fatal status 0x%04X, controller stopped\n", sts);

    if (sts & (UHCI_STS_USBINT | UHCI_STS_ERROR)) {
      usb_kbd_poll();
      usb_mouse_poll();
    }
  }
}

// Controller reset

static bool uhci_reset_controller(struct uhci_controller *hc) {
  uhci_write16(hc, UHCI_REG_USBINTR, 0);
  uhci_write16(hc, UHCI_REG_USBCMD, 0);
  uhci_write16(hc, UHCI_REG_USBCMD, UHCI_CMD_HCRESET);
  uint64_t deadline = lapic_timer_get_ms() + 10;
  while (uhci_read16(hc, UHCI_REG_USBCMD) & UHCI_CMD_HCRESET) {
    if (lapic_timer_get_ms() >= deadline) {
      kprintf("%s", ("[UHCI] Controller reset timed out\n"));
      return false;
    }
    hal_cpu_relax();
  }
  uhci_write16(hc, UHCI_REG_USBINTR, 0);
  uhci_write16(hc, UHCI_REG_USBCMD, 0);
  uhci_write16(hc, UHCI_REG_USBSTS, UHCI_STS_IRQ_MASK);
  return true;
}

// Root hub

// UHCI spec says ports start at offset 0x10 and each is 2 bytes.
// We probe up to 8 ports; a non-existent port reads as 0xFFFF or has
// reserved bits set that real ports never show.
static uint8_t uhci_detect_ports(struct uhci_controller *hc) {
  uint8_t count = 0;
  for (int i = 0; i < 8; i++) {
    uint16_t portsc = uhci_read16(hc, UHCI_REG_PORTSC1 + (i * 2));
    // Bit 7 is always read as 1 on real UHCI ports
    if (!(portsc & (1 << 7)))
      break;
    // Bits 13-15 must be 0 on a valid port
    if (portsc & 0xE000)
      break;
    count++;
  }
  return count ? count : 2; // Default to 2 if detection fails
}

/* Read-modify-write that does not acknowledge change bits by accident. */
static void uhci_port_update(struct uhci_controller *hc, uint16_t reg,
                             uint16_t clear, uint16_t set) {
  uint16_t portsc = uhci_read16(hc, reg);
  portsc &= (uint16_t)~(UHCI_PORT_CSC | UHCI_PORT_PEC | clear);
  uhci_write16(hc, reg, portsc | set);
}

static bool uhci_reset_port(struct uhci_controller *hc, uint8_t port) {
  uint16_t reg = UHCI_REG_PORTSC1 + (port * 2);

  uhci_port_update(hc, reg, 0, UHCI_PORT_PR);
  usb_delay_ms(50);
  uhci_port_update(hc, reg, UHCI_PORT_PR, 0);
  for (int i = 0; i < 10; i++)
    io_wait();

  /* Software enables the port, and at once: an idle device would suspend.
   * Reset recovery is waited for in usb_enumerate_device(). */
  uint64_t deadline = lapic_timer_get_ms() + 20;
  while (lapic_timer_get_ms() < deadline) {
    uhci_port_update(hc, reg, 0, UHCI_PORT_CSC | UHCI_PORT_PEC);
    uhci_port_update(hc, reg, 0, UHCI_PORT_PE);
    usb_delay_ms(1);
    uint16_t portsc = uhci_read16(hc, reg);
    if (!(portsc & UHCI_PORT_CCS))
      return false;
    if (portsc & UHCI_PORT_PE)
      return true;
  }
  return false;
}

static void uhci_probe_ports(struct uhci_controller *hc) {
  for (uint8_t i = 0; i < hc->num_ports; i++) {
    uint16_t reg = UHCI_REG_PORTSC1 + (i * 2);
    if (!(uhci_read16(hc, reg) & UHCI_PORT_CCS))
      continue;

    if (!uhci_reset_port(hc, i)) {
      kprintf("[UHCI] Port %u did not enable (PORTSC=0x%04X)\n", i + 1,
              uhci_read16(hc, reg));
      continue;
    }
    bool low_speed = (uhci_read16(hc, reg) & UHCI_PORT_LSDA) != 0;
    usb_device_discovered(&hc->hcd, i,
                          low_speed ? USB_SPEED_LOW : USB_SPEED_FULL);
  }
}

// PCI Discovery

/* The handler walks every controller, so one registration per line is enough. */
static bool uhci_install_irq(struct uhci_controller *hc) {
  for (int i = 0; i < controller_count; i++)
    if (&controllers[i] != hc && controllers[i].irq_registered &&
        controllers[i].irq_line == hc->irq_line)
      return true;
  return irq_install_handler(hc->irq_line, uhci_irq_handler, 0x000F);
}

static bool uhci_probe_pci_device(struct pci_device *pci) {
  if (controller_count >= UHCI_MAX_CONTROLLERS)
    return false;

  // UHCI uses I/O space — find the first BAR with bit 0 set (I/O indicator)
  uint16_t io_base = 0;
  for (int i = 0; i < 6; i++) {
    if ((pci->bar[i] & 0x01) && (pci->bar[i] & ~0x03) != 0) {
      io_base = (uint16_t)(pci->bar[i] & ~0x03);
      break;
    }
  }
  if (io_base == 0) {
    kprintf("[UHCI] No I/O BAR found for controller at %02x:%02x.%u\n",
            pci->bus, pci->slot, pci->func);
    return false;
  }

  struct uhci_controller *hc = &controllers[controller_count];
  memset(hc, 0, sizeof(*hc));
  spinlock_init(&hc->lock);
  hc->io_base = io_base;
  hc->irq_line = pci->irq_line;
  hc->pci_bus = pci->bus;
  hc->pci_slot = pci->slot;
  hc->pci_func = pci->func;
  hc->vendor_id = pci->vendor_id;
  hc->device_id = pci->device_id;

  // I/O decode and bus mastering on; INTx stays off until the handler is ready
  uint16_t cmd = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  cmd |= (1 << 10) | 0x05;
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, cmd);

  if (!uhci_reset_controller(hc))
    return false;
  if (!uhci_init_pools(hc)) {
    kprintf("%s", ("[UHCI] DMA allocation failed\n"));
    return false;
  }
  hc->num_ports = uhci_detect_ports(hc);

  hc->hcd.priv = hc;
  hc->hcd.name = "uhci";
  hc->hcd.control_device = uhci_hcd_control_device;
  hc->hcd.interrupt_open = uhci_hcd_interrupt_open;
  hc->hcd.interrupt_completed = uhci_hcd_interrupt_completed;
  hc->hcd.interrupt_resubmit = uhci_hcd_interrupt_resubmit;
  hc->hcd.interrupt_cancel = uhci_hcd_interrupt_cancel;

  uhci_write32(hc, UHCI_REG_FLBASEADD, hc->frame_list_phys);
  uhci_write16(hc, UHCI_REG_FRNUM, 0);

  /* The handler must be able to find this controller before its first
   * interrupt, or a level-triggered line would never be released. */
  hc->present = true;
  controller_count++;
  hc->irq_registered = uhci_install_irq(hc);
  if (hc->irq_registered) {
    /* The trap-clear write in uhci_init() also turned PIRQ routing off, and
     * without it Intel controllers never raise a PCI interrupt. */
    pci_config_write16(pci->bus, pci->slot, pci->func, UHCI_PCI_LEGSUP,
                       UHCI_LEGSUP_PIRQ);
    pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                       cmd & (uint16_t)~(1 << 10));
    uhci_write16(hc, UHCI_REG_USBINTR,
                 UHCI_INTR_TIMEOUT | UHCI_INTR_RESUME | UHCI_INTR_IOC |
                     UHCI_INTR_SP);
  }
  uhci_write16(hc, UHCI_REG_USBCMD,
               UHCI_CMD_RS | UHCI_CMD_CF | UHCI_CMD_MAXP);
  return true;
}

// Public API

void uhci_init(void) {
  controller_count = 0;
  kprintf("%s", ("[INFO] Searching for UHCI (USB 1.x) controllers...\n"));

  // First pass: disable PCI INTx for the companion controllers.  They can
  // assert level-triggered interrupts on shared IRQ lines before their drivers
  // are ready.  EHCI (0x20) and xHCI (0x30) are managed by their own drivers.
  uint32_t pci_count = pci_get_device_count();
  for (uint32_t i = 0; i < pci_count; i++) {
    struct pci_device *dev = asc_pci_get_device(i);
    if (!dev || dev->class_code != PCI_CLASS_SERIAL_BUS ||
        dev->subclass != PCI_SUBCLASS_USB || dev->prog_if == 0x20 ||
        dev->prog_if == 0x30)
      continue;

    uint32_t cmd = pci_config_read32(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= (1 << 10); // PCI Command: Interrupt Disable
    if (dev->prog_if != PCI_PROGIF_UHCI && dev->prog_if != PCI_PROGIF_OHCI) {
      cmd &= ~(0x07); // No driver: clear Master, Memory, I/O
      kprintf("[USB] Electrically disabled unknown controller at %02x:%02x.%u\n",
              dev->bus, dev->slot, dev->func);
    }
    pci_config_write32(dev->bus, dev->slot, dev->func, 0x04, cmd);

    // Stop the BIOS from trapping UHCI accesses with SMIs.
    if (dev->prog_if == PCI_PROGIF_UHCI)
      pci_config_write16(dev->bus, dev->slot, dev->func, UHCI_PCI_LEGSUP,
                         UHCI_LEGSUP_CLEAR);
  }

  for (uint32_t i = 0; i < pci_count; i++) {
    struct pci_device *dev = asc_pci_get_device(i);
    if (dev && dev->class_code == PCI_CLASS_SERIAL_BUS &&
        dev->subclass == PCI_SUBCLASS_USB && dev->prog_if == PCI_PROGIF_UHCI)
      uhci_probe_pci_device(dev);
  }

  if (controller_count == 0) {
    kprintf("%s", ("[WARN] No UHCI controllers found.\n"));
    return;
  }

  usb_init();
  // Connection debounce (USB 2.0 TATTDB) after the resets and EHCI handoff.
  usb_delay_ms(100);

  for (int i = 0; i < controller_count; i++) {
    struct uhci_controller *hc = &controllers[i];
    kprintf("[OK] uhci%d: PCI %02x:%02x.%u IO=0x%04X IRQ=%u%s ports=%u\n", i,
            hc->pci_bus, hc->pci_slot, hc->pci_func, hc->io_base, hc->irq_line,
            hc->irq_registered ? "" : " (not registered)", hc->num_ports);
    uhci_probe_ports(hc);
  }
}

int uhci_get_controller_count(void) { return controller_count; }

struct uhci_controller *uhci_get_controller(int index) {
  if (index < 0 || index >= controller_count)
    return NULL;
  return &controllers[index];
}
