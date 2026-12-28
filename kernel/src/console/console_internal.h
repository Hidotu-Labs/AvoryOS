/* Shared by console.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_CONSOLE_CONSOLE_INTERNAL_H
#define SRC_CONSOLE_CONSOLE_INTERNAL_H

#include "console.h"
#include "../apic/lapic.h"
#include "../apic/lapic_timer.h"
#include "../smp/smp.h"
#include <ascension/cpu/tsc.h>
#include "../drivers/input/keyboard.h"
#include "../drivers/serial.h"
#include "fb/framebuffer.h"
#include "font/font.h"
#include "klog.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <stddef.h>
#include <stdint.h>

#define BG_COLOR 0x00000000
#define FG_COLOR 0x00CDD6F4

typedef struct {
  uint32_t c;
  uint32_t fg;
  uint32_t bg;
  bool bold;
  bool underline;
} console_char_t;

#define HISTORY_MAX 1000
#define COLS_MAX 512

static uint32_t console_history_row(uint32_t screen_row);

extern spinlock_t console_lock;
extern bool console_initialized;
extern bool terminal_escape;
extern char terminal_escape_buffer[64];
extern size_t terminal_escape_len;
extern bool kernel_output_serial_only;
extern uint32_t current_fg;
extern uint32_t current_bg;
extern bool attr_bold;
extern bool attr_underline;
extern uint32_t max_cols;
extern uint32_t max_rows;
extern console_char_t *history_rows[HISTORY_MAX];
extern console_char_t fallback_row[COLS_MAX];
extern uint32_t history_write_row;
extern uint32_t view_scroll_offset;
extern uint32_t cursor_x;
extern uint32_t cursor_y;
extern bool cursor_logical_visible;
extern bool cursor_phys_on;
extern bool cursor_repositioned;
extern bool wrap_pending;
extern bool acs_active;
extern uint32_t saved_cursor_x;
extern uint32_t saved_cursor_y;
extern uint32_t scroll_region_top;
extern uint32_t scroll_region_bottom;
extern uint32_t last_printed_cp;
void console_redraw(void);
void scroll_up(void);
void console_wipe_history_unlocked(void);
void console_process_escape_sequence(void);
void draw_history_char(uint32_t col, uint32_t row);
void draw_cursor_block(uint32_t col, uint32_t row);
void console_render_char(uint32_t cp);
void console_flush_pending_locked(void);
void console_set_cursor_visible_unlocked(bool visible);

static inline console_char_t *console_get_history_row(uint32_t row) {
  row %= HISTORY_MAX;
  if (!history_rows[row]) {
    /* kprintf runs inside page-allocator critical sections (corruption and
     * double-free reports).  Allocating there would spin forever on the zone
     * lock this CPU holds; draw through the scratch row and allocate the
     * scrollback row on a later line instead. */
    if (pmm_zone_lock_held_here())
      return fallback_row;
    uint32_t cols = (max_cols > 0 && max_cols <= COLS_MAX) ? max_cols : 80;
    history_rows[row] = kmalloc(cols * sizeof(console_char_t));
    if (history_rows[row]) {
      for (uint32_t x = 0; x < cols; x++) {
        history_rows[row][x].c = 0;
        history_rows[row][x].fg = FG_COLOR;
        history_rows[row][x].bg = BG_COLOR;
        history_rows[row][x].bold = false;
        history_rows[row][x].underline = false;
      }
    } else {
      return fallback_row;
    }
  }
  return history_rows[row];
}

static inline uint32_t console_history_row(uint32_t screen_row) {
  if (history_write_row >= max_rows - 1) {
    return (history_write_row - (max_rows - 1) + screen_row) % HISTORY_MAX;
  }
  return screen_row % HISTORY_MAX;
}

#endif
