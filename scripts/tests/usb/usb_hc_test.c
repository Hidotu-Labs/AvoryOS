/* Host tests for the UHCI and OHCI drivers.  The driver source is included
 * whole; its register accessors reach a model that walks the real schedule in
 * memory.  Unlike QEMU, the device model enforces what hardware enforces: one
 * packet per TD (UHCI), the ED packet size (OHCI) and the data toggle.  It
 * also delays the controller's QH/ED write-back until after the TD's. */
#ifdef TEST_uhci
#include "../../../kernel/src/drivers/usb/uhci.c"
#else
#include "../../../kernel/src/drivers/usb/ohci.c"
#endif
#include "smp/smp.h"

extern int printf(const char *, ...);
extern void exit(int) __attribute__((noreturn));
extern void *mmap(void *, size_t, int, int, int, long);

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                      \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- kernel services ---- */
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) { (void)s; }
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
void hal_cpu_relax(void) {}
void hal_io_wait(void) {}
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) {}
void lockdiag_spin_end(const void *l) {}
void kprintf(const char *f, ...) {}
void usb_init(void) {}
bool usb_speed_is_low(enum usb_speed s) { return s == USB_SPEED_LOW; }
uint64_t pmm_get_hhdm_offset(void) { return 0; }
uint64_t *vmm_get_active_pml4(void) { return 0; }

bool vmm_map_page(uint64_t *pml4, uint64_t virtual_addr, uint64_t physical_addr,
                  uint64_t flags) { return 1; }

static uint8_t *low; /* DMA memory below 4 GB: physical == virtual */
static size_t low_used;
void *dma_alloc_pages(size_t n, uint64_t *phys) {
  void *p = low + low_used;
  low_used += n * 4096;
  *phys = (uint64_t)p;
  return p;
}
void *dma_alloc_page(uint64_t *phys) { return dma_alloc_pages(1, phys); }

static uint16_t pci_cmd = 0, legsup = 0x2000;
static struct pci_device pdev;
uint32_t pci_get_device_count(void) { return 1; }
struct pci_device *asc_pci_get_device(uint32_t i) { return &pdev; }
uint16_t pci_config_read16(uint8_t b, uint8_t s, uint8_t f, uint16_t r) {
  return pci_cmd;
}
uint32_t pci_config_read32(uint8_t b, uint8_t s, uint8_t f, uint16_t r) {
  return pci_cmd;
}
void pci_config_write16(uint8_t b, uint8_t s, uint8_t f, uint16_t r,
                        uint16_t v) {
  if (r == 4)
    pci_cmd = v;
  else if (r == 0xC0)
    legsup = v;
}
void pci_config_write32(uint8_t b, uint8_t s, uint8_t f, uint16_t r,
                        uint32_t v) {
  pci_config_write16(b, s, f, r, (uint16_t)v);
}
static isr_t handler;
static int handlers;
bool irq_install_handler(uint8_t n, isr_t h, uint16_t f) {
  handler = h;
  handlers++;
  return true;
}

/* ---- device model ---- */
struct ep {
  uint8_t toggle;
  uint8_t report[64];
  int report_len; /* -1: nothing to send (NAK) */
};
static struct {
  uint8_t addr, mps;
  bool gone, stall_status, nak_control;
  int stage; /* 0 idle, 1 data, 2 status */
  uint8_t setup[8], in[4096], out[4096];
  int want, pos, toggle;
  int have; /* bytes the device returns at most; 0: all */
  struct ep ep[4];
} dev;

enum { ACK, NAK, STALL, NONE, BABBLE };

