/* ===========================================================================
 * lockdiag — who is stopped, who is waiting on them, and what they hold.
 *
 * Before this file, a hang produced nothing: serial.log simply ended.  The
 * shootdown ack watchdog (mm/tlb_shootdown.c) was the only timeout anywhere in
 * the kernel, so every other stall — a spin inside a page fault, a lost futex
 * wake, a reap worker that never gets to run — looked identical from the
 * outside: a dead screen and a silent serial line.
 *
 * What this does:
 *
 *   - Every CPU stamps a heartbeat from its own LAPIC timer tick.  The tick is
 *     the one thing a healthy kernel always returns to, so a stale stamp means
 *     that core has not left a non-maskable context in LOCKDIAG_HUNG_CPU_MS.
 *   - Any live core that notices a stale stamp claims the report (one atomic
 *     exchange) and probes every other core with an IPI.  A core answers the
 *     probe only if it can take interrupts, so the probe separates "slow" from
 *     "masked and spinning", which is the distinction that matters.
 *   - The report is printed with serial_write_sync() only.  It takes no locks
 *     at all: the lock that hung the machine may be serial_lock, and calling
 *     kprintf() here would hang the report too and leave the log ending
 *     mid-sentence — which is the failure mode this file exists to remove.
 *   - Stuck cores cannot cooperate, so their state is read from memory the way
 *     a debugger would: cpu_info, its current thread, the per-thread ktrack
 *     breadcrumb and last syscall, and a scan of that core's kernel stack for
 *     return addresses (the same best-effort unwind cpu/kpf_dump.c uses,
 *     because the kernel is built at -O2 without frame pointers).
 *
 * Cost when nothing is wrong: a couple of stores per timer tick, a few relaxed
 * atomics per futex operation, and nothing at all in the allocation paths.
 * =========================================================================== */

#include "lockdiag_internal.h"

#if LOCKDIAG


/* The kernel image is linked at this base; anything at or above it is kernel
 * code, which is the filter the stack scans use to spot return addresses. */
#define KERNEL_IMAGE_BASE 0xFFFFFFFF80000000ULL

/* --- spotlighted locks --------------------------------------------------- */

lockdiag_spot_t g_spots[LOCKDIAG_SPOT_COUNT] = {
    [LOCKDIAG_SPOT_VMM] = {.name = "vmm_lock"},
    [LOCKDIAG_SPOT_SHOOTDOWN] = {.name = "shootdown_lock"},
    [LOCKDIAG_SPOT_GPU_POLL] = {.name = "gpu_poll_lock"},
    [LOCKDIAG_SPOT_GPU_PRESENT] = {.name = "gpu_present_lock"},
    [LOCKDIAG_SPOT_GPU_CURSOR] = {.name = "gpu_cursor_lock"},
    [LOCKDIAG_SPOT_GPU_SHAPE] = {.name = "gpu_cursor_shape_lock"},
};

const char *lockdiag_spot_name(int id) {
  if (id < 0 || id >= LOCKDIAG_SPOT_COUNT)
    return "?";
  return g_spots[id].name ? g_spots[id].name : "?";
}

lockdiag_spot_t *lockdiag_spot(int id) {
  if (id < 0 || id >= LOCKDIAG_SPOT_COUNT)
    return (lockdiag_spot_t *)0;
  return &g_spots[id];
}

void lockdiag_spot_take(int id, uint64_t wait_cycles, uint64_t ip) {
  if (id < 0 || id >= LOCKDIAG_SPOT_COUNT)
    return;
  lockdiag_spot_t *s = &g_spots[id];
  struct cpu_info *c = cpu_get_current();

  __atomic_add_fetch(&s->acquires, 1, __ATOMIC_RELAXED);
  if (wait_cycles) {
    /* Only the contended path pays for the max/CAS bookkeeping. */
    lockdiag_stat_max(&s->max_wait_cycles, wait_cycles);
    uint64_t mhz = tsc_get_mhz();
    if (mhz &&
        wait_cycles > LOCKDIAG_TICKS_PER_MS(mhz) * LOCKDIAG_SLOW_ACQUIRE_MS)
      __atomic_add_fetch(&s->slow_waits, 1, __ATOMIC_RELAXED);
  }

  /* Nested acquisition by the same owner keeps the original timestamp: the
   * interesting question is how long the lock has been held in total. */
  if (__atomic_add_fetch(&s->depth, 1, __ATOMIC_RELAXED) != 1)
    return;

  __atomic_store_n(&s->owner_cpu, c ? c->cpu_id : 0xFFFFFFFFULL,
                   __ATOMIC_RELAXED);
  struct thread *t = c ? c->current_thread : (struct thread *)0;
  __atomic_store_n(&s->owner_tid, t ? t->tid : 0xFFFFFFFFULL, __ATOMIC_RELAXED);
  __atomic_store_n(&s->taken_ip, ip, __ATOMIC_RELAXED);
  __atomic_store_n(&s->taken_tsc, rdtsc(), __ATOMIC_RELEASE);
}

