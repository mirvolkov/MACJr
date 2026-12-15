/*
 * Console-to-pixel blitter: walks the dirty rows of a symbolic console and
 * draws the ones that differ from what the panel shows through the display HAL.
 */
#include "tty/hal_blit.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

extern const uint8_t macjr_font_builtin_8x16[256][16];

/* Standard 16-color ANSI palette (8 base + 8 bright), as RGB888. */
static uint32_t ansi16(uint8_t idx) {
  static const uint32_t pal[16] = {
      0x000000, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
      0x555555, 0xff5555, 0x55ff55, 0xffff55, 0x5555ff, 0xff55ff, 0x55ffff, 0xffffff,
  };
  return pal[idx & 15u];
}

/*
 * What the panel shows, as cells: "dirty" only means written to, and most
 * programs clear the screen and print all of it again for any change. One
 * copy for the panel, whichever tty is drawn on it. A row is compared only
 * while `valid`: not before it was first drawn, nor after somebody else
 * (a program drawing on the HAL itself) has drawn a frame.
 */
typedef struct {
  int16_t cursor; /* column the cursor is drawn in, -1 = none */
  bool valid;
} shown_row_t;

static struct {
  const macjr_hal_display_t *hal;
  int rows, cols, glyph_w, glyph_h;
  uint32_t frames;     /* hal->frames of the last frame drawn here */
  macjr_cell_t *cells; /* rows * cols; NULL if it didn't fit: nothing is skipped */
  shown_row_t *row;
} s_shown;

/* Inside a frame: match the copy to this panel and grid, and forget it if
 * other frames were drawn since ours. */
static void shown_begin(const macjr_hal_display_t *hal, const macjr_vc_t *vc, int glyph_w, int glyph_h) {
  if (s_shown.hal != hal || s_shown.rows != vc->rows || s_shown.cols != vc->cols || s_shown.glyph_w != glyph_w ||
      s_shown.glyph_h != glyph_h) {
    free(s_shown.cells);
    free(s_shown.row);
    s_shown.cells = malloc((size_t)vc->rows * (size_t)vc->cols * sizeof(macjr_cell_t));
    s_shown.row = calloc((size_t)vc->rows, sizeof(shown_row_t));
    if (!s_shown.cells || !s_shown.row) {
      free(s_shown.cells);
      free(s_shown.row);
      s_shown.cells = NULL;
      s_shown.row = NULL;
    }
    s_shown.hal = s_shown.cells ? hal : NULL; /* NULL: try again next time */
    s_shown.rows = vc->rows;
    s_shown.cols = vc->cols;
    s_shown.glyph_w = glyph_w;
    s_shown.glyph_h = glyph_h;
  } else if (hal->frames != s_shown.frames + 1) {
    for (int r = 0; r < s_shown.rows; r++) {
      s_shown.row[r].valid = false;
    }
  }
  s_shown.frames = hal->frames;
}

/* The cell to draw at (r, c): the overlay's where it covers the console. */
static const macjr_cell_t *cell_at(const macjr_vc_t *vc, const macjr_blit_overlay_t *ov, int r, int c) {
  if (ov && r == ov->row && c >= ov->col && c < ov->col + ov->len) {
    return &ov->cells[c - ov->col];
  }
  return &vc->cells[r * vc->cols + c];
}

/* Does row r have to be sent? Notes it as shown if so. */
static bool row_changed(const macjr_vc_t *vc, const macjr_blit_overlay_t *ov, int r, int cursor) {
  if (!s_shown.cells) {
    return true;
  }
  macjr_cell_t *shown = &s_shown.cells[r * vc->cols];
  shown_row_t *row = &s_shown.row[r];
  bool changed = !row->valid || row->cursor != cursor;
  for (int c = 0; c < vc->cols; c++) {
    const macjr_cell_t *cell = cell_at(vc, ov, r, c);
    if (cell->ch != shown[c].ch || cell->fg != shown[c].fg || cell->bg != shown[c].bg) {
      shown[c] = *cell;
      changed = true;
    }
  }
  row->cursor = (int16_t)cursor;
  row->valid = true;
  return changed;
}