/* One transaction.  *moved is the packet length. */
static int transact(int addr, int ep, int pid, int toggle, uint8_t *buf,
                    int max, int *moved) {
  *moved = 0;
  if (dev.gone || addr != dev.addr)
    return NONE;
  if (ep) {
    struct ep *e = &dev.ep[ep];
    CHECK(pid == 0x69);
    if (e->report_len < 0)
      return NAK;
    if (e->report_len > max)
      return BABBLE;
    CHECK(toggle == e->toggle); /* a mismatch would lose the report */
    memcpy(buf, e->report, e->report_len);
    *moved = e->report_len;
    e->toggle ^= 1;
    e->report_len = -1;
    return ACK;
  }
  if (pid == 0x2D) {
    CHECK(max == 8 && toggle == 0);
    memcpy(dev.setup, buf, 8);
    dev.want = dev.setup[6] | dev.setup[7] << 8;
    dev.pos = 0;
    dev.toggle = 1;
    dev.stage = 1;
    *moved = 8;
    return ACK;
  }
  if (dev.nak_control)
    return NAK;
  bool in = dev.setup[0] & 0x80;
  bool status = dev.want == 0 || pid != (in ? 0x69 : 0xE1);
  if (status) {
    CHECK(toggle == 1);
    CHECK(pid == ((dev.want && in) ? 0xE1 : 0x69));
    if (dev.stall_status)
      return STALL;
    dev.stage = 2;
    return ACK;
  }
  CHECK(toggle == dev.toggle);
  dev.toggle ^= 1;
  if (in) {
    int n = (dev.have && dev.have < dev.want ? dev.have : dev.want) - dev.pos;
    if (n > dev.mps)
      n = dev.mps;
    if (n > max)
      return BABBLE;
    memcpy(buf, dev.in + dev.pos, n);
    dev.pos += n;
    *moved = n;
  } else {
    CHECK(max <= dev.mps);
    memcpy(dev.out + dev.pos, buf, max);
    dev.pos += max;
    *moved = max;
  }
  return ACK;
}

static uint64_t now_ms, ticks;
static uint32_t frame;
static bool irq_wanted;
static void run_frame(void);
/* Write-backs still owed by the controller. */
static struct { volatile uint32_t *where; uint32_t value; } late[32];
static int late_count;
static bool is_late(volatile uint32_t *where) {
  for (int i = 0; i < late_count; i++)
    if (late[i].where == where)
      return true;
  return false;
}
static void write_later(volatile uint32_t *where, uint32_t value) {
  CHECK(late_count < 32);
  late[late_count].where = where;
  late[late_count++].value = value;
}

/* Time advances only when the driver looks at the clock.  The late write-back
 * lands between two looks, where a racy driver would already have moved on. */
uint64_t lapic_timer_get_ms(void) {
  ticks++;
  if (late_count) {
    for (int i = 0; i < late_count; i++)
      *late[i].where = late[i].value;
    late_count = 0;
  } else if (ticks % 4 == 0) {
    now_ms++;
    run_frame();
  }
  return now_ms;
}
void usb_delay_ms(uint64_t ms) {
  uint64_t end = lapic_timer_get_ms() + ms;
  while (lapic_timer_get_ms() < end)
    ;
}
uint16_t usb_ep0_max_packet(const struct usb_device *d) {
  return usb_speed_is_low(d->speed) ? 8 : d->desc.max_packet_size;
}

#ifdef TEST_uhci
/* ---- UHCI model ---- */
static uint16_t reg_cmd, reg_sts = 0x20, reg_intr, port = 0x0083 | 0x100;
static uint32_t reg_fl;
static bool reset_seen;

