/*
 * Top-level TTY API: ties the HAL display, the line discipline (termios-like
 * canonical/raw input handling), and the symbolic console together into a
 * single object that behaves like a Linux /dev/ttyN from the caller's side
 * (write() sends process output through the console, read() blocks for a
 * completed line in canonical mode, kbd_inject() feeds in raw keyboard bytes).
 */
#ifndef MACJR_TTY_H
#define MACJR_TTY_H

#include "tty/hal_display.h"
#include "tty/termios.h"
#include "tty/vc.h"

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct macjr_tty macjr_tty_t;

/* Allocate and initialize a tty sized to fit hal's pixel geometry given a
 * glyph_w x glyph_h font cell. Returns NULL on allocation/RTOS-object failure. */
macjr_tty_t *macjr_tty_create(macjr_hal_display_t *hal, int glyph_w, int glyph_h);
/* A tty with no display: a cols x rows console whose flush sends the rows
 * that changed to `sink` as text for a terminal (ANSI cursor moves and
 * 16-color SGR, the CP866 page as UTF-8; the first flush clears the
 * terminal's screen) -- how programs run for an SSH client. `sink` is
 * called from the flushing task with the tty locked: it must not call into
 * the tty. Never on the panel: macjr_tty_set_front() ignores it,
 * macjr_tty_display() is NULL. */
typedef void (*macjr_tty_sink_t)(void *ctx, const void *buf, size_t len);
macjr_tty_t *macjr_tty_create_stream(int cols, int rows, macjr_tty_sink_t sink, void *ctx);

/* Give a stream tty a new size (the client's window changed): the cells
 * that fit are kept, the cursor is pulled inside, and the next flush
 * repaints the terminal whole. Programs see the size in
 * macjr_tty_cols()/macjr_tty_rows(). ESP_ERR_NO_MEM leaves it as it was. */
int macjr_tty_resize(macjr_tty_t *tty, int cols, int rows);

/* Free a tty and all of its FreeRTOS objects/buffers. */
void macjr_tty_destroy(macjr_tty_t *tty);

/* Read one line discipline result: blocks for a completed line in canonical
 * mode, or returns raw bytes per VMIN/VTIME semantics in raw mode. */
ssize_t macjr_tty_read(macjr_tty_t *tty, void *buf, size_t len);
/* Write process output (e.g. shell/app text, ANSI escapes) into the console. */
ssize_t macjr_tty_write(macjr_tty_t *tty, const void *buf, size_t len);

/* Keyboard driver calls this (task context recommended). */
void macjr_kbd_inject(macjr_tty_t *tty, const uint8_t *data, size_t len);

/* After writes / injects, call periodically to push dirty cells to the panel.
 * Only the front tty (macjr_tty_set_front) reaches the panel; on any other
 * the changed rows wait until it comes to the front. */
void macjr_display_flush(macjr_tty_t *tty);

/* Several ttys may share one display, like Linux virtual consoles: make
 * `tty` the one shown, repaint it whole, and return the one shown before
 * (NULL if none was chosen: then every tty draws). The others go on taking
 * writes in the background. The system monitor has a tty of its own and
 * switches to it and back. */
macjr_tty_t *macjr_tty_set_front(macjr_tty_t *tty);

/* A status badge in the display's bottom-right corner, "[label]" ending
 * one cell short of the last column (so on a frame: ═[label]═╝). It isn't
 * in any tty's cells: it is drawn over the bottom row of whichever tty is
 * shown, and moves with the front (programs, screenshots don't see it).
 * `label` is plain CP866 (at most MACJR_TTY_BADGE_MAX chars), drawn in ANSI
 * color `fg` (0-15) on black, the brackets grey. NULL or "" takes it away.
 * Redraws the bottom row of the tty in front at once. */
#define MACJR_TTY_BADGE_MAX 14
void macjr_tty_set_badge(const char *label, uint8_t fg);

/* The tty shown on the display: the one macjr_tty_set_front() chose last, or
 * NULL if none was chosen (then every tty draws). A program that draws on the
 * HAL itself (a graphic shell) owns the panel while this is its own tty or
 * NULL; when the monitor or a notice takes the front and gives it back, the
 * panel shows the tty's cells, and the program draws its picture again. */
macjr_tty_t *macjr_tty_front(void);

/* Copy of the whole console (cells, cursor, colors) for overlays such as the
 * system monitor: save it, draw something else, then restore it. */
typedef struct macjr_tty_screen macjr_tty_screen_t;
/* Snapshot the current screen. Returns NULL if out of memory. */
macjr_tty_screen_t *macjr_tty_save_screen(macjr_tty_t *tty);
/* Put a saved screen back, mark every row for redraw and free the snapshot.
 * Call macjr_display_flush() afterwards to show it. */
void macjr_tty_restore_screen(macjr_tty_t *tty, macjr_tty_screen_t *screen);

/* Accessors for the underlying console/termios/winsize state. */
macjr_vc_t *macjr_tty_vc(macjr_tty_t *tty);
struct macjr_termios *macjr_tty_termios(macjr_tty_t *tty);
struct macjr_winsize *macjr_tty_winsize(macjr_tty_t *tty);

/* The tty's size in cells. Only the code that creates a tty picks its size
 * (main.c, from the panel's pixels and the font); programs never assume
 * one: ttys differ (the panel's, a remote session's), so a program lays its
 * screen out from these -- rows anchored to the top or the bottom edge,
 * widths and list heights taking what is left. */
static inline int macjr_tty_cols(macjr_tty_t *tty) {
  return macjr_tty_winsize(tty)->ws_col;
}
static inline int macjr_tty_rows(macjr_tty_t *tty) {
  return macjr_tty_winsize(tty)->ws_row;
}
/* The display the tty draws on (a stream tty has none). Only for apps
 * agreed to draw graphics (the PNG viewer); console apps stay with the
 * tty. */
macjr_hal_display_t *macjr_tty_display(macjr_tty_t *tty);

/* App header bar character: CP866 double horizontal line. */
#define MACJR_TTY_HEADER_CHAR '\xCD'

/* Draw the app header on the top row, the title in brackets centered
 * between bars across the whole width, as the navigator's top edge (grey
 * bars, the title white on black):
 *
 *   ═════════════[SoftRock SDR]═════════════
 *
 * `title` is plain CP866 text without escapes. Leaves the cursor at the
 * start of row 2 and the colors reset; doesn't flush. */
void macjr_tty_header(macjr_tty_t *tty, const char *title);

#ifdef __cplusplus
}
#endif

#endif
