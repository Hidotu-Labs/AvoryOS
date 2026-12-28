#include "console_internal.h"

static void console_clear_line_from_cursor(void);
static void draw_char_colored(uint32_t c, uint32_t col, uint32_t row,
                              uint32_t fg, uint32_t bg, bool underline);

// ANSI color palette (Catppuccin Mocha)
static uint32_t ansi_colors_normal[8] = {
    0x00181825, // 0 black   (surface0)
    0x00F38BA8, // 1 red
    0x00A6E3A1, // 2 green
    0x00F9E2AF, // 3 yellow
    0x0089B4FA, // 4 blue
    0x00CBA4F7, // 5 magenta
    0x0094E2D5, // 6 cyan
    0x00CDD6F4, // 7 white
};

static uint32_t ansi_colors_bright[8] = {
    0x00313244, // 0 bright black  (surface1)
    0x00F38BA8, // 1 bright red
    0x00A6E3A1, // 2 bright green
    0x00F9E2AF, // 3 bright yellow
    0x0089B4FA, // 4 bright blue
    0x00CBA4F7, // 5 bright magenta
    0x0094E2D5, // 6 bright cyan
    0x00FFFFFF, // 7 bright white
};

// 256-color palette helper
// Returns the 32-bit RGB value for an xterm 256-color index.
static uint32_t xterm256_color(int idx) {
  if (idx >= 0 && idx <= 7)
    return ansi_colors_normal[idx];
  if (idx >= 8 && idx <= 15)
    return ansi_colors_bright[idx - 8];
  // 6×6×6 color cube: indices 16–231
  if (idx >= 16 && idx <= 231) {
    int i = idx - 16;
    uint32_t b = i % 6;
    uint32_t g = (i / 6) % 6;
    uint32_t r = i / 36;
    // Each component: 0→0, 1→95, 2→135, 3→175, 4→215, 5→255
    static const uint8_t ramp[6] = {0, 95, 135, 175, 215, 255};
    return ((uint32_t)ramp[r] << 16) | ((uint32_t)ramp[g] << 8) | ramp[b];
  }
  // Grayscale ramp: indices 232–255 → #080808 to #eeeeee in steps of 10
  if (idx >= 232 && idx <= 255) {
    uint8_t v = (uint8_t)(8 + (idx - 232) * 10);
    return ((uint32_t)v << 16) | ((uint32_t)v << 8) | v;
  }
  return FG_COLOR;
}

// Returns the bold-brightened variant of a named ANSI color, or the color
// unchanged if it isn't one of the 8 named normal colors.
static uint32_t bold_color(uint32_t color) {
  for (int i = 0; i < 8; i++) {
    if (color == ansi_colors_normal[i])
      return ansi_colors_bright[i];
  }
  return color;
}

static void console_clear_line_from_cursor(void) {
  uint32_t row = console_history_row(cursor_y);
  console_char_t *cells = console_get_history_row(row);
  for (uint32_t x = cursor_x; x < max_cols; x++) {
    cells[x].c = 0;
    cells[x].fg = current_fg;
    cells[x].bg = current_bg;
    cells[x].bold = false;
    cells[x].underline = false;
  }
  /* Every erased cell shares one background, so paint the whole tail of the
   * row with a single fill: one damage span instead of one per cell. */
  if (view_scroll_offset == 0 && cursor_x < max_cols)
    fb_fill_rect(cursor_x * FONT_WIDTH, cursor_y * FONT_HEIGHT,
                 (max_cols - cursor_x) * FONT_WIDTH, FONT_HEIGHT, current_bg);
}