uint16_t uhci_read16(struct uhci_controller *hc, uint16_t r) {
  switch (r) {
  case 0: return reg_cmd;
  case 2: return reg_sts;
  case 4: return reg_intr;
  case 6: return frame & 0x7FF;
  case 0x10: return port;
  }
  return 0xFFFF;
}
void uhci_write16(struct uhci_controller *hc, uint16_t r, uint16_t v) {
  switch (r) {
  case 0:
    if (v & 2) {
      reset_seen = true;
      reg_intr = 0;
      v = 0;
    }
    reg_cmd = v;
    reg_sts = (reg_sts & ~0x20) | ((v & 1) ? 0 : 0x20);
    break;
  case 2: reg_sts &= ~(v & 0x1F); break;
  case 4: reg_intr = v; break;
  case 0x10:
    if (v & UHCI_PORT_PR)
      port &= ~UHCI_PORT_PE;
    port &= ~(v & (UHCI_PORT_CSC | UHCI_PORT_PEC));
    port = (port & ~(UHCI_PORT_PR | UHCI_PORT_PE)) | (v & UHCI_PORT_PR) |
           ((v & UHCI_PORT_PR) ? 0 : (v & UHCI_PORT_PE));
    break;
  }
}
void uhci_write32(struct uhci_controller *hc, uint16_t r, uint32_t v) {
  reg_fl = v;
}
static void run_frame(void) {
  if (!(reg_cmd & 1))
    return;
  uint32_t link = ((uint32_t *)(uintptr_t)reg_fl)[frame++ & 1023];
  irq_wanted = false;
  int budget = 60, hops = 0;
  while (!(link & 1)) {
    CHECK(++hops < 64); /* a loop in the schedule */
    CHECK(link & 2);
    struct uhci_qh *qh = (void *)(uintptr_t)(link & ~15U);
    while (!(qh->element & 1) && budget-- > 0) {
      struct uhci_td *td = (void *)(uintptr_t)(qh->element & ~15U);
      if (!(td->status & TD_STATUS_ACTIVE))
        break;
      int max = TD_MAX_LEN(td->token), moved;
      CHECK(!!(td->status & TD_STATUS_LS) == !!(port & 0x100));
      int pid = td->token & 0xFF;
      int r = transact((td->token >> 8) & 0x7F, (td->token >> 15) & 15, pid,
                       (td->token >> 19) & 1, (void *)(uintptr_t)td->buffer,
                       max, &moved);
      if (r == NAK)
        break;
      uint32_t st = td->status & ~(TD_STATUS_ACTIVE | 0x7FFU);
      if (td->status & TD_STATUS_IOC)
        irq_wanted = true;
      if (r != ACK) {
        td->status = st | TD_STATUS_HALTED | 0x7FF;
        break;
      }
      bool shrt = pid == 0x69 && moved < max;
      bool spd = td->status & TD_STATUS_SPD;
      uint32_t next = td->link;
      td->status = st | ((moved - 1) & 0x7FF);
      if (shrt && spd)
        break;
      if (next & 1) { /* end of queue: the QH write arrives later */
        write_later(&qh->element, next);
        break;
      }
      qh->element = next;
    }
    link = qh->head;
  }
  if (irq_wanted)
    reg_sts |= 1;
}
#define INIT uhci_init
#define HC uhci_get_controller(0)
#else
/* ---- OHCI model ---- */
static uint32_t ctl = 0x100, cmdst, ints, inte, hcca, chead, ccur, fmint = 0x2EDF,
                portst = 1 | 1 << 9, mode = 0x01000101; /* per-port power */
static bool handed, hcr;

