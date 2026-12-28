#include "console_internal.h"

spinlock_t console_lock = SPINLOCK_INIT;
bool console_initialized = false;

bool terminal_escape = false;
char terminal_escape_buffer[64];
size_t terminal_escape_len = 0;
/* Once userland owns the screen, kernel-originated console_puts/putchar
 * output (driver status lines) goes to serial only, so it cannot scroll a
 * full-screen program such as the installer. Userspace writes still render. */
bool kernel_output_serial_only = false;

void console_set_kernel_quiet(bool quiet) { kernel_output_serial_only = quiet; }

// Current SGR color state
uint32_t current_fg = FG_COLOR;
uint32_t current_bg = BG_COLOR;
bool attr_bold = false;
bool attr_underline = false;

uint32_t max_cols;
uint32_t max_rows;
console_char_t *history_rows[HISTORY_MAX];
console_char_t fallback_row[COLS_MAX];

uint32_t history_write_row = 0;
uint32_t view_scroll_offset = 0;

uint32_t cursor_x;
uint32_t cursor_y;
bool cursor_logical_visible = false;
bool cursor_phys_on = false;
bool cursor_repositioned =
    false; // Set when CUP/ESC[H moves cursor above bottom
bool wrap_pending = false; // Deferred line wrap (autowrap pending)
bool acs_active = false;   // true when SO (G1 line-drawing) is selected
uint32_t saved_cursor_x = 0;
uint32_t saved_cursor_y = 0;
uint32_t scroll_region_top = 0;
uint32_t scroll_region_bottom = 0; // 0 means "use max_rows-1"
uint32_t last_printed_cp = ' ';    // for REP (ESC[nb)

void console_redraw(void) {
  console_flush_pending_locked();
  fb_set_backbuffer_mode(true);
  fb_clear(BG_COLOR);

  uint32_t end_row = history_write_row - view_scroll_offset;
  uint32_t start_row =
      (end_row >= max_rows - 1) ? (end_row - (max_rows - 1)) : 0;

  for (uint32_t y = 0; y < max_rows; y++) {
    uint32_t h_row = start_row + y;
    if (h_row > end_row)
      break;

    console_char_t *cells = console_get_history_row(h_row);
    uint32_t py = y * FONT_HEIGHT;

    for (uint32_t x = 0; x < max_cols; x++) {
      console_char_t *ch = &cells[x];
      uint32_t px = x * FONT_WIDTH;

      if (ch->c != 0) {
        /* One glyph scanline at a time: fb_draw_glyph_scanline() is the same
         * 8-pixel renderer the live console uses, and the old per-pixel
         * fb_put_pixel() loop paid a bounds check and a dirty mark for every
         * single pixel of the cell. */
        const uint8_t *glyph = font_get_glyph(ch->c);
        for (uint32_t gy = 0; gy < FONT_HEIGHT; gy++) {
          uint8_t bits =
              (ch->underline && gy >= FONT_HEIGHT - 2) ? 0xFF : glyph[gy];
          fb_draw_glyph_scanline(px, py + gy, bits, ch->fg, ch->bg);
        }
      } else if (ch->bg != BG_COLOR) {
        // Cell is blank but has a non-default background (e.g. reverse video
        // status bar)
        fb_fill_rect(px, py, FONT_WIDTH, FONT_HEIGHT, ch->bg);
      }
    }
  }

  if (view_scroll_offset == 0 && cursor_logical_visible && cursor_phys_on)
    draw_cursor_block(cursor_x, cursor_y);

  fb_swap_buffer();
  fb_set_backbuffer_mode(false);
}

static void console_scroll_view_locked(int delta) {
  int new_offset = (int)view_scroll_offset + delta;
  if (new_offset < 0)
    new_offset = 0;

  uint32_t max_scroll = (history_write_row > (max_rows - 1))
                            ? (history_write_row - (max_rows - 1))
                            : 0;
  if (max_scroll > HISTORY_MAX - max_rows)
    max_scroll = HISTORY_MAX - max_rows;

  if ((uint32_t)new_offset > max_scroll)
    new_offset = max_scroll;

  if ((uint32_t)new_offset != view_scroll_offset) {
    view_scroll_offset = (uint32_t)new_offset;
    console_redraw();
  }
}

void console_scroll_view(int delta) {
  spinlock_acquire(&console_lock);
  console_scroll_view_locked(delta);
  spinlock_release(&console_lock);
}

