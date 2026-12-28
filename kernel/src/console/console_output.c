#include "console_internal.h"

static void console_refresh_cursor_unlocked(void);
static void console_serial_flush(void);
// Operating System Command (OSC) strings, such as OSC 8 hyperlinks, are not
// useful on the framebuffer console. Consume them through their BEL or ST
// terminator so their payload is not rendered as ordinary text.
static bool terminal_osc = false;
static bool terminal_osc_esc = false;

// UTF-8 multi-byte decoder state
static uint32_t utf8_codepoint = 0;
static int utf8_bytes_remaining = 0;

/* Serial mirror batching: rendered bytes are forwarded to COM1 as they are
 * printed, but one port access per character costs a VM exit per character
 * under KVM.  Collect the raw bytes and queue them in
 * one burst at the end of the batch.  The mirror is best-effort: it never
 * waits on the UART, because blocking here would cap the console at the
 * serial line rate.  Escape sequences are still never forwarded. */
static char serial_mirror_buf[128];
static size_t serial_mirror_len = 0;
/* Protected by console_lock; klog already emitted its complete serial record. */
static bool serial_mirror_enabled = true;

static void console_serial_flush(void) {
  if (!serial_mirror_len)
    return;
  /* Queue only: the writer must not pay for the port I/O (about 1 us per byte
   * under KVM).  The idle loop and the timer tick move the bytes. */
  serial_enqueue(serial_mirror_buf, serial_mirror_len);
  serial_mirror_len = 0;
}
static uint64_t last_blink_ms = 0;

// VT100 ACS (Alternate Character Set) → Unicode mapping.
// When G1 is active (SO), bytes 0x60–0x7E map to line-drawing characters.
static const uint32_t acs_map[0x20] = {
    // 0x60  `  → ◆ DIAMOND
    0x25C6,
    // 0x61  a  → ░ MEDIUM SHADE (checkerboard)
    0x2592,
    // 0x62  b  → HT (no glyph, render space)
    0x0020,
    // 0x63  c  → FF (no glyph, render space)
    0x0020,
    // 0x64  d  → CR (no glyph, render space)
    0x0020,
    // 0x65  e  → LF (no glyph, render space)
    0x0020,
    // 0x66  f  → ° DEGREE SIGN
    0x00B0,
    // 0x67  g  → ± PLUS-MINUS SIGN
    0x00B1,
    // 0x68  h  → NL (no glyph, render space)
    0x0020,
    // 0x69  i  → VT (no glyph, render space)
    0x0020,
    // 0x6A  j  → ┘ BOX DRAWINGS LIGHT UP AND LEFT
    0x2518,
    // 0x6B  k  → ┐ BOX DRAWINGS LIGHT DOWN AND LEFT
    0x2510,
    // 0x6C  l  → ┌ BOX DRAWINGS LIGHT DOWN AND RIGHT
    0x250C,
    // 0x6D  m  → └ BOX DRAWINGS LIGHT UP AND RIGHT
    0x2514,
    // 0x6E  n  → ┼ BOX DRAWINGS LIGHT VERTICAL AND HORIZONTAL
    0x253C,
    // 0x6F  o  → ⎺ HORIZONTAL SCAN LINE 1 (use overline approx)
    0x23BA,
    // 0x70  p  → ⎻ HORIZONTAL SCAN LINE 3
    0x23BB,
    // 0x71  q  → ─ BOX DRAWINGS LIGHT HORIZONTAL
    0x2500,
    // 0x72  r  → ⎼ HORIZONTAL SCAN LINE 7
    0x23BC,
    // 0x73  s  → ⎽ HORIZONTAL SCAN LINE 9
    0x23BD,
    // 0x74  t  → ├ BOX DRAWINGS LIGHT VERTICAL AND RIGHT
    0x251C,
    // 0x75  u  → ┤ BOX DRAWINGS LIGHT VERTICAL AND LEFT
    0x2524,
    // 0x76  v  → ┴ BOX DRAWINGS LIGHT UP AND HORIZONTAL
    0x2534,
    // 0x77  w  → ┬ BOX DRAWINGS LIGHT DOWN AND HORIZONTAL
    0x252C,
    // 0x78  x  → │ BOX DRAWINGS LIGHT VERTICAL
    0x2502,
    // 0x79  y  → ≤ LESS-THAN OR EQUAL TO
    0x2264,
    // 0x7A  z  → ≥ GREATER-THAN OR EQUAL TO
    0x2265,
    // 0x7B  {  → π PI
    0x03C0,
    // 0x7C  |  → ≠ NOT EQUAL TO
    0x2260,
    // 0x7D  }  → £ POUND SIGN
    0x00A3,
    // 0x7E  ~  → · MIDDLE DOT
    0x00B7,
};