void lockdiag_spot_drop(int id) {
  if (id < 0 || id >= LOCKDIAG_SPOT_COUNT)
    return;
  lockdiag_spot_t *s = &g_spots[id];

  uint64_t depth = __atomic_load_n(&s->depth, __ATOMIC_RELAXED);
  if (depth == 0)
    return; /* released without a recorded acquisition (untracked path) */
  if (depth > 1) {
    __atomic_sub_fetch(&s->depth, 1, __ATOMIC_RELAXED);
    return;
  }
  uint64_t taken = __atomic_load_n(&s->taken_tsc, __ATOMIC_RELAXED);
  if (taken)
    lockdiag_stat_max(&s->max_hold_cycles, rdtsc() - taken);
  __atomic_store_n(&s->taken_tsc, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&s->owner_cpu, 0xFFFFFFFFULL, __ATOMIC_RELEASE);
  __atomic_store_n(&s->depth, 0, __ATOMIC_RELEASE);
}

bool lockdiag_spot_held_by_self(int id) {
  if (id < 0 || id >= LOCKDIAG_SPOT_COUNT)
    return false;
  struct cpu_info *c = cpu_get_current();
  if (!c || !__atomic_load_n(&g_spots[id].depth, __ATOMIC_ACQUIRE))
    return false;
  return __atomic_load_n(&g_spots[id].owner_cpu, __ATOMIC_ACQUIRE) ==
         c->cpu_id;
}

/* vmm_lock is held while we wait for shootdown acknowledgements: every remote
 * core takes its page fault handler through that same lock, so it is waiting
 * for an acknowledgement that core can no longer send. */
bool lockdiag_self_holds_vmm_lock(uint32_t self_id) {
  return vmm_cpu_holds_lock(self_id) ||
         lockdiag_spot_held_by_self(LOCKDIAG_SPOT_VMM);
}
struct g_stats_def g_stats[MAX_CPUS];

lockdiag_stats_t *lockdiag_stats(void) {
  struct cpu_info *c = cpu_get_current();
  return &g_stats[c && c->cpu_id < MAX_CPUS ? c->cpu_id : 0].s;
}

spin_wait_t g_spin_wait[MAX_CPUS];

void lockdiag_spin_begin(const void *lock, uint64_t ip) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= MAX_CPUS)
    return;
  spin_wait_t *w = &g_spin_wait[c->cpu_id];
  w->lock = (uint64_t)lock;
  w->ip = ip;
  w->since_tsc = rdtsc();
  __atomic_store_n(&w->active, 1, __ATOMIC_RELEASE);
}

void lockdiag_spin_end(const void *lock) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= MAX_CPUS)
    return;
  spin_wait_t *w = &g_spin_wait[c->cpu_id];
  /* Only clear our own wait: an interrupt may have nested another contended
   * acquire on this CPU in between, and that one's record must survive. */
  if (__atomic_load_n(&w->lock, __ATOMIC_RELAXED) == (uint64_t)lock)
    __atomic_store_n(&w->active, 0, __ATOMIC_RELEASE);
}

bool lockdiag_get_spin_wait(uint32_t cpu_id, uint64_t *lock_out, uint64_t *ip_out, uint64_t *since_tsc_out) {
  if (cpu_id >= MAX_CPUS)
    return false;
  const spin_wait_t *w = &g_spin_wait[cpu_id];
  if (__atomic_load_n(&w->active, __ATOMIC_ACQUIRE) && w->lock) {
    if (lock_out) *lock_out = w->lock;
    if (ip_out) *ip_out = w->ip;
    if (since_tsc_out) *since_tsc_out = w->since_tsc;
    return true;
  }
  return false;
}

/* --- wait-queue holder tracking ----------------------------------------- */

/* A queue lock is held with interrupts masked, so the CPU that took it also
 * drops it and each CPU can keep its own list. One table for all CPUs was
 * searched three times for each sleep and wake-up, under the queue's lock. */