uint32_t ohci_read32(struct ohci_controller *hc, uint16_t r) {
  switch (r) {
  case 0x00: return 0x10;
  case 0x04: return ctl;
  case 0x08: return cmdst;
  case 0x0C: return ints;
  case 0x10: return inte;
  case 0x34: return fmint;
  case 0x3C: return frame & 0xFFFF;
  case 0x48: return mode;
  case 0x54: return (portst & (1 << 8)) ? portst : (portst & ~1U);
  }
  return 0;
}
void ohci_write32(struct ohci_controller *hc, uint16_t r, uint32_t v) {
  CHECK((pci_cmd & 6) == 6);
  switch (r) {
  case 0x04: ctl = v; break;
  case 0x08:
    if (v & OHCI_CMD_OCR) {
      handed = true;
      ctl &= ~OHCI_CTRL_IR;
    }
    if (v & OHCI_CMD_HCR) {
      hcr = true;
      ctl = OHCI_CTRL_HCFS_SUSPEND;
      inte = ints = 0;
      break;
    }
    cmdst |= v & 2;
    break;
  case 0x0C: ints &= ~v; break;
  case 0x10: inte |= v; break;
  case 0x14: inte &= ~v; break;
  case 0x18: hcca = v; break;
  case 0x20: chead = v; break;
  case 0x24: ccur = v; break;
  case 0x34: fmint = v; break;
  case 0x54:
    if (v & (1 << 8)) portst |= 1 << 8;
    if (v & (1 << 4)) portst |= 1 << 20 | 2;
    if (v & (1 << 1)) portst |= 2;
    portst &= ~(v & 0x1F0000);
    break;
  }
}
static void run_ed(struct ohci_ed *ed) {
  int budget = 60;
  while (budget-- > 0 && !is_late(&ed->head_p)) {
    if ((ed->control & OHCI_ED_SKIP) || (ed->head_p & 1) ||
        (ed->head_p & ~15U) == (ed->tail_p & ~15U))
      return;
    struct ohci_td *td = (void *)(uintptr_t)(ed->head_p & ~15U);
    int mps = (ed->control >> 16) & 0x7FF;
    int carry = (ed->head_p >> 1) & 1;
    CHECK(!!(ed->control & OHCI_ED_SPEED_LOW) == !!(portst & (1 << 9)));
    int dir = (ed->control >> 11) & 3;
    if (dir == 0 || dir == 3)
      dir = (td->control >> 19) & 3;
    int pid = dir == 0 ? 0x2D : dir == 1 ? 0xE1 : 0x69;
    /* T: the MSB (bit 25) selects the TD's own toggle */
    int toggle = (td->control & (1 << 25)) ? (td->control >> 24) & 1 : carry;
    int left = td->buffer_p ? (int)(td->buffer_end - td->buffer_p + 1) : 0;
    int max = left < mps ? left : mps, moved;
    int r = transact(ed->control & 0x7F, (ed->control >> 7) & 15, pid, toggle,
                     (void *)(uintptr_t)td->buffer_p, max, &moved);
    if (r == NAK)
      return;
    int cc = r == ACK ? 0 : r == STALL ? 4 : r == NONE ? 5 : 8;
    bool done = cc != 0;
    if (!cc) {
      carry = !toggle;
      if (moved == left) {
        td->buffer_p = 0;
        done = true;
      } else {
        td->buffer_p += moved;
        if (moved < mps) { /* short packet */
          done = true;
          if (!(td->control & OHCI_TD_ROUNDING))
            cc = 9;
        } else /* toggle continues from the TD */
          td->control = (td->control & ~(3 << 24)) | (2 | carry) << 24;
      }
    }
    if (!done)
      continue;
    uint32_t next = td->next_td;
    td->control = (td->control & 0x0FFFFFFF) | (uint32_t)cc << 28;
    if (((td->control >> 21) & 7) != 7)
      irq_wanted = true;
    td->next_td = 0xDEAD0; /* the done queue reuses this field */
    uint32_t head = (next & ~15U) | carry << 1 | (cc ? 1 : 0);
    if (next == (ed->tail_p & ~15U) || cc)
      write_later(&ed->head_p, head);
    else
      ed->head_p = head;
  }
}
static void run_frame(void) {
  if ((ctl & 0xC0) != 0x80)
    return;
  irq_wanted = false;
  int slot = frame++ & 31, hops = 0;
  if (ctl & OHCI_CTRL_PLE)
    for (uint32_t e = ((struct ohci_hcca *)(uintptr_t)hcca)->interrupt_table[slot];
         e; e = ((struct ohci_ed *)(uintptr_t)e)->next_ed) {
      CHECK(++hops < 64);
      run_ed((void *)(uintptr_t)e);
    }
  if ((ctl & OHCI_CTRL_CLE) && (cmdst & 2) && chead)
    run_ed((void *)(uintptr_t)chead);
  if (irq_wanted)
    ints |= OHCI_INTR_WDH;
}
#define INIT ohci_init
#define HC ohci_get_controller(0)
#endif

/* ---- tests ---- */
static struct usb_device udev;
static int found;
static enum usb_speed found_speed;
void usb_device_discovered(struct usb_hcd *h, uint8_t p, enum usb_speed s) {
  found++;
  found_speed = s;
}
static int polls;
void usb_kbd_poll(void) { polls++; }
void usb_mouse_poll(void) {}

