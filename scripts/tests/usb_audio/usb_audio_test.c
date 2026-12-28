/* Host tests for USB audio playback. The controller model consumes one packet
 * per millisecond; the client keeps a fixed number of frames queued, as
 * PipeWire does. Every audible sample is non-zero, so silence is countable. */
#include "usb_audio.c"
#include "usb_audio_stream.c"

extern int printf(const char *, ...);
extern void *calloc(size_t, size_t);
extern void free(void *);

static int failures;
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("  FAIL line %d: %s\n", __LINE__, #c);                            \
      failures++;                                                              \
    }                                                                          \
  } while (0)

/* ---- kernel stubs ---- */
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) {}
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) {}
void lockdiag_spin_end(const void *l) {}
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
void hal_cpu_relax(void) {}
void hal_io_wait(void) {}
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void kprintf(const char *f, ...) {}
uint64_t lapic_timer_get_ms(void) { return 0; }
uint64_t lapic_timer_get_ticks(void) { return 0; }
void sched_yield(void) {}
void sched_wakeup(struct thread *t) {}
void *kmalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
void wait_queue_init(wait_queue_t *q) {}
dma_buffer_t *dma_alloc(size_t size, uint32_t flags) {
  dma_buffer_t *b = calloc(1, sizeof(*b));
  b->virt = calloc(1, size);
  b->phys = 0x100000;
  return b;
}
void dma_free(dma_buffer_t *b) { free(b->virt); free(b); }
int usb_control_transfer(struct usb_device *d, struct usb_control_request *r,
                         void *data, uint16_t n) { return 0; }
void alsa_emu_pcm_notify(int card) {}

/* Reached only by the boot probe, hotplug and /proc paths, not tested here. */
const char *kernel_boot_cmdline;
int alsa_emu_register_pcm_card(const char *n, void *c,
                               const struct alsa_pcm_backend_ops *o) {
  return -1;
}
bool alsa_emu_unregister_pcm_card(int i) { return true; }
void *dma_alloc_page_flags(uint32_t f, uint64_t *p) { return 0; }
void dma_free_page(void *v) {}
struct thread *sched_create_kernel_thread(void (*f)(void), struct cpu_info *c,
                                          bool b) { return 0; }
void sched_enqueue_thread(struct thread *t, struct cpu_info *c) {}
bool sched_set_priority(struct thread *t, uint8_t p, int8_t n) { return true; }
void usb_diag_printf(struct usb_diag *d, const char *f, ...) {}
void xhci_msix_watchdog(void) {}

/* ---- controller model ---- */
static struct usb_isoch_stream stream;
static struct usb_isoch_packet *ring[256];
static unsigned head, tail;
static int16_t next_expected;
static unsigned heard, silent, wrong;

struct usb_isoch_stream *usb_isoch_open(struct usb_device *d, uint8_t e,
                                        uint16_t m, uint8_t i) {
  return &stream;
}
int usb_isoch_submit(struct usb_isoch_stream *s, struct usb_isoch_packet *p) {
  CHECK((p->buffer_phys & 0xFFF) + p->length <= 4096);
  p->completed = false;
  ring[tail++ % 256] = p;
  return 0;
}
void usb_isoch_poll(struct usb_isoch_stream *s) {}
bool usb_isoch_completed(struct usb_isoch_packet *p) { return p->completed; }
bool usb_isoch_cancel(struct usb_isoch_stream *s) { head = tail; return true; }

static int16_t sample(int16_t n) { return n == 32767 ? 1 : n + 1; }

static void play_one_ms(void) {
  if (head == tail) {
    silent += 48;
    return;
  }
  struct usb_isoch_packet *p = ring[head++ % 256];
  const int16_t *s = (const int16_t *)p->buffer;
  for (int i = 0; i < 48; i++) {
    if (!s[i * 2]) {
      silent++;
      continue;
    }
    if (s[i * 2] != next_expected) wrong++;
    next_expected = sample(s[i * 2]);
    heard++;
  }
  p->completion_code = 1;
  p->actual_length = p->length;
  p->completed = true;
}

/* ---- client ---- */
static struct usb_audio_state *st = &usb_audio_states[0];
static struct usb_device dev;
static struct usb_hcd hcd;
static uint64_t written;
static int16_t next_sample;