#define WQ_HOLD_SLOTS 4 /* queue locks one CPU can hold inside each other */

typedef struct {
  volatile uint64_t wq;
  volatile uint64_t tid;
  volatile uint64_t since_tsc;
  volatile uint64_t ip;
} wq_hold_t;

static struct {
  wq_hold_t slot[WQ_HOLD_SLOTS];
} __attribute__((aligned(64))) g_wq_holds[MAX_CPUS];

void lockdiag_wq_take(const void *wq, uint64_t ip) {
  struct cpu_info *c = cpu_get_current();
  if (!wq || !c || c->cpu_id >= MAX_CPUS)
    return;
  wq_hold_t *h = g_wq_holds[c->cpu_id].slot;
  for (int i = 0; i < WQ_HOLD_SLOTS; i++, h++) {
    if (h->wq)
      continue;
    h->tid = c->current_thread ? c->current_thread->tid : 0xFFFFFFFFULL;
    h->ip = ip;
    h->since_tsc = rdtsc();
    __atomic_store_n(&h->wq, (uint64_t)wq, __ATOMIC_RELEASE);
    return;
  }
  /* List full: this is a diagnostic, not correctness. */
}

void lockdiag_wq_drop(const void *wq) {
  struct cpu_info *c = cpu_get_current();
  if (!wq || !c || c->cpu_id >= MAX_CPUS)
    return;
  wq_hold_t *h = g_wq_holds[c->cpu_id].slot;
  for (int i = 0; i < WQ_HOLD_SLOTS; i++, h++) {
    if (h->wq == (uint64_t)wq) {
      __atomic_store_n(&h->wq, 0, __ATOMIC_RELEASE);
      return;
    }
  }
}

/* Printed with the report: for every queue currently inside a wait_queue_*
 * critical section, who is in there and for how long.  A holder that is a
 * zombie, or that holds one of these for seconds, is the answer to "why can
 * nobody wake this queue". */
void dump_wq_holds(uint64_t now_tsc, uint64_t mhz) {
  int any = 0;
  for (uint32_t i = 0; i < MAX_CPUS * WQ_HOLD_SLOTS; i++) {
    const wq_hold_t *h = &g_wq_holds[i / WQ_HOLD_SLOTS].slot[i % WQ_HOLD_SLOTS];
    uint64_t wq = __atomic_load_n(&h->wq, __ATOMIC_ACQUIRE);
    if (!wq)
      continue;
    if (!any) {
      ld_str("\n[LOCKDIAG] wait-queue holders:");
      any = 1;
    }
    ld_str("\n[LOCKDIAG]   wq=0x");
    ld_hex(wq);
    ld_str(" held by tid=");
    ld_dec(h->tid);
    ld_str(" cpu=");
    ld_dec(i / WQ_HOLD_SLOTS);
    ld_str(" for=");
    ld_dec(cycles_to_ms(now_tsc - h->since_tsc, mhz));
    ld_str("ms entered-at=");
    ld_hex(h->ip);
  }
  if (!any)
    ld_str("\n[LOCKDIAG] wait-queue holders: none");
}

/* --- heartbeats and probe state ----------------------------------------- */

volatile uint64_t hb_tsc[MAX_CPUS];
volatile uint64_t hb_ticks[MAX_CPUS];

volatile uint8_t probe_vector_state; /* 0 = no vector allocated yet */

uint64_t g_init_tsc;

#if LOCKDIAG_OWNER
holds_t g_holds[MAX_CPUS];
#endif
#define LD_SCR_MARGIN_X 12u
#define LD_SCR_MARGIN_Y 12u
#define LD_SCR_LINE_H   16u
#define LD_SCR_BG       0x00101820u
#define LD_SCR_FG       0x00E8F0F8u
#define LD_SCR_HDR      0x00FFD166u

static char ld_scr_buf[LD_SCR_MAX_ROWS][LD_SCR_MAX_COLS];
uint16_t ld_scr_len[LD_SCR_MAX_ROWS];
uint32_t ld_scr_row;
uint32_t ld_scr_col;
uint32_t ld_scr_dropped;
uint32_t ld_scr_max_rows = LD_SCR_MAX_ROWS;
uint32_t ld_scr_max_cols = LD_SCR_MAX_COLS;
bool ld_scr_capturing;
bool ld_scr_fresh; /* this report has not been drawn yet */
volatile uint32_t ld_scr_overlay_active;
volatile uint32_t ld_scr_rendering;
volatile uint64_t ld_scr_last_refresh_tsc;