static uint32_t scroll_bottom(void) {
  return (scroll_region_bottom > 0 && scroll_region_bottom < max_rows)
             ? scroll_region_bottom
             : max_rows - 1;
}

// Core putchar with UTF-8 decoding (must be called with console_lock held) ─
static void console_putchar_unlocked(char c) {
  unsigned char uc = (unsigned char)c;

  // OSC strings end with BEL or ST (ESC followed by '\\'). Unsupported OSC
  // commands are deliberately ignored, matching terminals which do not
  // implement hyperlinks, title changes, clipboard access, etc.
  if (terminal_osc) {
    if (uc == 0x07 || uc == 0x9C) {
      terminal_osc = false;
      terminal_osc_esc = false;
      return;
    }
    if (terminal_osc_esc) {
      if (c == '\\') {
        terminal_osc = false;
        terminal_osc_esc = false;
        return;
      }
      terminal_osc_esc = (uc == 0x1B);
      return;
    }
    if (uc == 0x1B)
      terminal_osc_esc = true;
    return;
  }

  // ANSI escape sequences (all ASCII, no UTF-8 conflict)
  if (terminal_escape) {
    if (terminal_escape_len < sizeof(terminal_escape_buffer) - 1) {
      terminal_escape_buffer[terminal_escape_len++] = c;
    }

    // Two-character escape sequences: ESC followed by a single final byte
    // from 0x40–0x7E (but not '[' which starts CSI, and not intermediaries).
    // Intermediary bytes are 0x20–0x2F; they prefix a final byte.
    // We terminate on the first byte in 0x40–0x7E that follows 0+
    // intermediaries, OR on any byte in 0x40–0x7E that is not '[' when it's the
    // first byte.
    if (terminal_escape_len == 1) {
      // First byte after ESC
      /* DCS, SOS, PM and APC strings are skipped like OSC, not printed. */
      if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') {
        terminal_escape = false;
        terminal_escape_len = 0;
        terminal_osc = true;
        terminal_osc_esc = false;
        return;
      }
      if (c == '[' || c == 'O') {
        // CSI or SS3 — accumulate until final byte
        return;
      }
      // Single-byte intermediaries (0x20–0x2F): accumulate another byte
      if (c >= 0x20 && c <= 0x2F) {
        return; // wait for the final byte
      }
      // Final byte of a 2-char sequence (0x40–0x7E) or special bytes
      if (c >= 0x40 && c <= 0x7E) {
        // Handle specific 2-char ESC sequences
        switch (c) {
        case 'M': { // Reverse Index (RI) — scroll down / cursor up
          if (cursor_y > scroll_region_top) {
            cursor_y--;
          } else {
            // At top of scroll region: scroll region down one line
            // Shift rows in scroll region down
            uint32_t bot = scroll_bottom();
            for (uint32_t row = bot; row > scroll_region_top; row--) {
              uint32_t dst = console_history_row(row);
              uint32_t src = console_history_row(row - 1);
              console_char_t *dst_cells = console_get_history_row(dst);
              console_char_t *src_cells = console_get_history_row(src);
              memcpy(dst_cells, src_cells, max_cols * sizeof(console_char_t));
            }
            // Clear the top line
            uint32_t top_row = console_history_row(scroll_region_top);
            console_char_t *top_cells = console_get_history_row(top_row);
            for (uint32_t x = 0; x < max_cols; x++) {
              top_cells[x].c = 0;
              top_cells[x].fg = FG_COLOR;
              top_cells[x].bg = BG_COLOR;
              top_cells[x].bold = false;
              top_cells[x].underline = false;
            }
            console_redraw();
          }
          break;
        }
        case '7': // Save cursor
          saved_cursor_x = cursor_x;
          saved_cursor_y = cursor_y;
          break;
        case '8': // Restore cursor
          cursor_x = saved_cursor_x;
          cursor_y = saved_cursor_y;
          if (cursor_x >= max_cols)
            cursor_x = max_cols - 1;
          if (cursor_y >= max_rows)
            cursor_y = max_rows - 1;
          wrap_pending = false;
          break;
        case '=': // Keypad application mode — no-op
        case '>': // Keypad normal mode — no-op
        case 'c': // RIS — full reset, treat as clear
          console_wipe_history_unlocked();
          break;
        default:
          break;
        }
        terminal_escape = false;
        terminal_escape_len = 0;
        return;
      }
      // Non-final, non-intermediate byte (e.g. 0x30–0x3F numeric) - keep
      // accumulating (shouldn't happen in well-formed VT but be safe)
      return;
    }

    // Second byte after ESC + one intermediary (e.g. ESC ( 0 or ESC ) B)
    if (terminal_escape_len == 2 && terminal_escape_buffer[0] >= 0x20 &&
        terminal_escape_buffer[0] <= 0x2F) {
      // This is the final byte of a 3-char sequence like ESC ( 0
      char inter = terminal_escape_buffer[0];
      char fin = c;
      // ESC ( 0 — designate G1 as VT100 line drawing (we track but render via
      // acs_active) ESC ( B — designate G0/G1 as ASCII (no-op for us, just
      // reset flag if needed) We don't differentiate G0/G1 designation
      // internals beyond the SO/SI switching, so just silently accept all of
      // them.
      (void)inter;
      (void)fin;
      terminal_escape = false;
      terminal_escape_len = 0;
      return;
    }

    // CSI sequence (starts with '['): terminate on final byte 0x40–0x7E
    if (terminal_escape_buffer[0] == '[') {
      if (c >= '@' && c <= '~') {
        console_process_escape_sequence();
        terminal_escape = false;
        terminal_escape_len = 0;
      }
      return;
    }

    // SS3 sequence (starts with 'O'): terminate on final byte 0x40–0x7E
    if (terminal_escape_buffer[0] == 'O') {
      if (c >= '@' && c <= '~') {
        // SS3 sequences are usually single-character commands like OP, OQ.
        // We don't have any specific console-side handlers for SS3 input echo
        // other than ignoring them as a full sequence instead of rendering them.
        terminal_escape = false;
        terminal_escape_len = 0;
      }
      return;
    }

    // Safety: if we've accumulated too many bytes without termination, flush
    terminal_escape = false;
    terminal_escape_len = 0;
    return;
  }

  if (c == 0x1B) {
    terminal_escape = true;
    terminal_escape_len = 0;
    return;
  }

  // SO (0x0E) — switch to G1 character set (line drawing)
  if (uc == 0x0E) {
    acs_active = true;
    return;
  }
  // SI (0x0F) — switch back to G0 character set (ASCII)
  if (uc == 0x0F) {
    acs_active = false;
    return;
  }

  // Always forward raw bytes to serial (serial terminals handle UTF-8 natively).
  // Buffered until the batch ends: one burst instead of one port access per
  // character on the hot path.
  if (serial_mirror_enabled) {
    if (serial_mirror_len == sizeof(serial_mirror_buf))
      console_serial_flush();
    serial_mirror_buf[serial_mirror_len++] = c;
  }

  // UTF-8 multi-byte decoding
  // Continuation byte (10xxxxxx)
  if ((uc & 0xC0) == 0x80) {
    if (utf8_bytes_remaining > 0) {
      utf8_codepoint = (utf8_codepoint << 6) | (uc & 0x3F);
      utf8_bytes_remaining--;
      if (utf8_bytes_remaining == 0) {
        console_render_char(utf8_codepoint);
      }
    }
    // Stray continuation bytes are silently dropped
    return;
  }

  // If we were mid-sequence, the sequence was broken — reset
  utf8_bytes_remaining = 0;

  // 2-byte lead (110xxxxx)
  if (uc >= 0xC0 && uc < 0xE0) {
    utf8_codepoint = uc & 0x1F;
    utf8_bytes_remaining = 1;
    return;
  }
  // 3-byte lead (1110xxxx)
  if (uc >= 0xE0 && uc < 0xF0) {
    utf8_codepoint = uc & 0x0F;
    utf8_bytes_remaining = 2;
    return;
  }
  // 4-byte lead (11110xxx)
  if (uc >= 0xF0 && uc < 0xF8) {
    utf8_codepoint = uc & 0x07;
    utf8_bytes_remaining = 3;
    return;
  }

  // Plain ASCII byte — check for ACS (line drawing) mode first
  if (acs_active && uc >= 0x60 && uc <= 0x7E) {
    console_render_char(acs_map[uc - 0x60]);
    return;
  }
  console_render_char((uint32_t)uc);
}