void console_process_escape_sequence(void) {
  if (terminal_escape_len == 0)
    return;
  if (terminal_escape_buffer[0] != '[')
    return;

  bool question = false;
  int params[16] = {0};
  int param_count = 1;
  char *p = terminal_escape_buffer + 1;

  if (*p == '?') {
    question = true;
    p++;
  }

  while (*p && (*p < '@' || *p > '~')) {
    if (*p >= '0' && *p <= '9') {
      params[param_count - 1] = params[param_count - 1] * 10 + (*p - '0');
    } else if (*p == ';') {
      if (param_count < 16)
        param_count++;
    }
    p++;
  }

  char final = *p;
  int value = params[0];
  int value2 = (param_count > 1) ? params[1] : 0;

  switch (final) {
  // Cursor movement
  case 'A':
    if (value == 0)
      value = 1;
    cursor_y = (cursor_y >= (uint32_t)value) ? cursor_y - value : 0;
    wrap_pending = false;
    break;
  case 'B':
    cursor_y += value ? value : 1;
    if (cursor_y >= max_rows)
      cursor_y = max_rows - 1;
    wrap_pending = false;
    break;
  case 'C':
    cursor_x += value ? value : 1;
    if (cursor_x >= max_cols)
      cursor_x = max_cols - 1;
    wrap_pending = false;
    break;
  case 'D':
    if (value == 0)
      value = 1;
    cursor_x = (cursor_x >= (uint32_t)value) ? cursor_x - value : 0;
    wrap_pending = false;
    break;
  case 'E': // Cursor Next Line
    cursor_y += value ? value : 1;
    if (cursor_y >= max_rows)
      cursor_y = max_rows - 1;
    cursor_x = 0;
    wrap_pending = false;
    break;
  case 'F': // Cursor Previous Line
    if (value == 0)
      value = 1;
    cursor_y = (cursor_y >= (uint32_t)value) ? cursor_y - value : 0;
    cursor_x = 0;
    wrap_pending = false;
    break;
  case 'G': // Cursor Horizontal Absolute
    cursor_x = (value > 0) ? (uint32_t)(value - 1) : 0;
    if (cursor_x >= max_cols)
      cursor_x = max_cols - 1;
    wrap_pending = false;
    break;
  case 'H':
  case 'f': {
    uint32_t new_y = (value > 0) ? (uint32_t)(value - 1) : 0;
    cursor_x = (value2 > 0) ? (uint32_t)(value2 - 1) : 0;
    if (new_y >= max_rows)
      new_y = max_rows - 1;
    if (cursor_x >= max_cols)
      cursor_x = max_cols - 1;
    // If cursor is moved above the current content bottom, mark as
    // repositioned so that subsequent newlines don't advance history.
    uint32_t bottom =
        (history_write_row >= max_rows - 1) ? max_rows - 1 : history_write_row;
    if (new_y < bottom)
      cursor_repositioned = true;
    cursor_y = new_y;
    wrap_pending = false;
    break;
  }

  // Erase
  case 'J':
    if (value == 0) {
      // Erase from cursor to end of screen
      console_clear_line_from_cursor();
      for (uint32_t y = cursor_y + 1; y < max_rows; y++) {
        uint32_t row = console_history_row(y);
        console_char_t *cells = console_get_history_row(row);
        for (uint32_t x = 0; x < max_cols; x++) {
          cells[x].c = 0;
          cells[x].fg = current_fg;
          cells[x].bg = current_bg;
          cells[x].bold = false;
          cells[x].underline = false;
        }
        if (view_scroll_offset == 0) {
          fb_fill_rect(0, y * FONT_HEIGHT, fb_get_width(), FONT_HEIGHT,
                       current_bg);
        }
      }
    } else if (value == 1) {
      // Erase from beginning of screen to cursor
      for (uint32_t y = 0; y < cursor_y; y++) {
        uint32_t row = console_history_row(y);
        console_char_t *cells = console_get_history_row(row);
        for (uint32_t x = 0; x < max_cols; x++) {
          cells[x].c = 0;
          cells[x].fg = current_fg;
          cells[x].bg = current_bg;
          cells[x].bold = false;
          cells[x].underline = false;
        }
        if (view_scroll_offset == 0) {
          fb_fill_rect(0, y * FONT_HEIGHT, fb_get_width(), FONT_HEIGHT,
                       current_bg);
        }
      }
      uint32_t row = console_history_row(cursor_y);
      console_char_t *cells = console_get_history_row(row);
      for (uint32_t x = 0; x <= cursor_x && x < max_cols; x++) {
        cells[x].c = 0;
        cells[x].fg = current_fg;
        cells[x].bg = current_bg;
        cells[x].bold = false;
        cells[x].underline = false;
      }
      if (view_scroll_offset == 0 && cursor_x < max_cols)
        fb_fill_rect(0, cursor_y * FONT_HEIGHT, (cursor_x + 1) * FONT_WIDTH,
                     FONT_HEIGHT, current_bg);
    } else if (value == 2) {
      // Erase entire viewport but keep scrollback
      for (uint32_t y = 0; y < max_rows; y++) {
        uint32_t row = console_history_row(y);
        console_char_t *cells = console_get_history_row(row);
        for (uint32_t x = 0; x < max_cols; x++) {
          cells[x].c = 0;
          cells[x].fg = current_fg;
          cells[x].bg = current_bg;
          cells[x].bold = false;
          cells[x].underline = false;
        }
        if (view_scroll_offset == 0) {
          fb_fill_rect(0, y * FONT_HEIGHT, fb_get_width(), FONT_HEIGHT,
                       current_bg);
        }
      }
      cursor_x = 0;
      cursor_y = 0;
    } else if (value == 3) {
      // Erase entire screen AND scrollback (history)
      console_wipe_history_unlocked();
    }
    break;
  case 'K':
    if (value == 0) {
      // Erase from cursor to end of line
      console_clear_line_from_cursor();
    } else if (value == 1) {
      // Erase from beginning of line to cursor
      uint32_t row = console_history_row(cursor_y);
      console_char_t *cells = console_get_history_row(row);
      for (uint32_t x = 0; x <= cursor_x && x < max_cols; x++) {
        cells[x].c = 0;
        cells[x].fg = current_fg;
        cells[x].bg = current_bg;
        cells[x].bold = false;
        cells[x].underline = false;
      }
      if (view_scroll_offset == 0 && cursor_x < max_cols)
        fb_fill_rect(0, cursor_y * FONT_HEIGHT, (cursor_x + 1) * FONT_WIDTH,
                     FONT_HEIGHT, current_bg);
    } else if (value == 2) {
      // Erase entire line
      uint32_t row = console_history_row(cursor_y);
      console_char_t *cells = console_get_history_row(row);
      for (uint32_t x = 0; x < max_cols; x++) {
        cells[x].c = 0;
        cells[x].fg = current_fg;
        cells[x].bg = current_bg;
        cells[x].bold = false;
        cells[x].underline = false;
      }
      if (view_scroll_offset == 0)
        fb_fill_rect(0, cursor_y * FONT_HEIGHT, max_cols * FONT_WIDTH,
                     FONT_HEIGHT, current_bg);
    }
    break;

  // Cursor visibility
  case 'h':
    if (question) {
      if (value == 25)
        console_set_cursor_visible_unlocked(true);
      // ?7h = DECAWM enable (autowrap on — default, no-op since we always do
      // deferred wrap) ?1049h = alternate screen (no-op, we don't have a
      // separate screen buffer) ?2004h = bracketed paste mode (no-op)
    }
    break;
  case 'l':
    if (question) {
      if (value == 25)
        console_set_cursor_visible_unlocked(false);
      // ?7l = DECAWM disable — disable the deferred autowrap
      // (we leave wrap_pending as-is; full-screen apps manage line endings
      // themselves) ?1049l = alternate screen exit (no-op) ?2004l = bracketed
      // paste mode off (no-op)
    }
    break;

  // Cursor position report
  case 'n':
    if (!question && value == 6) {
      char resp[32];
      int len = 0;
      char temp[16];
      uint32_t row = cursor_y + 1;
      uint32_t col = cursor_x + 1;
      resp[len++] = 0x1B;
      resp[len++] = '[';
      if (row == 0) {
        resp[len++] = '0';
      } else {
        int digits = 0;
        uint32_t v = row;
        while (v > 0) {
          temp[digits++] = '0' + (v % 10);
          v /= 10;
        }
        while (digits--)
          resp[len++] = temp[digits];
      }
      resp[len++] = ';';
      if (col == 0) {
        resp[len++] = '0';
      } else {
        int digits = 0;
        uint32_t v = col;
        while (v > 0) {
          temp[digits++] = '0' + (v % 10);
          v /= 10;
        }
        while (digits--)
          resp[len++] = temp[digits];
      }
      resp[len++] = 'R';
      keyboard_push_bytes(resp, (uint32_t)len);
    }
    break;

  // Window operations: only "report the text area size in characters"
  case 't':
    /* systemd asks this on every console it resets and waits 1/3 s for the
     * answer before it falls back to moving the cursor. */
    if (!question && value == 18) {
      char resp[32];
      int len = snprintf(resp, sizeof(resp), "\x1B[8;%u;%ut", max_rows, max_cols);
      keyboard_push_bytes(resp, (uint32_t)len);
    }
    break;

  // SGR — Select Graphic Rendition (colors + attributes)
  case 'm': {
    // Bare ESC[m is equivalent to ESC[0m — full reset
    if (param_count == 1 && params[0] == 0) {
      current_fg = FG_COLOR;
      current_bg = BG_COLOR;
      attr_bold = false;
      attr_underline = false;
      break;
    }

    for (int pi = 0; pi < param_count; pi++) {
      int code = params[pi];

      if (code == 0) {
        // Reset all attributes
        current_fg = FG_COLOR;
        current_bg = BG_COLOR;
        attr_bold = false;
        attr_underline = false;
      } else if (code == 1) {
        // Bold — switch to bright variant of named colors
        attr_bold = true;
        current_fg = bold_color(current_fg);
      } else if (code == 2) {
        // Faint/dim — no-op (no dim palette)
      } else if (code == 3) {
        // Italic — no-op (bitmap font has no italic variant)
      } else if (code == 4) {
        // Underline
        attr_underline = true;
      } else if (code == 5 || code == 6) {
        // Blink — no-op
      } else if (code == 7) {
        // Reverse video — swap fg and bg
        uint32_t tmp = current_fg;
        current_fg = current_bg;
        current_bg = tmp;
      } else if (code == 22) {
        // Normal intensity — turn off bold, revert to normal palette entry
        if (attr_bold) {
          attr_bold = false;
          // Try to revert bright → normal for named colors
          for (int i = 0; i < 8; i++) {
            if (current_fg == ansi_colors_bright[i]) {
              current_fg = ansi_colors_normal[i];
              break;
            }
          }
        }
      } else if (code == 23) {
        // Italic off — no-op
      } else if (code == 24) {
        // Underline off
        attr_underline = false;
      } else if (code == 27) {
        // Reverse off — reset to defaults
        current_fg = FG_COLOR;
        current_bg = BG_COLOR;
      } else if (code >= 30 && code <= 37) {
        current_fg = attr_bold ? ansi_colors_bright[code - 30]
                               : ansi_colors_normal[code - 30];
      } else if (code == 38) {
        // 256-color or truecolor fg
        if (pi + 1 < param_count && params[pi + 1] == 5 &&
            pi + 2 < param_count) {
          // ESC[38;5;Nm — 256-color
          current_fg = xterm256_color(params[pi + 2]);
          pi += 2;
        } else if (pi + 1 < param_count && params[pi + 1] == 2 &&
                   pi + 4 < param_count) {
          // ESC[38;2;R;G;Bm — truecolor
          uint8_t r = (uint8_t)params[pi + 2];
          uint8_t g = (uint8_t)params[pi + 3];
          uint8_t b = (uint8_t)params[pi + 4];
          current_fg = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
          pi += 4;
        }
      } else if (code == 39) {
        current_fg = attr_bold ? bold_color(FG_COLOR) : FG_COLOR;
      } else if (code >= 40 && code <= 47) {
        current_bg = ansi_colors_normal[code - 40];
      } else if (code == 48) {
        // 256-color or truecolor bg
        if (pi + 1 < param_count && params[pi + 1] == 5 &&
            pi + 2 < param_count) {
          current_bg = xterm256_color(params[pi + 2]);
          pi += 2;
        } else if (pi + 1 < param_count && params[pi + 1] == 2 &&
                   pi + 4 < param_count) {
          uint8_t r = (uint8_t)params[pi + 2];
          uint8_t g = (uint8_t)params[pi + 3];
          uint8_t b = (uint8_t)params[pi + 4];
          current_bg = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
          pi += 4;
        }
      } else if (code == 49) {
        current_bg = BG_COLOR;
      } else if (code >= 90 && code <= 97) {
        current_fg = ansi_colors_bright[code - 90];
      } else if (code >= 100 && code <= 107) {
        current_bg = ansi_colors_bright[code - 100];
      }
    }
    break;
  }

  case 'd': // Cursor Vertical Absolute — move cursor to row N
    cursor_y = (value > 0) ? (uint32_t)(value - 1) : 0;
    if (cursor_y >= max_rows)
      cursor_y = max_rows - 1;
    break;

  case 'r': // Set scroll region (DECSTBM): ESC[top;bottom r
    scroll_region_top = (value > 0) ? (uint32_t)(value - 1) : 0;
    scroll_region_bottom = (value2 > 0) ? (uint32_t)(value2 - 1) : 0;
    if (scroll_region_top >= max_rows)
      scroll_region_top = 0;
    if (scroll_region_bottom >= max_rows)
      scroll_region_bottom = max_rows - 1;
    // Reset cursor to home on scroll region change (xterm behaviour)
    cursor_x = 0;
    cursor_y = scroll_region_top;
    wrap_pending = false;
    break;

  case 'S': { // Scroll Up N lines
    int n = (value > 0) ? value : 1;
    for (int i = 0; i < n; i++) {
      scroll_up();
      history_write_row++;
      uint32_t new_row = history_write_row % HISTORY_MAX;
      console_char_t *cells = console_get_history_row(new_row);
      for (uint32_t x = 0; x < max_cols; x++) {
        cells[x].c = 0;
        cells[x].fg = FG_COLOR;
        cells[x].bg = BG_COLOR;
        cells[x].bold = false;
        cells[x].underline = false;
      }
    }
    break;
  }

  case 'X': { // ECH — Erase Character (paint N cells with bg, don't move
              // cursor)
    int n = (value > 0) ? value : 1;
    uint32_t row = console_history_row(cursor_y);
    console_char_t *cells = console_get_history_row(row);
    uint32_t count = 0;
    for (int i = 0; i < n && cursor_x + (uint32_t)i < max_cols; i++) {
      uint32_t cx = cursor_x + (uint32_t)i;
      cells[cx].c = 0;
      cells[cx].fg = current_fg;
      cells[cx].bg = current_bg;
      cells[cx].bold = false;
      cells[cx].underline = false;
      count++;
    }
    if (view_scroll_offset == 0 && count)
      fb_fill_rect(cursor_x * FONT_WIDTH, cursor_y * FONT_HEIGHT,
                   count * FONT_WIDTH, FONT_HEIGHT, current_bg);
    break;
  }

  case 'b': { // REP — Repeat Preceding Graphic Character N times
    int n = (value > 0) ? value : 1;
    // Repeat the last character that was actually drawn (tracked below)
    // We implement this by re-rendering console_render_char for the last cp.
    for (int i = 0; i < n; i++)
      console_render_char(last_printed_cp);
    break;
  }

  case 'P': { // Delete N characters (DCH)
    int n = (value > 0) ? value : 1;
    uint32_t row = console_history_row(cursor_y);
    console_char_t *cells = console_get_history_row(row);
    uint32_t end = max_cols - (uint32_t)n;
    for (uint32_t x = cursor_x; x < max_cols; x++) {
      if (x + (uint32_t)n < max_cols) {
        cells[x] = cells[x + (uint32_t)n];
      } else {
        cells[x].c = 0;
        cells[x].fg = current_fg;
        cells[x].bg = current_bg;
        cells[x].bold = false;
        cells[x].underline = false;
      }
    }
    (void)end;
    if (view_scroll_offset == 0) {
      for (uint32_t x = cursor_x; x < max_cols; x++)
        draw_history_char(x, cursor_y);
    }
    break;
  }

  case '@': { // Insert N blank characters (ICH)
    int n = (value > 0) ? value : 1;
    uint32_t row = console_history_row(cursor_y);
    console_char_t *cells = console_get_history_row(row);
    for (uint32_t x = max_cols - 1; x >= cursor_x + (uint32_t)n; x--) {
      cells[x] = cells[x - (uint32_t)n];
      if (x == cursor_x)
        break;
    }
    for (uint32_t x = cursor_x; x < cursor_x + (uint32_t)n && x < max_cols;
         x++) {
      cells[x].c = 0;
      cells[x].fg = current_fg;
      cells[x].bg = current_bg;
      cells[x].bold = false;
      cells[x].underline = false;
    }
    if (view_scroll_offset == 0) {
      for (uint32_t x = cursor_x; x < max_cols; x++)
        draw_history_char(x, cursor_y);
    }
    break;
  }

  default:
    break;
  }
}