static int control(uint8_t type, uint8_t request, void *data, uint16_t len) {
  struct usb_control_request r = {type, request, 0, 0, len};
  return HC->hcd.control_device(&HC->hcd, &udev, &r, data, len);
}

static bool wait_report(struct usb_interrupt_pipe *p, int ms) {
  uint64_t end = now_ms + ms;
  while (now_ms < end) {
    if (HC->hcd.interrupt_completed(&HC->hcd, p))
      return true;
    lapic_timer_get_ms();
  }
  return false;
}

static void send(int ep, int len, uint8_t seed) {
  for (int i = 0; i < len; i++)
    dev.ep[ep].report[i] = seed + i;
  dev.ep[ep].report_len = len;
}

static void test_control(int mps) {
  static uint8_t buf[4096];
  static const int sizes[] = {1, 8, 9, 18, 59, 64, 65, 255, 256, 1024, 4032};
  dev.mps = mps;
  udev.desc.max_packet_size = mps;
  for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
    int n = sizes[i];
    for (int j = 0; j < n; j++)
      dev.in[j] = (uint8_t)(j * 7 + n);
    memset(buf, 0xAA, sizeof(buf));
    CHECK(control(0x80, 6, buf, n) == n);
    CHECK(dev.stage == 2 && !memcmp(buf, dev.in, n) && buf[n] == 0xAA);
    for (int j = 0; j < n; j++)
      buf[j] = (uint8_t)(j * 5 + n);
    CHECK(control(0x21, 9, buf, n) == n);
    CHECK(dev.stage == 2 && dev.pos == n && !memcmp(buf, dev.out, n));
  }
  CHECK(control(0, 9, 0, 0) == 0 && dev.stage == 2);
  CHECK(control(0x80, 6, buf, 4033) < 0);
}