// Public API

/* ── Deferred backbuffer swaps ─────────────────────────────────────────────
 * A scrolled console frame is a full-screen frontbuffer copy, which costs
 * ~24 ms under KVM (the aperture's stores are uncached there).  Paying that
 * once per write() makes line-oriented output crawl.  Instead, swap at most
 * once per interval: writes that arrive inside the interval just leave the
 * dirty spans pending and the BSP tick (or the next write past the interval)
 * flushes them.  All the output then lands in one copy per ~8 ms. */
#define CONSOLE_SWAP_INTERVAL_MS 8
#define CONSOLE_SWAP_MAX_PENDING 128
/* When the TSC calibration is missing or implausible, the interval check
 * below can never fire (or fires every write, which crawls).  Fall back to a
 * plain write count so the screen is guaranteed to advance. */
#define CONSOLE_SWAP_FALLBACK_WRITES 32

static bool console_swap_pending = false;
static uint32_t console_swap_pending_writes = 0;
static uint64_t console_last_swap_ms = 0;

/* A full frame that the idle CPU copies in bands, dropping console_lock in
 * between: held for the whole copy, it made every program that writes to the
 * console wait ~16 ms per scrolled line, PID 1 included. The row is the next
 * one to copy. Output that lands between bands marks its own damage and gets
 * the next frame. */