// Character drawing helpers

static void draw_char_colored(uint32_t c, uint32_t col, uint32_t row,
                              uint32_t fg, uint32_t bg, bool underline) {
  const uint8_t *glyph = font_get_glyph(c);
  uint32_t px = col * FONT_WIDTH;
  uint32_t py = row * FONT_HEIGHT;
  fb_draw_glyph_8x16(px, py, glyph, fg, bg, underline);
}

void draw_history_char(uint32_t col, uint32_t row) {
  if (col >= max_cols || row >= max_rows)
    return;
  uint32_t history_row = console_history_row(row);
  console_char_t *cells = console_get_history_row(history_row);
  console_char_t *ch = &cells[col];

  uint32_t px = col * FONT_WIDTH;
  uint32_t py = row * FONT_HEIGHT;

  if (ch->c == 0) {
    fb_fill_rect(px, py, FONT_WIDTH, FONT_HEIGHT, ch->bg);
    return;
  }

  draw_char_colored(ch->c, col, row, ch->fg, ch->bg, ch->underline);
}

void draw_cursor_block(uint32_t col, uint32_t row) {
  if (col >= max_cols || row >= max_rows)
    return;

  console_char_t *cells = console_get_history_row(console_history_row(row));
  console_char_t *ch = &cells[col];
  uint32_t cell_fg = ch->fg ? ch->fg : FG_COLOR;
  uint32_t cp = ch->c ? ch->c : ' ';

  /* A block cursor is the underlying cell rendered in reverse video. */
  draw_char_colored(cp, col, row, ch->bg, cell_fg, false);
}

