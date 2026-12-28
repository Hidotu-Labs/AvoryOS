/* Host tests for the Intel HDA driver.  The model follows the controller
 * specification where QEMU does not: RUN pauses and resumes the DMA engine
 * (only a stream reset rewinds it), a latched codec wake event holds the
 * interrupt asserted, and an MSI is sent only when the interrupt condition
 * goes from clear to set. */
#include <stdint.h>
unsigned model_read(unsigned reg, int size);
void model_write(unsigned reg, unsigned value, int size);
#include "hda.c"
#include "hda_playback.c"
#include "hda_vfs.c"
#include "drivers/pci/pci_irq.h"
#include "smp/smp.h"

extern int printf(const char *, ...);
extern void *calloc(size_t, size_t);
extern void *aligned_alloc(size_t, size_t);
extern void free(void *);

static int failures;
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("  FAIL line %d: %s\n", __LINE__, #c);                            \
      failures++;                                                              \
    }                                                                          \
  } while (0)

/* ---- controller model ---- */
#define SD 0x100u /* four input streams come first */
static uint8_t regs[0x400];
static uint32_t dma_pos;      /* what LPIB should read */
static uint32_t lpib_glitch;  /* subtracted from the next LPIB read */
static uint64_t wall;         /* 24 MHz */
static bool asserted;
static int messages;          /* MSIs sent and not yet handled */
static uint8_t late_status;   /* status bit raised during the next ack */
static uint32_t gain[256];
static uint32_t heard[1 << 20];
static unsigned heard_count;

#define R32(o) (*(uint32_t *)(regs + (o)))
#define R16(o) (*(uint16_t *)(regs + (o)))

static void update_irq(void) {
  uint32_t sts = 0;
  if (regs[SD + 3] & regs[SD] & 0x1C) sts |= 1u << 4;
  if (R16(0x0E) & R16(0x0C)) sts |= 1u << 30;
  sts &= R32(0x20);
  bool now = sts && (R32(0x20) >> 31);
  R32(0x24) = sts ? sts | 1u << 31 : 0;
  if (now && !asserted) messages++;
  asserted = now;
}

static uint32_t codec(uint32_t cmd) {
  unsigned nid = cmd >> 20 & 0x7F, verb = cmd >> 8 & 0xFFF, p = cmd & 0xFF;
  if ((cmd >> 16 & 0xF) == 3) gain[nid] = cmd & 0xFFFF;
  if (verb != 0xF00) return 0;
  switch (p) {
  case 0x04: return nid == 0 ? 0x00010001 : 0x00020002;
  case 0x05: return 1;
  case 0x09: return nid == 2 ? 0x0000001D : 0x00400001; /* DAC with amp; pin */
  case 0x0A: return 1u << 17 | 1u << 6;
  case 0x0C: return 1u << 4;
  case 0x12: return nid == 2 ? 0x00037F57 : 0; /* 0x57 is 0 dB, 0x7F a boost */
  }
  return 0;
}

unsigned model_read(unsigned reg, int size) {
  if (reg == 0x30) R32(0x30) = (uint32_t)wall;
  if (reg == SD + 4) {
    R32(SD + 4) = (dma_pos + R32(SD + 8) - lpib_glitch) % R32(SD + 8);
    lpib_glitch = 0;
  }
  unsigned v = 0;
  for (int i = 0; i < size; i++) v |= (unsigned)regs[reg + i] << 8 * i;
  return v;
}

void model_write(unsigned reg, unsigned v, int size) {
  for (int i = 0; i < size; i++, v >>= 8) {
    unsigned r = reg + i;
    uint8_t b = v;
    if (r == SD + 3) {
      regs[r] &= ~(b & 0x1C);
      regs[r] |= late_status;
      late_status = 0;
    } else if (r == 0x0E || r == 0x0F || r == 0x5D) {
      regs[r] &= ~b;
    } else if (r == SD && (b & 1)) {
      memset(regs + SD, 0, 0x20); /* stream reset clears the descriptor */
      regs[SD] = 1;
      dma_pos = 0;
    } else {
      regs[r] = b;
    }
  }
  if (reg == 0x68) {
    R32(0x64) = codec(R32(0x60));
    R16(0x68) = 2;
  }
  update_irq();
}