void ld_emit(const char *s, size_t n) {
  if (!s || !n)
    return;
  serial_write_sync(s, n);
  klog_ring_write(s, n); /* readable via /proc/klog without serial */
  if (!ld_scr_capturing)
    return;

  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == '\r')
      continue;
    if (c == '\n') {
      if (ld_scr_row < ld_scr_max_rows) {
        ld_scr_row++;
        ld_scr_col = 0;
      } else {
        ld_scr_dropped++;
      }
      continue;
    }
    if (ld_scr_row >= ld_scr_max_rows)
      continue;
    if (ld_scr_col >= ld_scr_max_cols) {
      ld_scr_row++;
      ld_scr_col = 0;
      if (ld_scr_row >= ld_scr_max_rows) {
        ld_scr_dropped++;
        continue;
      }
    }
    ld_scr_buf[ld_scr_row][ld_scr_col++] = c;
    ld_scr_len[ld_scr_row] = (uint16_t)ld_scr_col;
  }
}

static inline void ld_fb_put(void *fb_vaddr, uint32_t fb_pitch, bool use_drm,
                             uint32_t x, uint32_t y, uint32_t rgb) {
  if (fb_vaddr) {
    volatile uint32_t *row_ptr =
        (volatile uint32_t *)((volatile uint8_t *)fb_vaddr +
                              (size_t)y * fb_pitch);
    row_ptr[x] = rgb;
  } else if (use_drm) {
    linuxkpi_drm_direct_put_pixel(x, y, rgb);
  }
}