// Render a single decoded codepoint on the framebuffer console
void console_render_char(uint32_t cp) {
  if (cp == '\n') {
    cursor_x = 0;

    // If the cursor was explicitly repositioned (e.g. ESC[H for a full-screen
    // app like kilo), just advance cursor_y without touching history_write_row.
    // This prevents the history mapping from drifting on each redraw frame.
    if (cursor_repositioned) {
      cursor_y++;
      if (cursor_y >= max_rows) {
        // Cursor overflowed the screen — need a real scroll.
        cursor_repositioned = false;
        if (view_scroll_offset == 0) {
          history_write_row++;
          scroll_up();
          uint32_t new_row = history_write_row % HISTORY_MAX;
          console_char_t *cells = console_get_history_row(new_row);
          for (uint32_t i = 0; i < max_cols; i++) {
            cells[i].c = 0;
            cells[i].fg = current_fg;
            cells[i].bg = current_bg;
            cells[i].bold = false;
            cells[i].underline = false;
          }
        } else {
          cursor_y--;
          view_scroll_offset++;
          if (view_scroll_offset >= HISTORY_MAX - max_rows)
            view_scroll_offset = HISTORY_MAX - max_rows;
        }
      }
      return;
    }

    // Normal sequential output — advance history tracking.
    uint32_t bottom_screen =
        (history_write_row >= max_rows - 1) ? max_rows - 1 : history_write_row;
    bool at_bottom = (cursor_y >= bottom_screen);

    cursor_y++;

    if (at_bottom) {
      history_write_row++;
      uint32_t row = console_history_row(cursor_y);
      console_char_t *cells = console_get_history_row(row);
      for (uint32_t i = 0; i < max_cols; i++) {
        cells[i].c = 0;
        cells[i].fg = current_fg;
        cells[i].bg = current_bg;
        cells[i].bold = false;
        cells[i].underline = false;
      }

      if (view_scroll_offset == 0 && cursor_y < max_rows) {
        fb_fill_rect(0, cursor_y * FONT_HEIGHT, fb_get_width(), FONT_HEIGHT,
                     current_bg);
      }
    }

    if (cursor_y >= max_rows) {
      if (view_scroll_offset == 0) {
        scroll_up();
        uint32_t new_row = history_write_row % HISTORY_MAX;
        console_char_t *cells = console_get_history_row(new_row);
        for (uint32_t i = 0; i < max_cols; i++) {
          cells[i].c = 0;
          cells[i].fg = current_fg;
          cells[i].bg = current_bg;
          cells[i].bold = false;
          cells[i].underline = false;
        }
      } else {
        cursor_y--;
        view_scroll_offset++;
        if (view_scroll_offset >= HISTORY_MAX - max_rows)
          view_scroll_offset = HISTORY_MAX - max_rows;
      }
    }
    return;
  }

  if (cp == '\r') {
    cursor_x = 0;
    wrap_pending = false; // \r cancels any pending autowrap
    return;
  }

  if (cp == '\b') {
    if (cursor_x > 0) {
      cursor_x--;
    } else if (cursor_y > 0) {
      cursor_y--;
      cursor_x = max_cols - 1;
    }

    uint32_t row = console_history_row(cursor_y);
    console_char_t *cells = console_get_history_row(row);
    cells[cursor_x].c = ' ';
    cells[cursor_x].fg = FG_COLOR;
    cells[cursor_x].bg = BG_COLOR;
    cells[cursor_x].bold = false;
    cells[cursor_x].underline = false;

    if (view_scroll_offset == 0) {
      fb_fill_rect(cursor_x * FONT_WIDTH, cursor_y * FONT_HEIGHT, FONT_WIDTH,
                   FONT_HEIGHT, BG_COLOR);
    }
    return;
  }

  if (cp == '\t') {
    for (int i = 0; i < 4; i++)
      console_render_char(' ');
    return;
  }

  // Deferred autowrap: if a previous character hit the right margin,
  // perform the actual line-feed now (before drawing this new character).
  if (wrap_pending) {
    wrap_pending = false;
    cursor_x = 0;
    // Reuse the newline logic for advancing the row
    console_render_char('\n');
  }

  // Store codepoint with current SGR colors
  if (cursor_x < max_cols) {
    uint32_t row = console_history_row(cursor_y);
    console_char_t *cells = console_get_history_row(row);
    cells[cursor_x].c = cp;
    cells[cursor_x].fg = current_fg;
    cells[cursor_x].bg = current_bg;
    cells[cursor_x].bold = attr_bold;
    cells[cursor_x].underline = attr_underline;
  }

  if (view_scroll_offset == 0) {
    draw_char_colored(cp, cursor_x, cursor_y, current_fg, current_bg,
                      attr_underline);
  }

  last_printed_cp = cp; // track for REP (ESC[nb)
  cursor_x++;
  if (cursor_x >= max_cols) {
    // Don't wrap immediately — defer until the next printable character.
    // This matches real terminal behavior ("autowrap pending").
    // A \r or cursor-positioning escape will cancel the pending wrap.
    wrap_pending = true;
    cursor_x = max_cols - 1; // cursor stays at last column
  }
}
