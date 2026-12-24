/*
 * Bridges the symbolic console (vc.h) to a pixel HAL display (hal_display.h):
 * renders each dirty character cell as a filled background rect plus a
 * glyph, using the cell's ANSI fg/bg colors. Fonts: the built-in 8x16 and
 * a 6x12 one (font_6x12.c, for a graphic shell's windows); a cell of any
 * other size shows the 8x16 glyph centered.
 */
#ifndef MACJR_HAL_BLIT_H
#define MACJR_HAL_BLIT_H

#include "tty/hal_display.h"
#include "tty/vc.h"

#include <stdint.h>

/* Cells drawn instead of the console's at (row, col)..(row, col+len-1),
 * e.g. the status badge (macjr_tty_set_badge). */
typedef struct {
  int row, col, len;
  const macjr_cell_t *cells;
} macjr_blit_overlay_t;

/* What a display shows, as a tty last drew it there: lets a row that
 * didn't change be skipped. One per tty (zeroed to begin with); a frame
 * drawn on the display by anybody else (hal->frames) invalidates it. */
typedef struct {
  const macjr_hal_display_t *hal;
  int rows, cols, glyph_w, glyph_h;
  uint32_t frames;           /* hal->frames of the last frame drawn here */
  macjr_cell_t *cells;       /* rows * cols; NULL if it didn't fit: nothing is skipped */
  struct macjr_shown_row *row;
} macjr_blit_shown_t;

/* Free what `shown` holds. */
void macjr_hal_blit_forget(macjr_blit_shown_t *shown);

/* Bring every row flagged in row_dirty (a row_dirty_words-word bitmap, one
 * bit per row) up to date on the display at glyph_w x glyph_h pixels per
 * cell, plus the cursor if visible and not under the overlay. A flagged row
 * that the display already shows as it is now (`shown`: a screen cleared
 * and printed again) is not sent; rows not flagged are left untouched. `ov`
 * may be NULL. Calls with the same `shown` must not overlap. */
void macjr_hal_blit_vc(macjr_hal_display_t *hal, macjr_vc_t *vc, uint32_t *row_dirty, int glyph_w, int glyph_h,
                       int row_dirty_words, const macjr_blit_overlay_t *ov, macjr_blit_shown_t *shown);

#endif
