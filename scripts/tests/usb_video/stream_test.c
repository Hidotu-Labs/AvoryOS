/* End-to-end host test: the real camera driver on the real xHCI or EHCI
 * isochronous code. A model of the controller walks the schedule in memory,
 * one microframe at a time, and a made-up high-speed camera answers it. Every
 * delivered picture is compared byte by byte with what the camera sent. */
#ifdef TEST_xhci
#include "../../../kernel/src/drivers/usb/xhci.c"
#include "../../../kernel/src/drivers/usb/xhci_events.c"
#include "../../../kernel/src/drivers/usb/xhci_endpoint.c"
#include "../../../kernel/src/drivers/usb/xhci_pipes.c"
#include "../../../kernel/src/drivers/usb/xhci_isoch.c"
#include "../../../kernel/src/drivers/usb/xhci_diag.c"
#else
#include "../../../kernel/src/drivers/usb/ehci.c"
#include "../../../kernel/src/drivers/usb/ehci_periodic.c"
#include "../../../kernel/src/drivers/usb/ehci_ports.c"
#endif
#include "drivers/usb/v4l2_abi.h"
#include "smp/smp.h"
#include <ascension/fs/vfs.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/syscalls/sys_io_shared.h>

extern int printf(const char *, ...);
extern int rand(void);
extern void exit(int) __attribute__((noreturn));
extern void *mmap(void *, size_t, int, int, int, long);
extern void *calloc(size_t, size_t);
extern void *malloc(size_t);
extern void free(void *);
extern void *aligned_alloc(size_t, size_t);

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                      \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- time, interrupts and two threads ---- */
static uint64_t now; /* microframes */
static bool irq_on = true, irq_pending, in_irq, irq_blocked;
static void microframe(void);
static void deliver(void) {
  if (!irq_pending || !irq_on || in_irq || irq_blocked)
    return;
  irq_pending = false;
  in_irq = true;
#ifdef TEST_xhci
  extern struct xhci_controller *hc;
  xhci_drain_events(hc, 0);
  if (__atomic_exchange_n(&hc->isoch_event, false, __ATOMIC_ACQ_REL))
#endif
    usb_video_poll();
  in_irq = false;
}
static void tick(void) {
  now++;
  microframe();
  deliver();
}
hal_irq_state_t hal_irq_save(void) {
  hal_irq_state_t old = irq_on ? 0x200 : 0;
  irq_on = false;
  return old;
}
void hal_irq_restore(hal_irq_state_t s) {
  irq_on = (s & 0x200) != 0;
  deliver();
}
void hal_irq_enable(void) { irq_on = true; }
void hal_irq_disable(void) { irq_on = false; }
void hal_cpu_relax(void) { tick(); }
void hal_io_wait(void) { tick(); }
uint64_t lapic_timer_get_ms(void) {
  if (irq_on)
    tick();
  return now / 8;
}
uint64_t lapic_timer_get_ticks(void) { return now / 8; }
uint64_t lapic_timer_get_ns(void) { return now * 125000; }

volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
static struct thread *main_thread, *worker;
static bool worker_stalled;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }

#include <ucontext.h>
static ucontext_t main_context, worker_context;
struct thread *sched_create_kernel_thread(void (*fn)(void), struct cpu_info *c,
                                          bool enqueue) {
  extern void *mmap(void *, size_t, int, int, int, long);
  getcontext(&worker_context);
  worker_context.uc_stack.ss_size = 1 << 20;
  worker_context.uc_stack.ss_sp = calloc(1, 1 << 20);
  makecontext(&worker_context, fn, 0);
  worker = calloc(1, sizeof(*worker));
  worker->state = THREAD_RUNNING;
  return worker;
}
void sched_enqueue_thread(struct thread *t, struct cpu_info *c) {}
bool sched_set_priority(struct thread *t, uint8_t p, int8_t nice) { return true; }
void sched_hold_enter(void) {}
void sched_hold_exit(void) {}
void sched_wakeup(struct thread *t) { t->state = THREAD_RUNNING; }
static bool runnable(struct thread *t) {
  if (t->wakeup_ticks && now / 8 >= t->wakeup_ticks)
    t->state = THREAD_RUNNING;
  return t->state == THREAD_RUNNING;
}
void sched_yield(void) {
  CHECK(irq_on);
  struct thread *self = host_cpu.current_thread;
  if (self == worker) {
    host_cpu.current_thread = main_thread;
    swapcontext(&worker_context, &main_context);
    return;
  }
  uint64_t limit = now + 8 * 20000;
  do {
    tick();
    if (worker && !worker_stalled && runnable(worker)) {
      host_cpu.current_thread = worker;
      swapcontext(&main_context, &worker_context);
    }
    CHECK(now < limit); /* Nobody woke this thread */
  } while (!runnable(self));
}
static void sleep(uint32_t ms) {
  sched_prepare_sleep(main_thread, now / 8 + ms);
  sched_yield();
  main_thread->wakeup_ticks = 0;
}

