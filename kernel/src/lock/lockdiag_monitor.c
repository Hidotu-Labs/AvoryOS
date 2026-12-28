#include "lockdiag_internal.h"

#if LOCKDIAG


/* One-shot: once a hang has been reported the box is frozen on purpose, and a
 * second report would only interleave with the first. */
static volatile uint32_t report_latched;
static volatile uint8_t inside_reporter[MAX_CPUS];
static volatile uint64_t ld_scr_last_hold_tsc;

/* A page flip replaces the report at the next vblank. Showing it again well
 * within one frame keeps it steady over a game that still runs. Any CPU may do
 * this; the redraw every 200 ms only repairs the text. */
static void ld_scr_hold(uint64_t now, uint64_t mhz) {
  uint64_t last = __atomic_load_n(&ld_scr_last_hold_tsc, __ATOMIC_RELAXED);
  if (now < last || now - last < LOCKDIAG_TICKS_PER_MS(mhz) * 3ULL)
    return;
  if (__atomic_exchange_n(&ld_scr_rendering, 1, __ATOMIC_ACQUIRE))
    return;
  __atomic_store_n(&ld_scr_last_hold_tsc, now, __ATOMIC_RELAXED);
  if (__atomic_load_n(&ld_scr_overlay_active, __ATOMIC_ACQUIRE))
    linuxkpi_drm_direct_hold();
  __atomic_store_n(&ld_scr_rendering, 0, __ATOMIC_RELEASE);
}

/* --- detector ----------------------------------------------------------- */

static void reason_stuck_cpu(char *out, size_t outsz, uint32_t victim) {
  const char *pre = "cpu ";
  size_t d = 0;
  while (pre[d] && d + 1 < outsz) {
    out[d] = pre[d];
    d++;
  }
  char digits[8];
  int nd = 0;
  uint32_t v = victim;
  do {
    digits[nd++] = (char)('0' + (v % 10));
    v /= 10;
  } while (v && nd < (int)sizeof(digits));
  while (nd && d + 1 < outsz)
    out[d++] = digits[--nd];
  const char *post = " stopped taking timer ticks";
  for (int i = 0; post[i] && d + 1 < outsz; i++)
    out[d++] = post[i];
  out[d] = '\0';
}

/* --- on-demand report: type "dump" on the serial console ------------------
 *
 * The keyboard trigger depends on the whole USB/xHCI path being alive, and it
 * is polled from the BSP's timer tick - measured on a frozen desktop, pressing
 * right-Ctrl produced nothing because that poll had stopped.  Serial input is
 * independent of USB, X, and the graphics stack, and any CPU that is still
 * taking ticks can read it, so this works when the keyboard path is dead.
 *
 * A four-character sliding window means the word has to be typed, not
 * stumbled into.
 *
 * The CPUs share one poll every SERIAL_TRIGGER_POLL_MS: whichever ticks first
 * once it is due takes it, so a hung CPU cannot stop the polling. A port read
 * on every tick is not free: it is a slow bus cycle on hardware, and under KVM
 * an exit to the device model, where the host may flush the branch predictors
 * the interrupted program had trained. The UART's 16-byte FIFO holds what is
 * typed in between. */
#define SERIAL_TRIGGER_POLL_MS 100ULL