/* Let the link consume this many bytes; each 32-bit frame that is not silence
 * goes to heard[]. */
static void play(uint32_t bytes) {
  wall += (uint64_t)bytes * 24000000 / 192000;
  if (!(regs[SD] & 2)) return;
  struct hda_bdl_entry *bdl =
      (void *)(R32(SD + 0x18) | (uint64_t)R32(SD + 0x1C) << 32);
  for (; bytes; bytes -= 4) {
    struct hda_bdl_entry *e = &bdl[dma_pos / 2048];
    uint8_t *data = (void *)(e->addr_low | (uint64_t)e->addr_high << 32);
    uint32_t frame = *(uint32_t *)(data + dma_pos % 2048);
    if (frame) heard[heard_count++] = frame;
    dma_pos = (dma_pos + 4) % R32(SD + 8);
    if (dma_pos % 2048 == 0) regs[SD + 3] |= 4;
  }
  update_irq();
}

/* ---- kernel services ---- */
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) {}
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
void hal_cpu_relax(void) {}
void hal_io_wait(void) {}
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) {}
void lockdiag_spin_end(const void *l) {}
void kprintf(const char *f, ...) {}
int snprintf(char *, size_t, const char *, ...);
uint64_t pmm_get_hhdm_offset(void) { return 0; }
void *pmm_alloc_pages(size_t n) { return aligned_alloc(4096, n * 4096); }
void *kmalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
uint64_t lapic_timer_get_ticks(void) { return wall / 24000; }
void lapic_timer_sleep(uint32_t ms) {}
uint32_t lapic_get_id(void) { return 0; }
void sched_yield(void) {}
void wait_queue_init(wait_queue_t *w) {}
void wait_queue_add(wait_queue_t *w, wait_queue_entry_t *e) {}
void wait_queue_remove(wait_queue_t *w, wait_queue_entry_t *e) {}
void wait_queue_wake_all(wait_queue_t *w) {}
unsigned long copy_from_user(void *d, const void *s, unsigned long n) { return n; }
void vfs_node_init(vfs_node_t *n) {}
void fb_register_device_node(const char *n, vfs_node_t *v) {}
struct bus_type *asc_pci_bus_type(void) { return 0; }
void dm_register_driver(struct driver *d) {}
void sysfs_pci_driver_registered(struct driver *d) {}
void sysfs_pci_device_bound(struct device *d) {}

static struct pci_device pdev = {.vendor_id = 0x8086, .device_id = 0x2668};
static uint8_t config[256];
struct pci_device *pci_find_device_by_id(uint16_t v, uint16_t d) { return &pdev; }
struct pci_device *pci_find_device(uint8_t c, uint8_t s) { return &pdev; }
void *pci_map_bar(struct pci_device *d, int b, uint64_t *s) { return regs; }
bool pci_restore_bars(struct pci_device *d) { return true; }
void pci_enable_bus_mastering(struct pci_device *d) {}
uint8_t asc_pci_find_capability(struct pci_device *d, uint8_t id) {
  return id == 0x10 ? 0x70 : 0;
}
uint8_t pci_config_read8(uint8_t b, uint8_t s, uint8_t f, uint16_t r) {
  return config[r];
}
uint16_t pci_config_read16(uint8_t b, uint8_t s, uint8_t f, uint16_t r) {
  return *(uint16_t *)(config + r);
}
void pci_config_write8(uint8_t b, uint8_t s, uint8_t f, uint16_t r, uint8_t v) {
  config[r] = v;
}
void pci_config_write16(uint8_t b, uint8_t s, uint8_t f, uint16_t r,
                        uint16_t v) {
  *(uint16_t *)(config + r) = v;
}
bool irq_install_handler(uint8_t n, isr_t h, uint16_t f) { return true; }
bool pci_msi_enable(struct pci_device *d, struct pci_msi *m, uint8_t v,
                    uint8_t a) { return true; }