void wait_queue_init(wait_queue_t *q) { memset(q, 0, sizeof(*q)); }
void wait_queue_add(wait_queue_t *q, wait_queue_entry_t *e) {
  e->next = q->head;
  q->head = e;
}
void wait_queue_add_tail(wait_queue_t *q, wait_queue_entry_t *e) {
  wait_queue_add(q, e);
}
void wait_queue_remove(wait_queue_t *q, wait_queue_entry_t *e) {
  for (wait_queue_entry_t **p = &q->head; *p; p = &(*p)->next)
    if (*p == e) {
      *p = e->next;
      return;
    }
}
void wait_queue_wake_all(wait_queue_t *q) {
  for (wait_queue_entry_t *e = q->head; e; e = e->next)
    e->thread->state = THREAD_RUNNING;
}

/* ---- other kernel services ---- */
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) { CHECK(!"deadlock"); }
void lockdiag_spin_end(const void *l) {}
static bool verbose;
void kprintf(const char *f, ...) {
  if (verbose)
    printf("  log: %s", f);
}
void usb_kbd_poll(void) {}
void usb_mouse_poll(void) {}
void usb_audio_poll(void) {}
void usb_kbd_disconnect(struct usb_device *d) {}
static int live_allocations, live_pages;
void *kmalloc(size_t n) {
  live_allocations++;
  void *p = malloc(n);
  memset(p, 0xA5, n);
  return p;
}
void kfree(void *p) {
  if (p)
    live_allocations--;
  free(p);
}
uint64_t pmm_get_hhdm_offset(void) { return 0; }
static uint8_t *low; /* DMA memory below 4 GB: physical == virtual */
static size_t low_used;
void *dma_alloc_page_flags(uint32_t flags, uint64_t *phys) {
  void *p = low + low_used;
  low_used += 4096;
  *phys = (uint64_t)p;
  return p;
}
void *dma_alloc_pages_flags(size_t n, uint32_t flags, uint64_t *phys) {
  return dma_alloc_page_flags(flags, phys);
}
static uint8_t *dma_free_list[64];
static int dma_free_count;
dma_buffer_t *dma_alloc(size_t n, uint32_t flags) {
  CHECK(n <= 65536);
  dma_buffer_t *b = kmalloc(sizeof(*b));
  if (dma_free_count) {
    b->virt = dma_free_list[--dma_free_count];
  } else {
    low_used = (low_used + 65535) & ~65535UL;
    b->virt = low + low_used;
    low_used += 65536;
  }
  b->phys = (uint64_t)b->virt;
  return b;
}
void dma_free(dma_buffer_t *b) {
  memset(b->virt, 0xEE, 65536);
  CHECK(dma_free_count < 64);
  dma_free_list[dma_free_count++] = b->virt;
  kfree(b);
}
/* A page's reference count sits in the page after it. */
void *pmm_alloc_page(void) {
  uint8_t *p = aligned_alloc(4096, 8192);
  *(int *)(p + 4096) = 1;
  live_pages++;
  return p;
}
void pmm_incref(void *p) { ++*(int *)((uint8_t *)p + 4096); }
void pmm_decref(void *p) {
  if (--*(int *)((uint8_t *)p + 4096) == 0) {
    live_pages--;
    free(p);
  }
}
#define MAPPED 8192
static uint64_t mapped[MAPPED];
static uint64_t pml4[1];
uint64_t *vmm_get_active_pml4(void) { return pml4; }
bool vmm_map_page(uint64_t *p, uint64_t va, uint64_t pa, uint64_t flags) {
  mapped[va / 4096] = pa;
  return true;
}
void vmm_unmap_page(uint64_t *p, uint64_t va) { mapped[va / 4096] = 0; }
unsigned long copy_from_user(void *to, const void *from, unsigned long n) {
  memcpy(to, from, n);
  return 0;
}
unsigned long copy_to_user(void *to, const void *from, unsigned long n) {
  memcpy(to, from, n);
  return 0;
}
void vfs_node_init(vfs_node_t *n) {
  memset(n, 0, sizeof(*n));
  n->refcount = 1;
}
static vfs_node_t dev_dir, *registered;
vfs_node_t *vfs_resolve_path(const char *p) { return &dev_dir; }
void vfs_close(vfs_node_t *n) {}
void fb_register_device_node(const char *name, vfs_node_t *n) {
  CHECK(!strcmp(name, "video0") && !registered);
  registered = n;
}
void fb_unregister_device_node(const char *name, vfs_node_t *n) {
  CHECK(n == registered);
  registered = NULL;
  n->destroy(n);
  kfree(n);
}
static int sysfs_cards;
void sysfs_video_register(uint32_t i, const char *card) {
  CHECK(!strcmp(card, "Test Camera"));
  sysfs_cards++;
}
void sysfs_video_unregister(uint32_t i) { sysfs_cards--; }
static uint32_t notified;
void epoll_notify_event(vfs_node_t *n, uint32_t events) { notified |= events; }