static bool ld_scr_render_inner(void) {
  ld_scr_capturing = false;

  unsigned int fb_w = 0, fb_h = 0, fb_pitch = 0;
  void *fb_vaddr = NULL;
  bool use_drm = linuxkpi_drm_direct_begin(&fb_w, &fb_h, &fb_pitch, &fb_vaddr);
  bool use_vgpu = false;
  if (!use_drm)
    use_vgpu = virtio_gpu_direct_begin(&fb_w, &fb_h, &fb_pitch, &fb_vaddr);
  if (!use_drm && !use_vgpu) {
    if (fb_get_bpp() != 32)
      return false;
    fb_vaddr = fb_get_base();
    fb_w = fb_get_width();
    fb_h = fb_get_height();
    fb_pitch = fb_get_pitch();
    if (!fb_vaddr)
      return false;
  }

  if (fb_w < 320 || fb_h < 200 || fb_pitch < fb_w * 4)
    return false;

  uint32_t total_rows = ld_scr_row + (ld_scr_col > 0 ? 1u : 0u);
  if (total_rows == 0)
    return false;

  uint32_t vis_rows = (fb_h > LD_SCR_MARGIN_Y * 2)
                          ? (fb_h - LD_SCR_MARGIN_Y * 2) / LD_SCR_LINE_H
                          : 0;
  uint32_t vis_cols = (fb_w > LD_SCR_MARGIN_X * 2)
                          ? (fb_w - LD_SCR_MARGIN_X * 2) / 8u
                          : 0;
  if (vis_rows == 0 || vis_cols == 0)
    return false;
  if (vis_rows > LD_SCR_MAX_ROWS)
    vis_rows = LD_SCR_MAX_ROWS;
  if (vis_cols > LD_SCR_MAX_COLS)
    vis_cols = LD_SCR_MAX_COLS;

  uint32_t drawn_rows = total_rows < vis_rows ? total_rows : vis_rows;
  uint32_t extra_lines = ld_scr_dropped +
                         (total_rows > vis_rows ? total_rows - vis_rows : 0);

  if (extra_lines > 0 && drawn_rows > 0) {
    uint32_t last = drawn_rows - 1;
    const char *pre = "[LOCKDIAG] ... truncated (+";
    const char *suf = " more lines on serial)";
    uint32_t p = 0;
    while (pre[p] && p < vis_cols) {
      ld_scr_buf[last][p] = pre[p];
      p++;
    }
    char digits[16];
    int d = 0;
    uint32_t n = extra_lines;
    do {
      digits[d++] = (char)('0' + (n % 10));
      n /= 10;
    } while (n && d < (int)sizeof(digits));
    while (d > 0 && p < vis_cols)
      ld_scr_buf[last][p++] = digits[--d];
    for (uint32_t k = 0; suf[k] && p < vis_cols; k++)
      ld_scr_buf[last][p++] = suf[k];
    ld_scr_len[last] = (uint16_t)p;
  }

  /* Clear top margin band for the report. */
  for (uint32_t y = 0; y < LD_SCR_MARGIN_Y; y++) {
    for (uint32_t x = 0; x < fb_w; x++)
      ld_fb_put(fb_vaddr, fb_pitch, use_drm, x, y, LD_SCR_BG);
  }

  for (uint32_t r = 0; r < drawn_rows; r++) {
    uint32_t base_y = LD_SCR_MARGIN_Y + r * LD_SCR_LINE_H;
    uint32_t len = ld_scr_len[r];
    if (len > vis_cols)
      len = vis_cols;

    uint32_t fg = LD_SCR_FG;
    if (len >= 18 &&
        ((ld_scr_buf[r][11] == '=' && ld_scr_buf[r][12] == '=') ||
         (ld_scr_buf[r][11] == 'r' && ld_scr_buf[r][12] == 'e' &&
          ld_scr_buf[r][13] == 'a' && ld_scr_buf[r][14] == 's'))) {
      fg = LD_SCR_HDR;
    }

    for (uint32_t gy = 0; gy < LD_SCR_LINE_H; gy++) {
      uint32_t py = base_y + gy;
      for (uint32_t x = 0; x < LD_SCR_MARGIN_X; x++)
        ld_fb_put(fb_vaddr, fb_pitch, use_drm, x, py, LD_SCR_BG);

      uint32_t px = LD_SCR_MARGIN_X;
      for (uint32_t c = 0; c < len; c++, px += 8u) {
        const uint8_t *glyph = font_get_glyph((uint8_t)ld_scr_buf[r][c]);
        uint8_t bits = glyph ? glyph[gy] : 0;
        for (uint32_t gx = 0; gx < 8u; gx++) {
          uint32_t col = (bits & (0x80u >> gx)) ? fg : LD_SCR_BG;
          ld_fb_put(fb_vaddr, fb_pitch, use_drm, px + gx, py, col);
        }
      }
      for (uint32_t x = px; x < fb_w; x++)
        ld_fb_put(fb_vaddr, fb_pitch, use_drm, x, py, LD_SCR_BG);
    }
  }

  uint32_t bottom_start = LD_SCR_MARGIN_Y + drawn_rows * LD_SCR_LINE_H;
  uint32_t bottom_end = bottom_start + LD_SCR_MARGIN_Y;
  /* Clear what an older report or the console left in a buffer of our own. */
  if (bottom_end > fb_h ||
      (use_drm && ld_scr_fresh && linuxkpi_drm_direct_is_private()))
    bottom_end = fb_h;
  ld_scr_fresh = false;
  for (uint32_t y = bottom_start; y < bottom_end; y++) {
    for (uint32_t x = 0; x < fb_w; x++)
      ld_fb_put(fb_vaddr, fb_pitch, use_drm, x, y, LD_SCR_BG);
  }

  if (use_drm) {
    linuxkpi_drm_direct_flush();
  } else if (use_vgpu) {
    __asm__ volatile("sfence" ::: "memory");
    virtio_gpu_direct_flush(0, 0, fb_w, bottom_end);
  } else {
    __asm__ volatile("sfence" ::: "memory");
  }
  return true;
}

void ld_scr_render(void) {
  if (__atomic_exchange_n(&ld_scr_rendering, 1, __ATOMIC_ACQUIRE))
    return;
  if (ld_scr_render_inner()) {
    __atomic_store_n(&ld_scr_last_refresh_tsc, rdtsc(), __ATOMIC_RELEASE);
    __atomic_store_n(&ld_scr_overlay_active, 1, __ATOMIC_RELEASE);
  }
  __atomic_store_n(&ld_scr_rendering, 0, __ATOMIC_RELEASE);
}

void ld_str(const char *s) {
  extern void vfs_rcu_poll(void);
  extern void tlb_shootdown_poll(void);
  vfs_rcu_poll();
  tlb_shootdown_poll();
  size_t n = 0;
  while (s[n])
    n++;
  ld_emit(s, n);
}

void ld_hex(uint64_t v) {
  static const char hex[] = "0123456789ABCDEF";
  char buf[19];
  buf[0] = '0';
  buf[1] = 'x';
  for (unsigned i = 0; i < 16; i++)
    buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xF];
  ld_emit(buf, 18);
}

void ld_dec(uint64_t v) {
  char buf[24];
  int i = (int)sizeof(buf);
  do {
    buf[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v != 0 && i > 0);
  ld_emit(&buf[i], (size_t)(sizeof(buf) - (size_t)i));
}

#endif /* LOCKDIAG */