#define CONSOLE_BAND_ROWS 32
#define CONSOLE_BAND_NONE UINT32_MAX
/* A writer copies the frame itself once the idle CPU is this late. */
#define CONSOLE_DEFER_MAX_MS 100
static uint32_t console_band_row = CONSOLE_BAND_NONE;
static uint64_t console_pending_since_ms = 0;

static bool console_timebase_ok(void) {
  /* Every real x86-64 CPU runs its TSC far above 100 MHz; anything below
   * that is a failed PIT-based calibration, not a slow clock. */
  return tsc_get_freq_khz() >= 100000;
}

void console_flush_pending_locked(void) {
  if (console_band_row != CONSOLE_BAND_NONE) {
    uint32_t row = console_band_row;
    console_band_row = CONSOLE_BAND_NONE;
    fb_swap_buffer_rect(0, row, fb_get_width(), fb_get_height());
  }
  if (!console_swap_pending)
    return;
  fb_swap_buffer();
  console_swap_pending = false;
  console_swap_pending_writes = 0;
  console_last_swap_ms = lapic_timer_get_ms();
}

bool console_has_pending_swap(void) {
  return __atomic_load_n(&console_swap_pending, __ATOMIC_RELAXED) ||
         __atomic_load_n(&console_band_row, __ATOMIC_RELAXED) != CONSOLE_BAND_NONE;
}

static void console_request_swap(bool may_defer) {
  console_swap_pending_writes++;

  if (!console_timebase_ok()) {
    /* No usable clock: bound the time a frame can sit in the backbuffer. */
    if (console_swap_pending_writes >= CONSOLE_SWAP_FALLBACK_WRITES) {
      console_swap_pending = false;
      console_swap_pending_writes = 0;
      fb_swap_buffer();
    } else {
      console_swap_pending = true;
    }
    return;
  }

  uint64_t now = lapic_timer_get_ms();
  if (!console_has_pending_swap())
    console_pending_since_ms = now;
  uint64_t waiting_from = console_pending_since_ms > console_last_swap_ms
                              ? console_pending_since_ms
                              : console_last_swap_ms;
  bool defer = may_defer && lapic_is_ready() && fb_damage_is_full() &&
               now - waiting_from < CONSOLE_DEFER_MAX_MS;

  /* Put the frame on screen when enough output has piled up, or when the
   * previous frame is already old enough that this is interactive latency
   * rather than a burst.  Otherwise leave the spans dirty: the idle tick or
   * the next write flushes them, so a mushy stream of lines costs one
   * full-screen copy per batch instead of one per write(). */
  if (console_swap_pending_writes >= CONSOLE_SWAP_MAX_PENDING ||
      (!defer && (now - console_last_swap_ms) >= CONSOLE_SWAP_INTERVAL_MS)) {
    console_swap_pending = false;
    console_swap_pending_writes = 0;
    fb_swap_buffer();
    /* Sample after the copy: the copy itself can outlast the interval, and
     * the next write must still be treated as part of the same burst. */
    console_last_swap_ms = lapic_timer_get_ms();
    return;
  }

  console_swap_pending = true;
  if (lapic_is_ready()) {
    struct cpu_info *bsp = cpu_get_bsp();
    struct cpu_info *self = cpu_get_current();
    if (bsp && self == bsp) {
      lapic_timer_rearm_if_earlier(now + CONSOLE_SWAP_INTERVAL_MS);
    } else if (bsp) {
      lapic_send_ipi(bsp->apic_id, IPI_VECTOR_RESCHEDULE);
    }
  }
}