/* ---- the camera ---- */
#define MPS (1024U | 2U << 11)
static struct usb_device dev;
static struct {
  uint8_t config[512];
  int length, alternate, configuration;
  uint8_t probe[48];
  int committed;
  int format; /* 1 MJPEG, 2 YUYV */
  uint32_t frame, offset, gap;
  int brightness;
  int lose; /* One packet in `lose` fails on the bus */
  uint32_t lost, sent_frames;
} cam;
#define W(x) (x) & 255, ((x) >> 8) & 255
#define L(x) W(x), W((x) >> 16)
#define TAIL 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71
static void put(int n, const int *b) {
  for (int i = 0; i < n; i++)
    cam.config[cam.length++] = (uint8_t)b[i];
}
#define D(...)                                                                 \
  put((int)(sizeof((int[]){__VA_ARGS__}) / sizeof(int)), (int[]){__VA_ARGS__})
static void camera_init(void) {
  memset(&cam, 0, sizeof(cam));
  D(9, 2, 0, 0, 2, 1, 0, 0x80, 250);
  D(9, 4, 0, 0, 0, 0x0e, 1, 0, 0);
  D(13, 0x24, 1, W(0x110), W(50), L(48000000), 1, 1);
  D(11, 0x24, 5, 2, 1, 0, 0, 2, 0x01, 0x04, 0);
  D(9, 4, 1, 0, 0, 0x0e, 2, 0, 0);
  D(14, 0x24, 1, 2, W(0), 0x81, 0, 3, 0, 0, 0, 1, 0);
  D(11, 0x24, 6, 1, 1, 1, 1, 0, 0, 0, 0);
  D(30, 0x24, 7, 1, 0, W(640), W(480), L(1000), L(1000), L(100000), L(333333),
    1, L(333333));
  D(27, 0x24, 4, 2, 1, 'Y', 'U', 'Y', '2', TAIL, 16, 1, 0, 0, 0, 0);
  D(34, 0x24, 5, 1, 0, W(320), W(240), L(1000), L(1000), L(153600), L(333333),
    2, L(333333), L(666666));
  D(9, 4, 1, 1, 1, 0x0e, 2, 0, 0);
  D(7, 5, 0x81, 1, W(512), 1);
  D(9, 4, 1, 2, 1, 0x0e, 2, 0, 0);
  D(7, 5, 0x81, 1, W(MPS), 1);
  cam.config[2] = (uint8_t)cam.length;
  cam.config[3] = (uint8_t)(cam.length >> 8);
}
static uint32_t frame_size(uint32_t n) {
  return cam.format == 2 ? 153600 : 40000 + n * 37 % 9000;
}
static uint8_t pixel(uint32_t frame, uint32_t offset) {
  return (uint8_t)(frame * 31 + offset * 7 + (offset >> 8) + (offset >> 16));
}
/* What the camera sends in one microframe. */
static uint32_t camera_packet(uint8_t *out, uint32_t max) {
  if (cam.alternate == 0 || !cam.committed)
    return 0;
  if (cam.gap) {
    cam.gap--;
    return 0;
  }
  uint32_t size = frame_size(cam.frame);
  uint32_t n = size - cam.offset < max - 12 ? size - cam.offset : max - 12;
  memset(out, 0, 12);
  out[0] = 12;
  out[1] = (uint8_t)(0x80 | (cam.frame & 1));
  for (uint32_t i = 0; i < n; i++)
    out[12 + i] = pixel(cam.frame, cam.offset + i);
  cam.offset += n;
  if (cam.offset == size) {
    out[1] |= 2;
    cam.offset = 0;
    cam.frame++;
    cam.sent_frames++;
    cam.gap = 40;
  }
  return n + 12;
}
static bool camera_loses_packet(void) {
  if (!cam.lose || rand() % cam.lose)
    return false;
  cam.lost++;
  return true;
}
static int camera_control(struct usb_hcd *h, struct usb_device *d,
                          struct usb_control_request *r, void *data,
                          uint16_t len) {
  CHECK(irq_on);
  for (int i = 0; i < 4; i++)
    tick();
  uint8_t *p = data;
  if (r->request_type == 0x80 && r->request == 6) {
    if (r->value >> 8 == 3) {
      static const char name[] = "Test Camera";
      p[0] = (uint8_t)(2 * sizeof(name));
      p[1] = 3;
      for (int i = 0; name[i]; i++) {
        p[2 + 2 * i] = (uint8_t)name[i];
        p[3 + 2 * i] = 0;
      }
      return p[0];
    }
    int n = len < cam.length ? len : cam.length;
    memcpy(p, cam.config, n);
    return n;
  }
  if (r->request_type == 0 && r->request == 9)
    return cam.configuration = r->value, 0;
  CHECK(cam.configuration == 1);
  if (r->request_type == 1 && r->request == 11) {
    CHECK(r->index == 1 && r->value <= 2);
    cam.alternate = r->value;
    cam.offset = 0;
    cam.gap = 0;
    return 0;
  }
  if ((r->index & 0xFF) == 1) {
    CHECK(len == 34);
    if (r->request == 1) {
      memcpy(cam.probe, p, len);
      uint32_t payload = p[2] == 2 ? 3072 : 1000;
      cam.probe[22] = (uint8_t)payload;
      cam.probe[23] = (uint8_t)(payload >> 8);
      if (r->value >> 8 == 2) {
        CHECK(cam.alternate == 0);
        cam.committed = 1;
        cam.format = p[2];
      }
      return len;
    }
    memcpy(p, cam.probe, len);
    return len;
  }
  if (r->index == 0x200 && r->value == 0x500) { /* Power line frequency */
    CHECK(len == 1 && r->request >= 0x81);
    p[0] = 1;
    return 1;
  }
  CHECK(r->index == 0x200 && r->value == 0x200 && len == 2); /* Brightness */
  int v = r->request == 0x81   ? cam.brightness
          : r->request == 0x82 ? -64
          : r->request == 0x83 ? 64
          : r->request == 0x84 ? 4
                               : 0;
  if (r->request == 1)
    cam.brightness = (int16_t)(p[0] | p[1] << 8);
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  return 2;
}