static const uint8_t *glyph_of(const macjr_cell_t *cell) {
  return macjr_font_builtin_8x16[cell->ch > 255 ? '?' : cell->ch];
}

#define RUN_MAX 40 /* glyphs handed to the HAL at a time */

static void draw_row(macjr_hal_display_t *hal, const macjr_vc_t *vc, const macjr_blit_overlay_t *ov, int r,
                     int glyph_w, int glyph_h) {
  if (hal->blit_glyphs && glyph_w == 8 && glyph_h == 16) {
    macjr_hal_glyph_t run[RUN_MAX];
    for (int c = 0; c < vc->cols;) {
      int n = 0;
      for (; n < RUN_MAX && c + n < vc->cols; n++) {
        const macjr_cell_t *cell = cell_at(vc, ov, r, c + n);
        run[n] = (macjr_hal_glyph_t){glyph_of(cell), ansi16(cell->fg), ansi16(cell->bg)};
      }
      hal->blit_glyphs(hal, c * 8, r * 16, n, run);
      c += n;
    }
    return;
  }
  for (int c = 0; c < vc->cols; c++) {
    const macjr_cell_t *cell = cell_at(vc, ov, r, c);
    /* Center the fixed 8x16 glyph within a (possibly larger) cell. */
    int x = c * glyph_w + (glyph_w > 8 ? (glyph_w - 8) / 2 : 0);
    int y = r * glyph_h + (glyph_h > 16 ? (glyph_h - 16) / 2 : 0);
    uint32_t bg = ansi16(cell->bg);
    if (hal->fill_rect) {
      hal->fill_rect(hal, c * glyph_w, r * glyph_h, glyph_w, glyph_h, bg);
    }
    if (hal->blit_1bpp_mask) {
      hal->blit_1bpp_mask(hal, x, y, 8, 16, 1, glyph_of(cell), ansi16(cell->fg), bg);
    }
  }
}

/* The column the cursor is to be drawn in on row r, -1 for none. */
static int cursor_on(const macjr_vc_t *vc, const macjr_blit_overlay_t *ov, int r) {
  int cc = vc->cursor_c;
  if (!vc->cursor_visible || r != vc->cursor_r || cc < 0 || cc >= vc->cols) {
    return -1;
  }
  bool covered = ov && r == ov->row && cc >= ov->col && cc < ov->col + ov->len;
  return covered ? -1 : cc;
}

void macjr_hal_blit_vc(macjr_hal_display_t *hal, macjr_vc_t *vc, uint32_t *row_dirty, int glyph_w, int glyph_h,
                       int row_dirty_words, const macjr_blit_overlay_t *ov) {
  if (!hal || !vc || !vc->cells || !row_dirty) {
    return;
  }

  if (hal->begin_frame) {
    hal->begin_frame(hal);
  }
  shown_begin(hal, vc, glyph_w, glyph_h);

  for (int r = 0; r < vc->rows && (r >> 5) < row_dirty_words; r++) {
    if (((row_dirty[r >> 5] >> (r & 31)) & 1u) == 0u) {
      continue;
    }
    int cursor = cursor_on(vc, ov, r);
    if (!row_changed(vc, ov, r, cursor)) {
      continue;
    }
    draw_row(hal, vc, ov, r, glyph_w, glyph_h);
    if (cursor >= 0 && hal->fill_rect) {
      /* a 2px-tall white underline at the bottom of its cell */
      hal->fill_rect(hal, cursor * glyph_w, (r + 1) * glyph_h - 2, glyph_w, 2, 0xffffff);
    }
  }

  if (hal->end_frame) {
    hal->end_frame(hal);
  }
}