/* Called from the BSP idle loop (process context) to put a deferred frame on
 * screen; the copy can be expensive, so it must not run in the timer ISR.
 * try_acquire so a busy writer is never blocked by the idle CPU. */
void console_tick(void) {
  if (!console_has_pending_swap())
    return;
  if (!spinlock_try_acquire(&console_lock))
    return;
  if (console_band_row == CONSOLE_BAND_NONE) {
    if (!console_swap_pending || !fb_take_full_damage()) {
      console_flush_pending_locked();
      spinlock_release(&console_lock);
      return;
    }
    console_swap_pending = false;
    console_swap_pending_writes = 0;
    console_band_row = 0;
  }
  while (console_band_row != CONSOLE_BAND_NONE) {
    uint32_t row = console_band_row;
    fb_swap_buffer_rect(0, row, fb_get_width(), CONSOLE_BAND_ROWS);
    row += CONSOLE_BAND_ROWS;
    console_band_row = row < fb_get_height() ? row : CONSOLE_BAND_NONE;
    console_last_swap_ms = lapic_timer_get_ms();
    spinlock_release(&console_lock);
    /* A writer has it: the idle loop comes back for the rest. */
    if (!spinlock_try_acquire(&console_lock))
      return;
  }
  spinlock_release(&console_lock);
}

/* Flush a pending swap from process context (mode changes, redraws). */
void console_flush_pending_swap(void) {
  spinlock_acquire(&console_lock);
  console_flush_pending_locked();
  spinlock_release(&console_lock);
}

/* Drop a pending swap without presenting it. Used when a graphics driver
 * takes the scanout over from early-init context: the deferred frame is
 * abandoned rather than copied into a framebuffer the new owner is about
 * to modeset. */
void console_drop_pending_swap(void) {
  spinlock_acquire(&console_lock);
  console_band_row = CONSOLE_BAND_NONE;
  console_swap_pending = false;
  console_swap_pending_writes = 0;
  spinlock_release(&console_lock);
}

void console_putchar(char c) {
  if (fb_get_kd_mode() == KD_GRAPHICS)
    return;
  if (kernel_output_serial_only) {
    if (console_initialized)
      serial_enqueue(&c, 1);
    else
      serial_write(&c, 1);
    return;
  }
  spinlock_acquire(&console_lock);

  // Use backbuffer even for single putchar to keep it in sync with puts
  // and prevent stale backbuffer data from overwriting frontbuffer during
  // swaps.
  fb_set_backbuffer_mode(true);
  console_putchar_unlocked(c);
  console_request_swap(false);
  fb_set_backbuffer_mode(false);
  console_serial_flush();

  spinlock_release(&console_lock);
}

// Batch-aware puts: writes all characters then does ONE framebuffer blit.
// This is the main anti-flicker fix — kilo sends one large write() per frame
// so everything lands in one swap.
void console_puts(const char *s) {
  /* A DRM client (Xorg) renders into the same scanout buffer this console
   * uses.  Once it owns the display, kernel messages must not be painted
   * over it. */
  if (fb_get_kd_mode() == KD_GRAPHICS)
    return;
  if (kernel_output_serial_only) {
    size_t len = strlen(s);
    if (console_initialized)
      serial_enqueue(s, len);
    else
      serial_write(s, len);
    return;
  }

  spinlock_acquire(&console_lock);
  fb_set_backbuffer_mode(true);

  bool was_visible = cursor_logical_visible;
  if (was_visible && view_scroll_offset == 0)
    console_set_cursor_visible_unlocked(false);

  while (*s)
    console_putchar_unlocked(*s++);

  if (was_visible && view_scroll_offset == 0)
    console_set_cursor_visible_unlocked(true);

  console_request_swap(false);
  /* console_puts() carries complete boot/status messages.  Flush the frame
   * now instead of leaving it to the deferred-swap timer: a hang right after
   * this call must still show the message (the deferred path depends on the
   * timebase being healthy). */
  console_flush_pending_locked();
  fb_set_backbuffer_mode(false);
  console_serial_flush();
  spinlock_release(&console_lock);
}