/* ---- controller models ---- */
#ifdef TEST_xhci
struct xhci_controller *hc;
static struct {
  uint16_t command, event, ring;
  uint8_t command_cycle, event_cycle, ring_cycle;
  bool running, starved, missed;
  uint64_t base;
} hw;
static uint64_t interrupts, transfers;
static void post(uint64_t parameter, uint32_t status, uint32_t control) {
  uint16_t next = (uint16_t)((hw.event + 1) % XHCI_RING_TRBS);
  CHECK(next != hc->event_dequeue); /* Event ring full */
  hc->event_ring[hw.event] = (struct xhci_trb){
      parameter, status, control | hw.event_cycle};
  hw.event = next;
  if (!next)
    hw.event_cycle ^= 1;
}
static void run_command(struct xhci_trb *t, uint64_t phys) {
  uint32_t type = XHCI_TRB_TYPE_GET(t->control);
  uint32_t *in = hc->slots[1].input_context, *out = hc->slots[1].output_context;
  if (type == XHCI_TRB_CONFIGURE_ENDPOINT) {
    CHECK(t->parameter == hc->slots[1].input_context_phys);
    if (in[0]) {
      CHECK(in[0] == 1U << 3);
      out[8 * 3] = 0;
      hw.running = false;
    }
    if (in[1] & ~1U) {
      CHECK(in[1] == (1U | 1U << 3)); /* DCI 3: endpoint 1 IN */
      uint32_t *ep = in + 8 * 4;
      uint32_t max = (ep[1] >> 16), burst = (ep[1] >> 8) & 0xFF;
      CHECK(((ep[1] >> 3) & 7) == 5 && ((ep[1] >> 1) & 3) == 0);
      CHECK((ep[0] >> 16 & 0xFF) == 0 && (ep[0] >> 8 & 3) == 0);
      CHECK(cam.alternate == 2 ? max == 1024 && burst == 2
                               : max == 512 && burst == 0);
      CHECK(ep[4] >> 16 == max * (burst + 1));
      CHECK((in[8] >> 27) >= 3);
      memcpy(out + 8 * 3, ep, 32);
      out[8 * 3] |= 1;
      hw.base = ep[2] & ~15U;
      hw.ring_cycle = ep[2] & 1;
      hw.ring = 0;
      hw.running = true;
      hw.starved = true;
    }
  } else if (type == XHCI_TRB_STOP_ENDPOINT) {
    CHECK(((t->control >> 16) & 31) == 3);
    hw.running = false;
  } else if (type == XHCI_TRB_DISABLE_SLOT) {
    hw.running = false;
  } else {
    CHECK(!"unexpected command");
  }
  post(phys, 1U << 24, XHCI_TRB_TYPE(XHCI_TRB_COMMAND_COMPLETION) | 1U << 24);
  irq_pending = true;
}
static void microframe(void) {
  if (!hc)
    return;
  struct xhci_trb *t = &hc->command_ring[hw.command];
  if (XHCI_TRB_TYPE_GET(t->control) == XHCI_TRB_LINK &&
      (t->control & 1) == hw.command_cycle) {
    hw.command = 0;
    hw.command_cycle ^= 1;
    t = hc->command_ring;
  }
  if (t->control && (t->control & 1) == hw.command_cycle) {
    hw.command++;
    run_command(t, (uint64_t)t);
  }
  if (!hw.running)
    return;
  struct xhci_trb *ring = (struct xhci_trb *)hw.base;
  t = &ring[hw.ring];
  if (XHCI_TRB_TYPE_GET(t->control) == XHCI_TRB_LINK) {
    if ((t->control & 1) != hw.ring_cycle)
      goto empty;
    hw.ring = 0;
    hw.ring_cycle ^= 1;
    t = ring;
  }
  uint32_t event = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) | 1U << 24 | 3U << 16;
  uint8_t data[3072];
  uint32_t want = cam.alternate == 2 ? 3072 : 512;
  if ((t->control & 1) != hw.ring_cycle || !t->control)
    goto empty;
  hw.starved = false;
  CHECK(XHCI_TRB_TYPE_GET(t->control) == XHCI_TRB_ISOCH);
  CHECK((t->control & (XHCI_TRB_SIA | XHCI_TRB_IOC | XHCI_TRB_ISP)) ==
        (XHCI_TRB_SIA | XHCI_TRB_IOC | XHCI_TRB_ISP));
  CHECK(((t->control >> 16) & 15) == want / 1024 - (want == 3072 ? 1 : 0));
  CHECK(((t->control >> 7) & 3) == 0 && t->status == want);
  CHECK((t->parameter & 0xFFFF) + want <= 0x10000);
  uint32_t n = camera_packet(data, want);
  transfers++;
  hw.ring++;
  if (cam.lose && rand() % (cam.lose * 4) == 0) {
    /* Missed Service: the TD gets no event of its own. */
    cam.lost++;
    if (!hw.missed)
      post(0, 23U << 24, event);
    hw.missed = true;
    return;
  }
  hw.missed = false;
  bool lost = camera_loses_packet();
  if (!lost)
    memcpy((void *)t->parameter, data, n);
  uint32_t code = lost ? 4 : n == want ? 1 : 13;
  post((uint64_t)t, code << 24 | (lost ? want : want - n), event);
  if (!(t->control & XHCI_TRB_BEI)) {
    irq_pending = true;
    interrupts++;
  }
  return;