bool pci_irq_request_modes(struct pci_device *d, struct pci_irq *irq, const isr_t *h,
                           uint16_t n, uint8_t a, uint32_t modes) {
  return true;
}

/* ---- tests ---- */
static uint32_t next_frame = 1;
static uint32_t frames[65536];

static uint32_t feed(uint32_t bytes) {
  for (uint32_t i = 0; i < bytes / 4; i++) frames[i] = next_frame + i;
  uint32_t n = hda_queue_pcm(frames, bytes, 48000, 2, 16);
  next_frame += n / 4;
  return n;
}
static void deliver(void) {
  while (messages) {
    messages--;
    hda_isr(0);
  }
}
/* A client that keeps the queue at `depth` bytes, for `ms` of playback. */
static void run(uint32_t depth, unsigned ms) {
  for (unsigned i = 0; i < ms; i++) {
    play(192);
    deliver();
    if (i % 5 == 0) {
      uint32_t d = hda_get_delay_bytes();
      if (d < depth) feed(depth - d);
    }
  }
}
static void begin(const char *name) {
  printf("%s\n", name);
  hda_reset_stream();
  messages = 0;
  heard_count = 0;
  next_frame = 1;
}
/* Everything heard so far is the fed sequence, in order, with no gap. */
static bool in_order(void) {
  for (unsigned i = 0; i < heard_count; i++)
    if (heard[i] != i + 1) {
      printf("  frame %u: expected %u, heard %u\n", i, i + 1, heard[i]);
      return false;
    }
  return heard_count > 0;
}

int main(void) {
  R16(0x00) = 0x4401;
  R16(0x0E) = 1;    /* codec 0 announced itself */
  R16(0x0C) = 0x7F; /* wake enables survive a controller reset */
  config[0x44] = 0x07;
  *(uint16_t *)(config + 0x78) = 0x2810;

  printf("init\n");
  hda_init();
  CHECK(hda_is_present());
  CHECK((config[0x44] & 7) == 0);
  CHECK(!(*(uint16_t *)(config + 0x78) & 0x800));
  CHECK((gain[2] & 0xFF) == 0x57); /* 0 dB, not maximum boost */
  CHECK(!asserted);
  hda_set_queue_limit(65536);

  begin("steady playback");
  feed(8192);
  run(8192, 2000);
  CHECK(in_order());
  CHECK(heard_count >= 2000 * 48 - 1);

  begin("restart after stopping mid-ring");
  feed(8192);
  run(8192, 73);
  begin("  second start");
  feed(8192);
  run(8192, 500);
  CHECK(in_order());

  begin("position register steps back");
  feed(16384);
  for (int i = 0; i < 200; i++) {
    run(16384, 7);
    lpib_glitch = 64;
    (void)hda_get_delay_bytes();
    if (hda_get_delay_bytes() < 8192) { CHECK(!"queue was dropped"); break; }
  }
  CHECK(in_order());

  begin("service gap longer than the ring");
  feed(16384);
  run(16384, 50);
  play(HDA_HW_BYTES + 12288);
  messages = 0; /* interrupt lost */
  uint64_t before = hda_get_played_bytes();
  (void)hda_get_delay_bytes();
  CHECK(hda_get_played_bytes() - before >= HDA_HW_BYTES + 12288);
  CHECK(hda_get_delay_bytes() == 0);

  begin("status raised during acknowledge");
  feed(16384);
  run(16384, 30);
  late_status = 0x08; /* FIFO error lands while BCIS is being cleared */
  run(16384, 100);
  CHECK(!asserted);
  CHECK(in_order());

  printf(failures ? "HDA: %d FAILED\n" : "HDA: all passed\n", failures);
  return failures != 0;
}