int main(void) {
  low = mmap(0, 1 << 20, 3, 0x62, -1, 0); /* PRIVATE|ANONYMOUS|32BIT */
  CHECK((uint64_t)low < 0xFFFFFFFFULL);
  pdev.class_code = 0x0C;
  pdev.subclass = 3;
#ifdef TEST_uhci
  pdev.bar[4] = 0xC001;
#else
  pdev.prog_if = 0x10;
  pdev.bar[0] = 0xFEB00000;
#endif
  for (int i = 0; i < 4; i++)
    dev.ep[i].report_len = -1;

  INIT();
  CHECK(found == 1 && found_speed == USB_SPEED_LOW && handlers == 1);
  CHECK(!(pci_cmd & (1 << 10)) && (pci_cmd & 4));
#ifdef TEST_uhci
  CHECK(reset_seen && legsup == 0x2000 && reg_intr == 0xF);
#else
  CHECK(handed && hcr && (inte & OHCI_INTR_MIE) && !(inte & OHCI_INTR_RHSC));
#endif

  udev.hcd = &HC->hcd;
  udev.connected = true;
  udev.speed = USB_SPEED_LOW;
  udev.address = dev.addr = 5;
  test_control(8);

  /* Full speed, every legal EP0 size */
#ifdef TEST_uhci
  port &= ~0x100;
#else
  portst &= ~(1 << 9);
#endif
  udev.speed = USB_SPEED_FULL;
  for (int mps = 8; mps <= 64; mps *= 2)
    test_control(mps);

  /* Short replies end the data stage early, also on a packet boundary. */
  uint8_t big[256];
  for (int have = 1; have < 200; have++) {
    dev.have = have;
    CHECK(control(0x80, 6, big, 255) == have && dev.stage == 2);
    CHECK(!memcmp(big, dev.in, have) && big[have] == 0);
  }
  dev.have = 0;

  /* A stalled status stage is an error, and the next transfer works. */
  uint8_t b[256];
  dev.stall_status = true;
  CHECK(control(0, 9, 0, 0) < 0);
  CHECK(control(0x80, 6, b, 18) < 0);
  dev.stall_status = false;
  CHECK(control(0x80, 6, b, 18) == 18);

  /* Endless NAK times out in bounded time and leaves nothing behind. */
  dev.nak_control = true;
  uint64_t t = now_ms;
  CHECK(control(0x80, 6, b, 18) < 0 && now_ms - t < 600);
  dev.nak_control = false;
  CHECK(control(0x80, 6, b, 18) == 18);
  dev.gone = true;
  t = now_ms;
  CHECK(control(0x80, 6, b, 18) < 0 && now_ms - t < 50);
  dev.gone = false;

  /* Pipes of every pair of intervals must both keep receiving. */
  uint64_t p1, p2;
  uint8_t *b1 = dma_alloc_pages(1, &p1), *b2 = dma_alloc_pages(1, &p2);
  static const uint8_t iv[] = {1, 2, 8, 10, 16, 32, 255};
  for (int i = 0; i < 7; i++)
    for (int j = 0; j < 7; j++) {
      dev.ep[1].toggle = dev.ep[2].toggle = 0;
      struct usb_interrupt_pipe *a =
          HC->hcd.interrupt_open(&HC->hcd, &udev, 0x81, 8, iv[i], b1, p1);
      struct usb_interrupt_pipe *c =
          HC->hcd.interrupt_open(&HC->hcd, &udev, 0x82, 16, iv[j], b2, p2);
      CHECK(a && c);
      for (int k = 0; k < 6; k++) {
        send(1, k % 2 ? 8 : 3, k);
        send(2, 5, 100 + k);
        CHECK(wait_report(a, iv[i] + 2) && a->actual_length == (k % 2 ? 8 : 3));
        CHECK(b1[0] == k);
        CHECK(!HC->hcd.interrupt_resubmit(&HC->hcd, a));
        CHECK(control(0x80, 6, b, 40) == 40); /* shares the schedule */
        CHECK(wait_report(c, iv[j] + 2) && c->actual_length == 5);
        CHECK(b2[4] == 104 + k);
        CHECK(!HC->hcd.interrupt_resubmit(&HC->hcd, c));
      }
      HC->hcd.interrupt_cancel(&HC->hcd, i & 1 ? a : c);
      struct usb_interrupt_pipe *left = i & 1 ? c : a;
      int ep = i & 1 ? 2 : 1;
      send(ep, 4, 9);
      CHECK(wait_report(left, 260) && left->actual_length == 4);
      HC->hcd.interrupt_cancel(&HC->hcd, left);
    }

  /* Unplug: no stale report is ever delivered, and errors back off. */
  dev.ep[1].toggle = 0;
  dev.ep[1].report_len = -1;
  struct usb_interrupt_pipe *a =
      HC->hcd.interrupt_open(&HC->hcd, &udev, 0x81, 8, 1, b1, p1);
  send(1, 8, 50);
  CHECK(wait_report(a, 10));
  HC->hcd.interrupt_resubmit(&HC->hcd, a);
  dev.gone = true;
  CHECK(!wait_report(a, 2000));
  CHECK(a->failing && a->errors > 4 && a->errors < 40);
  dev.gone = false; /* same toggle: nothing was accepted meanwhile */
  send(1, 8, 60);
  CHECK(wait_report(a, 300) && b1[0] == 60 && !a->failing);
  HC->hcd.interrupt_resubmit(&HC->hcd, a);

  /* A zero-length packet is not a report. */
  send(1, 0, 0);
  CHECK(!wait_report(a, 20) && a->zero_length == 1);
  send(1, 8, 70);
  CHECK(wait_report(a, 10) && b1[0] == 70);

  /* The handler acknowledges the interrupt and polls the HID drivers. */
  polls = 0;
  handler(0);
  CHECK(polls == 1);
  handler(0);
  CHECK(polls == 1);

  /* The pool is reused, not leaked. */
  HC->hcd.interrupt_cancel(&HC->hcd, a);
  for (int i = 0; i < 100; i++) {
    a = HC->hcd.interrupt_open(&HC->hcd, &udev, 0x81, 8, 8, b1, p1);
    CHECK(a);
    HC->hcd.interrupt_cancel(&HC->hcd, a);
  }
  printf("%s: all tests passed\n", HC->hcd.name);
  return 0;
}