empty:
  camera_packet(data, want); /* Nobody listens: that packet is gone */
  if (!hw.starved)
    post(0, 15U << 24, event);
  hw.starved = true;
}
static struct usb_hcd *model_init(void) {
  uint64_t phys;
  hc = calloc(1, sizeof(*hc));
  hc->command_ring = dma_alloc_page_flags(0, &hc->command_ring_phys);
  hc->event_ring = dma_alloc_page_flags(0, &hc->event_ring_phys);
  hc->runtime = dma_alloc_page_flags(0, &phys);
  hc->doorbells = dma_alloc_page_flags(0, &phys);
  hc->op = dma_alloc_page_flags(0, &phys);
  hc->command_cycle = hc->event_cycle = 1;
  hw.command_cycle = hw.event_cycle = 1;
  hc->running = hc->probed = true;
  hc->version = 0x100;
  hc->irq_vector = 0xFF;
  hc->ac64 = true;
  hc->max_slots = 1;
  hc->slots[1].input_context =
      dma_alloc_page_flags(0, &hc->slots[1].input_context_phys);
  hc->slots[1].output_context =
      dma_alloc_page_flags(0, &hc->slots[1].output_context_phys);
  hc->dcbaa = dma_alloc_page_flags(0, &phys);
  hc->hcd.priv = hc;
  hc->hcd.name = "xhci";
  hc->hcd.isoch_open_in = xhci_isoch_open_in;
  hc->hcd.isoch_submit = xhci_isoch_submit;
  hc->hcd.isoch_cancel = xhci_isoch_cancel;
  hc->hcd.device_removed = xhci_remove_device;
  return &hc->hcd;
}
static void model_plug(void) {
  hc->slots[1].enabled = true;
  hc->slots[1].id = 1;
  hc->slots[1].device = &dev;
  hc->slots[1].isoch_quarantined_mask = 0;
  memset(hc->slots[1].output_context, 0, 4096);
  dev.hcd_data = &hc->slots[1];
}
static void model_check(void) {
  CHECK(!hc->orphan_transfer_events || cam.lose);
  /* One interrupt per eight packets, not one per packet. */
  CHECK(interrupts * 7 < transfers);
}
#else
static struct ehci_controller *hc;
static struct ehci_itd cached;
static uint32_t cached_at;
static uint64_t completed;
static void microframe(void) {
  if (!hc)
    return;
  uint32_t cmd = ehci_read_op(hc, EHCI_REG_USBCMD);
  ehci_write_op(hc, EHCI_REG_USBSTS, cmd & EHCI_CMD_PSE ? EHCI_STS_PSS : 0);
  if (!(cmd & EHCI_CMD_PSE))
    return;
  uint32_t position = (uint32_t)(now % (1024 * 8));
  ehci_write_op(hc, EHCI_REG_FRINDEX, position);
  uint32_t link = hc->periodic_list[position / 8];
  /* The controller may have read this frame's descriptors a frame early. */
  uint32_t early = hc->periodic_list[(position / 8 + 1) % 1024];
  uint8_t data[3072];
  if (link & 1) {
    camera_packet(data, 3072);
    return;
  }
  CHECK((link & 6) == 0); /* iTD */
  struct ehci_itd *itd = (struct ehci_itd *)(uint64_t)(link & ~31U);
  CHECK(((uint64_t)itd & 4095) + sizeof(*itd) <= 4096);
  uint32_t u = position % 8;
  if (u == 0 && cached_at == link)
    for (int i = 0; i < 8; i++)
      CHECK(cached.transaction[i] == itd->transaction[i]);
  if (u == 7 && !(early & 7)) {
    cached = *(struct ehci_itd *)(uint64_t)(early & ~31U);
    cached_at = early;
  }
  uint32_t t = itd->transaction[u];
  uint32_t want = cam.alternate == 1 ? 512 : 3072;
  uint32_t n = camera_packet(data, want);
  if (!(t & ITD_ACTIVE))
    return;
  CHECK((itd->buffer[0] & 0xFFF) == (1U << 8 | dev.address));
  CHECK((itd->buffer[1] & 0xFFF) ==
        (ITD_BUFFER1_IN | (want == 3072 ? 1024 : 512)));
  CHECK((itd->buffer[2] & 0xFFF) == (want == 3072 ? 3 : 1));
  CHECK(ITD_LENGTH(t) == want);
  uint32_t page = (t >> 12) & 7, offset = t & 0xFFF;
  bool lost = camera_loses_packet();
  for (uint32_t i = 0; i < n && !lost; i++) {
    uint32_t at = offset + i, p = page + at / 4096;
    CHECK(p < 7);
    *(uint8_t *)((uint64_t)(itd->buffer[p] & ~0xFFFU) + at % 4096) = data[i];
  }
  itd->transaction[u] = (t & 0xF000FFFFU & ~ITD_ACTIVE) |
                        (lost ? 1U << 28 : n << 16);
  completed++;
  if (t & ITD_IOC)
    irq_pending = true;
}
static struct usb_hcd *model_init(void) {
  uint64_t phys;
  hc = &controllers[0];
  hc->present = true;
  hc->op_base = (uintptr_t)dma_alloc_page_flags(0, &phys);
  hc->periodic_list = dma_alloc_page_flags(0, &phys);
  for (int i = 0; i < 1024; i++)
    hc->periodic_list[i] = 1;
  hc->hcd.priv = hc;
  hc->hcd.name = "ehci";
  hc->hcd.isoch_open_in = ehci_hcd_isoch_open_in;
  hc->hcd.isoch_submit = ehci_hcd_isoch_submit;
  hc->hcd.isoch_poll = ehci_hcd_isoch_poll;
  hc->hcd.isoch_cancel = ehci_hcd_isoch_cancel;
  return &hc->hcd;
}
static void model_plug(void) {}
static void model_check(void) { CHECK(completed); }
#endif