bool console_scroll_view_try(int delta) {
  /* Input drivers may run in IRQ context, and the console lock can be held by
   * the very context an IRQ interrupted (the ANSI parser calls back into the
   * keyboard ring buffer).  A blocking acquire there is a self-deadlock, so
   * the keyboard paths try the lock and skip a scroll that cannot run. */
  if (!spinlock_try_acquire(&console_lock))
    return false;
  uint32_t before = view_scroll_offset;
  console_scroll_view_locked(delta);
  bool changed = view_scroll_offset != before;
  spinlock_release(&console_lock);
  return changed;
}

uint32_t console_get_rows(void) { return max_rows; }

void scroll_up(void) {
  uint32_t fb_w = fb_get_width();
  uint32_t fb_h = fb_get_height();
  uint32_t move_height = fb_h - FONT_HEIGHT;

  if (fb_is_backbuffer_enabled()) {
    /* Ring rotation: the scroll only advances the backbuffer origin; the
     * swap maps display rows through it.  Marking full-screen dirty enables
     * the O(1) two-chunk contiguous swap instead of scanning 800 rows. */
    fb_backbuffer_scroll(FONT_HEIGHT);
    fb_mark_dirty(0, 0, fb_w, fb_h);
  } else {
    uint32_t pitch = fb_get_pitch();
    void *base = fb_get_base();
    uint64_t bytes_to_copy = (uint64_t)move_height * pitch;

    uint8_t *dst = (uint8_t *)base;
    uint8_t *src = (uint8_t *)base + (FONT_HEIGHT * pitch);

    memcpy(dst, src, bytes_to_copy);
    fb_mark_dirty(0, 0, fb_w, fb_h);
  }

  /* A terminal scroll exposes blank cells using the current rendition.
   * Full-screen programs (including nyancat) commonly keep a non-default
   * background selected while repainting.  This also clears the scanlines
   * the ring rotation just recycled into the bottom of the screen. */
  fb_fill_rect(0, fb_h - FONT_HEIGHT, fb_w, FONT_HEIGHT, current_bg);

  if (cursor_y > 0) {
    cursor_y--;
  }
}

void console_init(struct limine_framebuffer *framebuffer) {
  fb_init(framebuffer);

  max_cols = fb_get_width() / FONT_WIDTH;
  max_rows = fb_get_height() / FONT_HEIGHT;
  if (max_cols > COLS_MAX)
    max_cols = COLS_MAX;
  if (max_rows > HISTORY_MAX)
    max_rows = HISTORY_MAX;
  cursor_x = 0;
  cursor_y = 0;
  terminal_escape = false;
  terminal_escape_len = 0;
  cursor_repositioned = false;
  wrap_pending = false;
  acs_active = false;
  scroll_region_top = 0;
  scroll_region_bottom = 0;
  saved_cursor_x = 0;
  saved_cursor_y = 0;
  last_printed_cp = ' ';

  for (uint32_t r = 0; r < max_rows; r++) {
    (void)console_get_history_row(r);
  }

  fb_clear(BG_COLOR);
  console_initialized = true;
  kprintf("[CONSOLE] build %s %s (scrollback: Shift+PgUp/PgDn, Shift+Up/Down, "
        "Shift+Home/End)\n",
        __DATE__, __TIME__);
}

void console_wipe_history_unlocked(void) {
  /* Keep the front and back buffers synchronized. Clearing only the front
     buffer allowed the next text swap to restore stale boot output and the
     cursor drawn at its old position. */
  console_flush_pending_locked();
  if (fb_get_backbuffer()) {
    fb_set_backbuffer_mode(true);
    fb_clear(BG_COLOR);
    fb_swap_buffer();
    fb_set_backbuffer_mode(false);
  } else {
    fb_set_backbuffer_mode(false);
    fb_clear(BG_COLOR);
  }
  for (uint32_t i = 0; i < HISTORY_MAX; i++) {
    if (history_rows[i]) {
      kfree(history_rows[i]);
      history_rows[i] = NULL;
    }
  }
  cursor_x = 0;
  cursor_y = 0;
  view_scroll_offset = 0;
  history_write_row = 0;
  cursor_logical_visible = false;
  cursor_phys_on = false;
  cursor_repositioned = false;
  wrap_pending = false;
  acs_active = false;
  scroll_region_top = 0;
  scroll_region_bottom = 0;
  last_printed_cp = ' ';
  current_fg = FG_COLOR;
  current_bg = BG_COLOR;
  attr_bold = false;
  attr_underline = false;
}