// Batch write used by the VFS console node and fd 1/2 in sys_write.
// Renders all characters then swaps the backbuffer exactly once.
static void console_write_batch_locked(const char *buf, size_t len,
                                       bool may_defer) {
  fb_set_backbuffer_mode(true);

  // Don't toggle cursor visibility - just skip drawing it and restore after
  bool cursor_was_on = cursor_phys_on;
  if ((cursor_logical_visible || cursor_was_on) &&
      view_scroll_offset == 0)
    draw_history_char(cursor_x, cursor_y);
  cursor_phys_on = false;

  for (size_t i = 0; i < len; i++)
    console_putchar_unlocked(buf[i]);

  // Keep an interactive cursor visible at its new position after output.
  cursor_phys_on = cursor_logical_visible;
  if (cursor_phys_on && view_scroll_offset == 0)
    draw_cursor_block(cursor_x, cursor_y);

  console_request_swap(may_defer);
  fb_set_backbuffer_mode(false);
  console_serial_flush();
}

void console_write_batch(const char *buf, size_t len) {
  if (!console_initialized || fb_get_kd_mode() == KD_GRAPHICS)
    return;
  spinlock_acquire(&console_lock);
  console_write_batch_locked(buf, len, true);
  spinlock_release(&console_lock);
}

bool console_write_batch_try(const char *buf, size_t len) {
  if (!console_initialized || fb_get_kd_mode() == KD_GRAPHICS)
    return false;
  if (!spinlock_try_acquire(&console_lock))
    return false;
  console_write_batch_locked(buf, len, false);
  spinlock_release(&console_lock);
  return true;
}

bool console_write_screen_batch_try(const char *buf, size_t len) {
  if (!console_initialized || fb_get_kd_mode() == KD_GRAPHICS)
    return false;
  if (!spinlock_try_acquire(&console_lock))
    return false;
  console_serial_flush();
  serial_mirror_enabled = false;
  console_write_batch_locked(buf, len, false);
  serial_mirror_enabled = true;
  spinlock_release(&console_lock);
  return true;
}

void console_set_cursor_visible_unlocked(bool visible) {
  cursor_logical_visible = visible;
  if (visible) {
    cursor_phys_on = true;
    last_blink_ms = lapic_timer_get_ms();

    draw_cursor_block(cursor_x, cursor_y);
  } else {
    cursor_phys_on = false;
    draw_history_char(cursor_x, cursor_y);
  }
}

void console_set_cursor_visible(bool visible) {
  spinlock_acquire(&console_lock);
  console_set_cursor_visible_unlocked(visible);
  spinlock_release(&console_lock);
}

static void console_refresh_cursor_unlocked(void) {
  if (!cursor_logical_visible || view_scroll_offset != 0)
    return;

  uint64_t now = lapic_timer_get_ms();
  if (now - last_blink_ms < 500)
    return;

  last_blink_ms = now;
  cursor_phys_on = !cursor_phys_on;

  if (cursor_phys_on) {
    draw_cursor_block(cursor_x, cursor_y);
  } else {
    draw_history_char(cursor_x, cursor_y);
  }
}

void console_refresh_cursor(void) {
  if (fb_get_kd_mode() == KD_GRAPHICS)
    return;
  spinlock_acquire(&console_lock);
  console_refresh_cursor_unlocked();
  spinlock_release(&console_lock);
}

void console_redraw_all(void) {
  if (fb_get_kd_mode() == KD_GRAPHICS)
    return;
  spinlock_acquire(&console_lock);
  console_redraw();
  spinlock_release(&console_lock);
}

void console_clear(void) {
  fb_set_kd_mode(KD_TEXT);
  spinlock_acquire(&console_lock);
  console_wipe_history_unlocked();
  spinlock_release(&console_lock);
}