/* ---- the application ---- */
static vfs_node_t *open_camera(bool nonblock) {
  CHECK(registered);
  vfs_node_t *f = registered->open_instance(registered);
  CHECK(f);
  return f;
}
static int call(vfs_node_t *f, uint32_t request, void *arg) {
  return f->ioctl(f, request, (uint64_t)arg);
}
static void close_camera(vfs_node_t *f) {
  f->close(f);
  kfree(f);
}
static struct vl_buffer buffer(uint32_t index) {
  return (struct vl_buffer){
      .index = index, .type = VL_BUF_TYPE_CAPTURE, .memory = VL_MEMORY_MMAP};
}
static uint32_t count;
static int set_format(vfs_node_t *f, uint32_t fourcc, int w, int h) {
  struct vl_format v = {.type = 1};
  v.pix.width = w;
  v.pix.height = h;
  v.pix.pixelformat = fourcc;
  return call(f, VL_S_FMT, &v);
}
static void start(vfs_node_t *f, uint32_t buffers) {
  struct vl_requestbuffers r = {.count = buffers, .type = 1, .memory = 1};
  CHECK(call(f, VL_REQBUFS, &r) == 0 && r.count == buffers);
  count = buffers;
  for (uint32_t i = 0; i < buffers; i++) {
    struct vl_buffer b = buffer(i);
    CHECK(call(f, VL_QUERYBUF, &b) == 0);
    uint64_t va = (1 + i * 100ULL) * 4096;
    CHECK(f->mmap(f, va, b.length, 3, 1, b.offset) == va);
    CHECK(call(f, VL_QBUF, &b) == 0 && call(f, VL_QBUF, &b) == -22);
  }
  int type = 1;
  CHECK(call(f, VL_STREAMON, &type) == 0);
}
static void unmap(void) {
  for (int i = 0; i < MAPPED; i++)
    if (mapped[i]) {
      pmm_decref((void *)mapped[i]);
      mapped[i] = 0;
    }
}
/* Take `n` pictures; each must be exactly one the camera sent. */
static uint32_t capture(vfs_node_t *f, int n, uint32_t *gaps) {
  uint32_t last = 0, delivered = 0;
  uint64_t stamp = 0;
  bool first = true;
  while (n--) {
    struct vl_buffer b = buffer(0);
    int r = call(f, VL_DQBUF, &b);
    CHECK(r == 0 && b.index < count);
    uint64_t base = 1 + b.index * 100ULL;
    uint8_t *page = (uint8_t *)mapped[base];
    /* Find which picture this is by its first bytes, then compare it all. */
    uint32_t size = b.bytesused, which = cam.frame + 1;
    bool found = false;
    for (int back = 0; back < 256 && which && !found; back++) {
      which--;
      if (frame_size(which) != size)
        continue;
      found = true;
      for (uint32_t i = 0; i < size && found; i++)
        found = ((uint8_t *)mapped[base + i / 4096])[i % 4096] ==
                pixel(which, i);
    }
    CHECK(found && page);
    uint64_t t = (uint64_t)b.tv_sec * 1000000 + b.tv_usec;
    CHECK(t >= stamp); /* Equal when one late interrupt decodes both */
    CHECK((b.flags & 0x12007) == 0x12001);
    if (!first) {
      CHECK(b.sequence > last);
      if (gaps)
        *gaps += b.sequence - last - 1;
      else
        CHECK(b.sequence == last + 1);
    }
    first = false;
    last = b.sequence;
    stamp = t;
    delivered++;
    CHECK(call(f, VL_QBUF, &b) == 0);
  }
  return delivered;
}