static void check_serial_trigger(void) {
  static char window[4];
  static unsigned n;
  static uint64_t last_poll;

  uint64_t mhz = tsc_get_mhz();
  if (mhz) { /* before the clock is calibrated, poll on every tick */
    uint64_t last = __atomic_load_n(&last_poll, __ATOMIC_RELAXED);
    uint64_t now = rdtsc();
    /* Signed: another CPU may have polled after this one read its TSC. A TSC
     * that restarted (resume from S3) is far behind and polls again. */
    int64_t since = (int64_t)(now - last);
    int64_t period = (int64_t)(LOCKDIAG_TICKS_PER_MS(mhz) * SERIAL_TRIGGER_POLL_MS);
    if (since < period && since > -period)
      return;
    if (!__atomic_compare_exchange_n(&last_poll, &last, now, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return;
  }

  /* Bounded per tick.  On boards whose SuperIO does not decode COM1, the
   * line-status register floats high and reads 0xFF: every poll looks like a
   * received byte and never clears.  An unbounded drain here hangs the timer
   * ISR forever on the very first tick.  A real UART delivers at most a few
   * characters per millisecond, so a small budget loses nothing. */
  for (int budget = 0; budget < 64; budget++) {
    int c = serial_try_get_char();
    if (c < 0)
      return;
    if (c == '\r' || c == '\n')
      continue;
    if (c >= 'A' && c <= 'Z')
      c = c - 'A' + 'a';
    if (n < 4)
      window[n++] = (char)c;
    else {
      window[0] = window[1];
      window[1] = window[2];
      window[2] = window[3];
      window[3] = (char)c;
    }
    if (n == 4 && window[0] == 'd' && window[1] == 'u' && window[2] == 'm' &&
        window[3] == 'p') {
      n = 0;
      lockdiag_dump_all("manual trigger: the word 'dump' on the serial console");
    } else if (n == 4 && window[0] == 'd' && window[1] == 'i' && window[2] == 'a' &&
               window[3] == 'g') {
      n = 0;
      extern void sysdiag_dump_report(void);
      sysdiag_dump_report();
    }
  }
}

void lockdiag_tick(void) {
  /* Before any gating: the serial trigger must work even during the detector's
   * startup grace period. */
  check_serial_trigger();

  struct cpu_info *self = cpu_get_current();
  if (!self || self->cpu_id >= MAX_CPUS)
    return;

  uint64_t now = rdtsc();
  __atomic_store_n(&hb_tsc[self->cpu_id], now, __ATOMIC_RELAXED);
  __atomic_add_fetch(&hb_ticks[self->cpu_id], 1, __ATOMIC_RELAXED);

  uint64_t mhz = tsc_get_mhz();
  if (!mhz || !probe_vector_state)
    return; /* early boot: no calibrated clock to compare against yet */

  if (__atomic_load_n(&ld_scr_overlay_active, __ATOMIC_ACQUIRE) &&
      !__atomic_load_n(&report_active, __ATOMIC_ACQUIRE))
    ld_scr_hold(now, mhz);

  /* Keep the on-screen overlay visible over live Xorg repaints/page-flips
   * until dismissed with ESC. */
  if (self->cpu_id == 0 &&
      __atomic_load_n(&ld_scr_overlay_active, __ATOMIC_ACQUIRE) &&
      !__atomic_load_n(&report_active, __ATOMIC_ACQUIRE)) {
    uint64_t last_ref =
        __atomic_load_n(&ld_scr_last_refresh_tsc, __ATOMIC_RELAXED);
    if (now >= last_ref &&
        now - last_ref >= LOCKDIAG_TICKS_PER_MS(mhz) * 200ULL) {
      ld_scr_render();
    }
  }

  /* Give AP bring-up time to start ticking before calling a silent core dead.
   * 10s is minutes below where a real stall matters here. */
  if (now - g_init_tsc < LOCKDIAG_TICKS_PER_MS(mhz) * 10000ULL)
    return;

  if (inside_reporter[self->cpu_id])
    return;

  uint64_t stale = LOCKDIAG_TICKS_PER_MS(mhz) * LOCKDIAG_HUNG_CPU_MS;
  uint32_t count = cpu_get_count();
  uint32_t victim = 0xFFFFFFFFU;

  for (uint32_t i = 0; i < count && i < MAX_CPUS; i++) {
    if (i == self->cpu_id)
      continue;
    struct cpu_info *c = cpu_get_info(i);
    if (!c || (c->status != CPU_STATUS_ONLINE && c->status != CPU_STATUS_BSP))
      continue;
    uint64_t last = __atomic_load_n(&hb_tsc[i], __ATOMIC_RELAXED);
    if (last == 0)
      continue; /* never ticked: bring-up problem, not an attributable hang */
    if (now > last && now - last > stale) {
      victim = i;
      break;
    }
  }

#if LOCKDIAG_STUCK_TASK_MS
  /* Periodic waiter enumeration: compiled out by default, see
   * LOCKDIAG_STUCK_TASK_MS in lockdiag.h (idle worker pools parked
   * forever are normal, so this only helps when you already know the
   * desktop is wedged). */
  /* Hung futex waiters are looked for whether or not a core is stuck: a lost
   * wakeup freezes a process rather than a CPU, and that is the other half of
   * the "the whole machine just stopped" reports. */
  static uint64_t next_scan_ms;
  uint64_t now_ms = lapic_timer_get_ms();
  if (victim == 0xFFFFFFFFU && now_ms && now_ms >= next_scan_ms) {
    next_scan_ms = now_ms + 1000ULL;
    /* Candidates are collected under tid_lock and printed after releasing it,
     * so serial_lock is never taken underneath tid_lock — the inversion the
     * double-free warning in mm/heap.c still has. */
    struct {
      uint32_t tid, tgid, bucket;
      uint64_t ms, wakes, nomatch;
      char comm[17];
    } cand[4];
    int cand_n = 0;

    if (spinlock_try_acquire(&tid_lock)) {
      for (const struct thread *t = global_thread_list; t; t = t->global_next) {
        if (!t->in_futex_wait || !t->blocked_since_ms)
          continue;
        /* Once per park, not once per second.  Without this the same four idle
         * worker threads printed a fresh "stuck waiter" line every tick and the
         * warning became the noise it is meant to distinguish. */
        if (t->blocked_reported)
          continue;
        if (now_ms < t->blocked_since_ms)
          continue;
        if (now_ms - t->blocked_since_ms < LOCKDIAG_STUCK_TASK_MS)
          continue;
        if (cand_n < (int)(sizeof(cand) / sizeof(cand[0]))) {
          cand[cand_n].tid = t->tid;
          cand[cand_n].tgid = t->tgid;
          cand[cand_n].ms = now_ms - t->blocked_since_ms;
          cand[cand_n].bucket = t->futex_bucket;
          cand[cand_n].wakes = 0;
          cand[cand_n].nomatch = 0;
          futex_bucket_stats(t->futex_bucket, &cand[cand_n].wakes,
                             &cand[cand_n].nomatch);
          for (int c = 0; c < 16; c++) {
            char ch = t->comm[c];
            cand[cand_n].comm[c] = (ch >= 0x20 && ch < 0x7F) ? ch : '\0';
          }
          cand[cand_n].comm[16] = '\0';
          /* Cleared again by futex_wait() on the next park, so a thread that
           * parks and wakes repeatedly is still reported once per park. */
          ((struct thread *)t)->blocked_reported = 1;
          cand_n++;
        }
      }
      spinlock_release(&tid_lock);
    }

    for (int i = 0; i < cand_n; i++) {
      __atomic_add_fetch(&lockdiag_stats()->stuck_task_reports, 1, __ATOMIC_RELAXED);
      ld_str("\n[LOCKDIAG] parked futex waiter: tid=");
      ld_dec(cand[i].tid);
      ld_str(" tgid=");
      ld_dec(cand[i].tgid);
      ld_str(" comm='");
      ld_str(cand[i].comm);
      ld_str("' blocked=");
      ld_dec(cand[i].ms);
      ld_str("ms bucket=");
      ld_dec(cand[i].bucket);
      ld_str(" wake-attempts=");
      ld_dec(cand[i].wakes);
      ld_str(" consumed-wakes=");
      ld_dec(cand[i].nomatch);
      /* Be careful reading the two counters: they are per *bucket*, and a
       * bucket is shared by every futex whose hash lands in it (256 buckets),
       * so a nonzero wake-attempts says nothing about this particular waiter.
       * The one bucket-level event that is genuinely damning is a wake that
       * matched a waiter and found it already unblocked: the handoff was
       * dropped. Whether a long park is otherwise a stall or a worker pool
       * asleep on an empty queue is not knowable from here - only the owning
       * thread's futex word would say, and that lives in user memory. */
      if (cand[i].nomatch)
        ld_str("  => SUSPECT: a FUTEX_WAKE matched a waiter here and found it "
               "already unblocked (dropped handoff)\n");
      else if (cand[i].wakes == 0)
        ld_str("  => no FUTEX_WAKE has hashed to this bucket since boot\n");
      else
        ld_str("  => no dropped handoff recorded (wake-attempts are per bucket,"
               " shared with unrelated futexes)\n");
    }
  }

#endif /* LOCKDIAG_STUCK_TASK_MS */

  if (victim == 0xFFFFFFFFU)
    return;

  /* A core that stopped ticking is not necessarily hung: the timer is armed
   * one-shot per deadline and the idle loops only add a 1 s fallback tick, so
   * a core can sit between ticks for a moment.  The probe is the arbiter:
   * only a core that cannot answer it is actually stuck. */
  uint64_t ack = lockdiag_probe_cpus(LOCKDIAG_PROBE_TIMEOUT_MS);
  if (ack & (1ULL << victim)) {
    /* It answered: alive, just idle for a while.  Refresh its stamp so the next
     * check starts from now instead of probing every tick. */
    __atomic_store_n(&hb_tsc[victim], rdtsc(), __ATOMIC_RELAXED);
    return;
  }

  /* A stale heartbeat only made this core a suspect.  The one that did not
   * answer the probe is the one to name: with idle APs now ticking once a
   * second, a stale stamp can just be a core between ticks. */
  for (uint32_t i = 0; i < count && i < MAX_CPUS; i++) {
    if (i == self->cpu_id)
      continue;
    struct cpu_info *c = cpu_get_info(i);
    if (!c || (c->status != CPU_STATUS_ONLINE && c->status != CPU_STATUS_BSP))
      continue;
    if (!(ack & (1ULL << i))) {
      victim = i;
      break;
    }
  }

  uint32_t expect = 0;
  if (!__atomic_compare_exchange_n(&report_latched, &expect, 1, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return; /* another core already reported this hang */

  __atomic_add_fetch(&lockdiag_stats()->hung_cpu_reports, 1, __ATOMIC_RELAXED);
  inside_reporter[self->cpu_id] = 1;

  char reason[64];
  /* Built by hand: kprintf() would take serial_lock, which may be the very lock
   * the hung core is sitting on. */
  reason_stuck_cpu(reason, sizeof(reason), victim);

  lockdiag_dump_all(reason);

  /* The machine is deliberately left exactly as it is: the report is only
   * useful while the stuck cores stay stuck, and QEMU can still be attached. */
}

/* --- init --------------------------------------------------------------- */

/* --- on-demand report: Right-Ctrl three times ----------------------------
 *
 * The detector fires when a core cannot take interrupts.  A userspace deadlock
 * is the opposite case - every core is healthy and ticking, and only the
 * desktop is frozen - so it produces no report at all, which is exactly the
 * "system froze but no deadlock log" case.  A key press is answered by the
 * keyboard interrupt path, so this reaches a live kernel on demand and captures
 * the machine as it looks dead.
 *
 * Why this particular combination: the trigger has to survive the *host* as
 * well as the guest.  Ctrl+Alt+F-key is a VT switch on any Linux host, which
 * swallows it before QEMU ever sees the key (and switching the host console
 * away from the desktop looks exactly like the guest having frozen).  Ctrl+Alt
 * alone is QEMU's mouse-grab release, and Alt+SysRq is the host's magic SysRq.
 * A bare right-hand modifier repeated three times is bound by nothing - not the
 * Linux console, not X, not Wayland, not QEMU - needs no scancode that might be
 * absent from a translation table, and is not something a person produces while
 * typing. */
void lockdiag_keyboard_event(uint16_t code, bool pressed) {
  static volatile unsigned tap_count;
  static volatile uint64_t first_tap_tsc;
  static volatile uint64_t last_tap_tsc;
  static volatile uint64_t last_report_tsc;

  /* Two guards, both needed.  Key auto-repeat (PS/2 resends, and a stuck-key
   * report in general) would otherwise count as taps, so a tap must be
   * separated from the previous one.  And once the report starts, holding the
   * key must not start a second one while the first is still printing. */
  uint64_t mhz = tsc_get_mhz();
  if (!mhz)
    return; /* no calibrated clock to time the window against */
  uint64_t now = rdtsc();

  if (code == 1 /* KEY_ESC */ && pressed &&
      __atomic_load_n(&ld_scr_overlay_active, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&ld_scr_overlay_active, 0, __ATOMIC_RELEASE);
    linuxkpi_drm_direct_end();
    return;
  }

  if (code != LOCKDIAG_TRIGGER_KEY || !pressed)
    return;

  if (last_tap_tsc &&
      (now - last_tap_tsc) < LOCKDIAG_TICKS_PER_MS(mhz) * LOCKDIAG_TRIGGER_DEBOUNCE_MS)
    return;
  last_tap_tsc = now;

  if (last_report_tsc &&
      (now - last_report_tsc) <
          LOCKDIAG_TICKS_PER_MS(mhz) * LOCKDIAG_TRIGGER_COOLDOWN_MS)
    return;

  if (tap_count == 0 ||
      (now - first_tap_tsc) >
          LOCKDIAG_TICKS_PER_MS(mhz) * LOCKDIAG_TRIGGER_WINDOW_MS) {
    tap_count = 1;
    first_tap_tsc = now;
    return;
  }

  if (++tap_count < LOCKDIAG_TRIGGER_TAPS)
    return;

  tap_count = 0;
  last_report_tsc = now;
  lockdiag_dump_all("manual trigger: Right-Ctrl three times");
}

/* Scancode-level entry point, for keyboard paths that report a key before
 * evdev exists: evdev_get_keyboard() returns NULL until evdev_init() runs, and
 * that is skipped when the root mount fails - which is exactly the environment
 * where the machine is hardest to inspect.  PS/2 set-1 scancode 0x1D is left
 * Ctrl, and 0x1D with the E0 prefix is right Ctrl.  Both entry points share one
 * tap counter, so a driver that reports the same press through both paths still
 * needs three distinct presses. */
void lockdiag_keyboard_scancode(uint8_t scancode, bool extended, bool release) {
  if (scancode == 0x01 && !extended && !release)
    lockdiag_keyboard_event(1, true);
  if (scancode == 0x1D && extended)
    lockdiag_keyboard_event(LOCKDIAG_TRIGGER_KEY, !release);
}

void lockdiag_init(void) {
  g_init_tsc = rdtsc();

  int vec = interrupt_vector_alloc(probe_isr);
  if (vec >= 0)
    probe_vector_state = (uint8_t)vec;

  kprintf("%s", ("[LOCKDIAG] Hang detector armed: probe vector "));
  kprintf("0x%08X", (unsigned)(vec >= 0 ? (uint32_t)vec : 0));
  kprintf("%s", (", hung-CPU threshold "));
  kprintf("%llu", (unsigned long long)(LOCKDIAG_HUNG_CPU_MS));
  kprintf("%s", (" ms, stuck-waiter threshold "));
#if LOCKDIAG_STUCK_TASK_MS
  kprintf("%llu", (unsigned long long)(LOCKDIAG_STUCK_TASK_MS));
  kprintf("%s", (" ms; on-demand report: right-Ctrl x3 or \"dump\" on the "
              "serial console, lock owner tracking "));
#else
  kprintf("%s", ("off (make LOCKDIAG_STUCK_MS=30000 to enumerate futex waiters; "
            "long parks are listed in a hang report either way), lock owner "
            "tracking "));
#endif
  kprintf("%s", (LOCKDIAG_OWNER ? "ON\n"
                           : "OFF (rebuild with make LOCKDIAG_OWNER=1)\n"));
}

#endif /* LOCKDIAG */
