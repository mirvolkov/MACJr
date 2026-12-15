/*
 * Bridges the symbolic console (vc.h) to a pixel HAL display (hal_display.h):
 * renders each dirty character cell as a filled background rect plus an
 * 8x16 glyph from the built-in font, using the cell's ANSI fg/bg colors.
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

/* Bring every row flagged in row_dirty (a row_dirty_words-word bitmap, one
 * bit per row) up to date on the panel at glyph_w x glyph_h pixels per cell,
 * plus the cursor if visible and not under the overlay. A flagged row that
 * the panel already shows as it is now (a screen cleared and printed again)
 * is not sent; rows not flagged are left untouched. `ov` may be NULL.
 * Calls must not overlap: what the panel shows is remembered between them. */
void macjr_hal_blit_vc(macjr_hal_display_t *hal, macjr_vc_t *vc, uint32_t *row_dirty, int glyph_w, int glyph_h,
                       int row_dirty_words, const macjr_blit_overlay_t *ov);

#endif