#define YUYV 0x56595559U
#define MJPG 0x47504A4DU
extern void usb_video_start_worker(void);
extern bool usb_video_discover(struct usb_device *);
extern void usb_video_device_removed(struct usb_device *);
extern bool usb_video_device_reusable(struct usb_device *);
static struct usb_hcd *hcd;
static void plug(void) {
  CHECK(usb_video_device_reusable(&dev));
  int lose = cam.lose;
  camera_init();
  cam.lose = lose;
  memset(&dev, 0, sizeof(dev));
  dev.hcd = hcd;
  dev.connected = true;
  dev.speed = USB_SPEED_HIGH;
  dev.address = 5;
  dev.desc.device_class = 0xEF;
  dev.desc.product_string_idx = 2;
  model_plug();
  CHECK(usb_video_discover(&dev));
  sleep(20);
  CHECK(registered && sysfs_cards == 1);
}
static void unplug(void) {
  dev.connected = false;
  if (hcd->device_removed)
    hcd->device_removed(hcd, &dev);
  usb_video_device_removed(&dev);
}

int main(void) {
  main_thread = calloc(1, sizeof(*main_thread));
  main_thread->state = THREAD_RUNNING;
  host_cpu.current_thread = main_thread;
  low = mmap(0, 64 << 20, 3, 0x62, -1, 0); /* private, anonymous, 32-bit */
  CHECK((uint64_t)low + (64 << 20) < 1ULL << 32);
  hcd = model_init();
  hcd->control_device = camera_control;
  usb_video_start_worker();
  plug();
  int allocations = live_allocations;

  vfs_node_t *f = open_camera(false), *g = open_camera(false);
  struct vl_capability cap;
  CHECK(call(f, VL_QUERYCAP, &cap) == 0 && !strcmp((char *)cap.card, "Test Camera"));
  CHECK((cap.device_caps & 0x04000001) == 0x04000001);
  struct vl_fmtdesc d = {.index = 1, .type = 1};
  CHECK(call(f, VL_ENUM_FMT, &d) == 0 && d.pixelformat == YUYV);
  d.index = 2;
  CHECK(call(f, VL_ENUM_FMT, &d) == -22);
  struct vl_frmivalenum e = {.index = 1, .pixel_format = YUYV, .width = 320, .height = 240};
  CHECK(call(f, VL_ENUM_FRAMEINTERVALS, &e) == 0 && e.min.numerator == 1 && e.min.denominator == 15);
  CHECK(f->poll(f, POLLIN) == POLLERR);
  CHECK(call(f, 0x5604, &d) == -25);

  struct vl_queryctrl q = {.id = 0x80000000U};
  CHECK(call(f, VL_QUERYCTRL, &q) == 0 && q.id == 0x980900 && q.minimum == -64 && q.maximum == 64 && q.step == 4);
  q.id |= 0x80000000U;
  CHECK(call(f, VL_QUERYCTRL, &q) == 0 && q.type == 3);
  q.id |= 0x80000000U;
  CHECK(call(f, VL_QUERYCTRL, &q) == -22);
  struct vl_control v = {0x980900, -31};
  CHECK(call(f, VL_S_CTRL, &v) == 0 && v.value == -32 && cam.brightness == -32);
  v.value = 0;
  CHECK(call(f, VL_G_CTRL, &v) == 0 && v.value == -32);
  printf("ok   queries and picture controls\n");

  /* Uncompressed at 24 MB/s: high-bandwidth packets. */
  CHECK(set_format(f, YUYV, 300, 200) == 0);
  start(f, 4);
  CHECK(cam.alternate == 2);
  CHECK(set_format(f, MJPG, 640, 480) == -16);
  struct vl_requestbuffers r = {.count = 2, .type = 1, .memory = 1};
  CHECK(call(g, VL_REQBUFS, &r) == -16);
  capture(f, 200, NULL);
  CHECK(notified & POLLIN);
  printf("ok   uncompressed video, no loss\n");

  /* Nothing is ready right after a frame: poll and O_NONBLOCK say so. */
  main_thread->current_io_flags = O_NONBLOCK | IO_FLAGS_VALID;
  struct vl_buffer b = buffer(0);
  while (call(f, VL_DQBUF, &b) == 0)
    CHECK(call(f, VL_QBUF, &b) == 0);
  CHECK(call(f, VL_DQBUF, &b) == -11 && f->poll(f, POLLIN) == 0);
  while (!f->poll(f, POLLIN))
    sleep(1);
  CHECK(f->poll(f, POLLIN) == POLLIN && call(f, VL_DQBUF, &b) == 0);
  CHECK(call(f, VL_QBUF, &b) == 0);
  main_thread->current_io_flags = 0;
  printf("ok   non-blocking reads and poll\n");

  /* 20 ms without service fits in the queue. */
  capture(f, 4, NULL);
  irq_blocked = worker_stalled = true;
  sleep(20);
  irq_blocked = worker_stalled = false;
  capture(f, 8, NULL);
  irq_blocked = worker_stalled = true;
  sleep(300); /* This does not, but the stream recovers. */
  irq_blocked = worker_stalled = false;
  uint32_t gaps = 0;
  capture(f, 50, &gaps);
  printf("ok   late interrupts (%u pictures lost after 300 ms)\n", gaps);

  /* A pending signal ends a blocking wait. */
  while (f->poll(f, POLLIN)) {
    b = buffer(0);
    CHECK(call(f, VL_DQBUF, &b) == 0 && call(f, VL_QBUF, &b) == 0);
  }
  main_thread->pending_signals = 1ULL << 8;
  CHECK(call(f, VL_DQBUF, &b) == -512);
  main_thread->pending_signals = 0;

  int type = 1;
  CHECK(call(f, VL_STREAMOFF, &type) == 0 && cam.alternate == 0);
  CHECK(call(f, VL_DQBUF, &b) == -22);
  r.count = 0;
  CHECK(call(f, VL_REQBUFS, &r) == 0);
  CHECK(live_pages > 0); /* The mappings outlive the buffers */
  unmap();
  CHECK(live_pages == 0);

  /* Compressed, from the other file, on a bus that loses packets. */
  cam.lose = 400;
  CHECK(set_format(g, MJPG, 640, 480) == 0);
  start(g, 3);
  gaps = 0;
  capture(g, 300, &gaps);
  CHECK(cam.lost > 20 && gaps > 0);
  for (int i = 0; i < 40; i++) { /* The queue runs dry at a random point */
    irq_blocked = worker_stalled = true;
    sleep(40 + rand() % 40);
    irq_blocked = worker_stalled = false;
    capture(g, 6, &gaps);
  }
  printf("ok   compressed video, %u packets lost, %u pictures dropped, "
         "none damaged\n", cam.lost, gaps);
  cam.lose = 0;
  close_camera(g); /* Closing stops the camera */
  CHECK(cam.alternate == 0);
  unmap();
  CHECK(live_pages == 0);

  /* Many restarts leak nothing. */
  for (int i = 0; i < 20; i++) {
    CHECK(set_format(f, i & 1 ? MJPG : YUYV, 1, 1) == 0);
    start(f, 2);
    capture(f, 3, NULL);
    CHECK(call(f, VL_STREAMOFF, &type) == 0);
    r.count = 0;
    CHECK(call(f, VL_REQBUFS, &r) == 0);
    unmap();
  }
  CHECK(live_pages == 0);
  printf("ok   restarts\n");

  /* Unplugged while an application waits for a picture. */
  start(f, 4);
  capture(f, 5, NULL);
  cam.committed = 0;
  sleep(5);
  main_thread->current_io_flags = O_NONBLOCK | IO_FLAGS_VALID;
  while (call(f, VL_DQBUF, &b) == 0)
    ;
  main_thread->current_io_flags = 0;
  unplug();
  CHECK(call(f, VL_DQBUF, &b) == -19);
  CHECK(f->poll(f, POLLIN) == (POLLERR | POLLHUP));
  sleep(50);
  CHECK(!registered && !sysfs_cards && usb_video_device_reusable(&dev));
  plug(); /* The old file is still open */
  vfs_node_t *n = open_camera(false);
  CHECK(set_format(n, YUYV, 320, 240) == 0);
  for (int i = 0; i < MAPPED; i++)
    CHECK(!mapped[i] || i < 500);
  unmap();
  start(n, 4);
  capture(n, 20, NULL);
  CHECK(call(f, VL_G_CTRL, &v) == -19);
  close_camera(f);
  capture(n, 20, NULL);
  irq_on = false; /* As when a mapping drops the last reference */
  close_camera(n);
  irq_on = true;
  sleep(1100);
  CHECK(cam.alternate == 0);
  unmap();
  CHECK(live_pages == 0 && live_allocations == allocations);
  printf("ok   unplugging and plugging in again\n");
  model_check();
  printf("%s: all tests passed\n", hcd->name);
  return 0;
}