static void client_write(unsigned frames) {
  static int16_t buf[32768 * 2];
  for (unsigned i = 0; i < frames; i++) {
    buf[i * 2] = buf[i * 2 + 1] = next_sample;
    next_sample = sample(next_sample);
  }
  CHECK(usb_audio_backend_write(st, buf, frames) == frames);
  written += frames;
}

static uint64_t delay(void) { return written - usb_audio_backend_pointer(st); }

static void begin(unsigned prefill) {
  static bool ready;
  if (!ready) {
    hcd.isoch_open = (void *)1; hcd.isoch_submit = (void *)1;
    hcd.isoch_cancel = (void *)1;
    dev.hcd = &hcd; dev.connected = true;
    st->dev = &dev;
    st->desc.max_packet_size = 192;
    st->desc.interval = 1;
    ready = true;
  }
  head = tail = heard = silent = wrong = 0;
  written = 0;
  next_sample = next_expected = 1;
  CHECK(usb_audio_backend_open(st, 48000, 2, 16) == 0);
  client_write(prefill);
  CHECK(usb_audio_backend_start(st));
  usb_audio_poll();
}

static void end(const char *name, int before) {
  usb_audio_backend_close(st);
  printf("%s %s (heard %u, silent %u, out of order %u)\n",
         failures == before ? "ok  " : "FAIL", name, heard, silent, wrong);
}

/* Less than 32 ms queued must play without silence in between. */
static void test_low_latency(unsigned quantum, unsigned target) {
  int before = failures;
  begin(target);
  for (int ms = 0; ms < 5000; ms++) {
    play_one_ms();
    usb_audio_poll();
    if (delay() + quantum <= target) client_write(quantum);
  }
  CHECK(silent == 0);
  CHECK(wrong == 0);
  end("low latency client", before);
}

/* A late driver thread must not make the position look older than it is. */
static void test_pointer_without_worker(void) {
  int before = failures;
  begin(8192);
  for (int i = 0; i < 10; i++) play_one_ms();
  CHECK(usb_audio_backend_pointer(st) == 480);
  end("position while the worker is late", before);
}

static void test_late_worker(void) {
  int before = failures;
  begin(8192);
  for (int ms = 0; ms < 2000; ms++) {
    play_one_ms();
    if (ms % 50 == 49) usb_audio_poll();
    if (delay() < 8192 - 512) client_write(512);
  }
  CHECK(silent == 0);
  CHECK(wrong == 0);
  end("worker up to 50 ms late", before);
}

/* A dry stream must play its last partial packet: alsa-lib detects an
 * underrun only once the position reaches the write pointer. */
static void test_underrun_reaches_write_pointer(void) {
  int before = failures;
  begin(1024); /* not a multiple of 48 */
  for (int ms = 0; ms < 100; ms++) {
    play_one_ms();
    usb_audio_poll();
  }
  CHECK(delay() == 0);
  CHECK(heard == 1024);
  CHECK(st->inflight > 0 && st->inflight <= 8);
  end("underrun is visible to the client", before);
}

/* While interrupts refill the stream the worker only looks in now and then.
 * Without them (EHCI, or a lost interrupt) it has to do the refilling. */
static void test_worker_sleeps(void) {
  int before = failures;
  begin(1024);
  unsigned passes = 0, wait = 0;
  for (int ms = 0; ms < 4000; ms++) {
    bool interrupts = ms < 1000 || ms >= 3000;
    play_one_ms();
    if (interrupts) usb_audio_poll();
    if (!wait) {
      wait = usb_audio_worker_pass();
      if (ms < 1000) passes++;
    }
    wait--;
    if (delay() + 256 <= 1024) client_write(256);
  }
  CHECK(passes <= 250);
  CHECK(silent == 0);
  CHECK(wrong == 0);
  usb_audio_backend_stop(st);
  CHECK(usb_audio_worker_pass() == 1000);
  CHECK(usb_audio_backend_start(st));
  CHECK(usb_audio_worker_pass() == 1 && st->inflight > 0);
  end("worker sleeps while interrupts refill", before);
}

int main(void) {
  test_low_latency(256, 1024);
  test_low_latency(512, 1200);
  test_low_latency(1024, 9216);
  test_pointer_without_worker();
  test_late_worker();
  test_underrun_reaches_write_pointer();
  test_worker_sleeps();
  printf(failures ? "%d checks failed\n" : "all tests passed\n", failures);
  return failures != 0;
}
