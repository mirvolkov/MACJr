/*
 * TTY lifecycle and the process-facing read/write/flush API. Glues together
 * the symbolic console (vc), the line discipline (ldisc, in ldisc_ntty.c),
 * and the HAL blitter; see tty_internal.h for the shared struct layout.
 */
#include "tty_internal.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "tty/hal_blit.h"
#include "tty/tty.h"
#include "esp_err.h"

/* Default termios: like a typical Linux tty in cooked mode -- ICRNL on
 * input, ONLCR on output, ICANON+ECHO+ECHOE+ISIG, ^C/^\/DEL/^D as the
 * usual control characters, VMIN=1 (read blocks for at least one byte). */
static void termios_default(struct macjr_termios *t) {
  memset(t, 0, sizeof(*t));
  t->c_iflag = MACJR_ICRNL;
  t->c_oflag = MACJR_OPOST | MACJR_ONLCR;
  t->c_lflag = MACJR_ISIG | MACJR_ICANON | MACJR_ECHO | MACJR_ECHOE;
  t->c_cc[MACJR_VINTR] = 0x03;   /* ^C */
  t->c_cc[MACJR_VQUIT] = 0x1c;   /* ^\ */
  t->c_cc[MACJR_VERASE] = 0x7f;  /* DEL */
  t->c_cc[MACJR_VEOF] = 0x04;    /* ^D */
  t->c_cc[MACJR_VMIN] = 1;
  t->c_cc[MACJR_VTIME] = 0;
}

/* Output post-processing (Linux termios "oflag" stage): expand LF to CRLF
 * when ONLCR is set, then hand the result to the console parser. Batches
 * through a small stack buffer so multi-KB writes don't need a heap alloc. */
void macjr_tty_emit(macjr_tty_t *tty, const uint8_t *data, size_t len) {
  if (!tty || !data || len == 0) {
    return;
  }

  xSemaphoreTake(tty->vc_lock, portMAX_DELAY);

  /* Tiny stack buffer expansion for LF -> CRLF */
  uint8_t tmp[256];

  if (tty->term.c_oflag & MACJR_OPOST) {
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
      uint8_t c = data[i];
      if ((tty->term.c_oflag & MACJR_ONLCR) && c == '\n') {
        if (j + 2 > sizeof(tmp)) {
          macjr_vc_write(&tty->vc, (const char *)tmp, j, tty->row_dirty);
          j = 0;
        }
        tmp[j++] = '\r';
        tmp[j++] = '\n';
      } else {
        if (j + 1 > sizeof(tmp)) {
          macjr_vc_write(&tty->vc, (const char *)tmp, j, tty->row_dirty);
          j = 0;
        }
        tmp[j++] = c;
      }
    }
    if (j > 0) {
      macjr_vc_write(&tty->vc, (const char *)tmp, j, tty->row_dirty);
    }
  } else {
    macjr_vc_write(&tty->vc, (const char *)data, len, tty->row_dirty);
  }

  xSemaphoreGive(tty->vc_lock);
}

ssize_t macjr_tty_write(macjr_tty_t *tty, const void *buf, size_t len) {
  if (!tty || !buf) {
    return -1;
  }
  /* User -> driver path mirrors Linux: output post-processing then console. */
  macjr_tty_emit(tty, (const uint8_t *)buf, len);
  return (ssize_t)len;
}

/* User-facing read(): delegates to the line discipline, which blocks for a
 * full line in canonical mode or applies VMIN/VTIME semantics in raw mode. */
ssize_t macjr_tty_read(macjr_tty_t *tty, void *buf, size_t len) {
  if (!tty || !buf) {
    return -1;
  }
  return macjr_ldisc_read(&tty->ldisc, (uint8_t *)buf, len);
}

/* Keyboard-driver entry point: feed raw input bytes into the line discipline. */
void macjr_kbd_inject(macjr_tty_t *tty, const uint8_t *data, size_t len) {
  if (!tty || !data || len == 0) {
    return;
  }
  macjr_ldisc_rx(&tty->ldisc, data, len);
}

/* The tty on the display (NULL: all of them draw), and the lock that makes
 * "am I in front?" and the blit one step against macjr_tty_set_front().
 * Only the ttys on the front one's display take turns: a tty on a display
 * of its own (a graphic shell's window) always draws.
 * Lock order: a tty's vc_lock, then s_front_lock. */
static macjr_tty_t *s_front;
static SemaphoreHandle_t s_front_lock;

/* The status badge (macjr_tty_set_badge), under s_front_lock. */
static macjr_cell_t s_badge[MACJR_TTY_BADGE_MAX + 2];
static int s_badge_len; /* cells, brackets included; 0: none */

/* Push every row touched since the last flush to the panel, then clear the
 * dirty bitmap. Always re-marks the cursor's row dirty first so the cursor
 * (drawn as part of the blit) stays visually in sync even if nothing else
 * on that row changed. A tty in the background keeps its dirty rows. */
void macjr_display_flush(macjr_tty_t *tty) {
  if (tty && tty->sink) {
    xSemaphoreTake(tty->vc_lock, portMAX_DELAY);
    macjr_tty_stream_flush(tty);
    xSemaphoreGive(tty->vc_lock);
    return;
  }
  if (!tty || !tty->hal) {
    return;
  }
  xSemaphoreTake(tty->vc_lock, portMAX_DELAY);
  xSemaphoreTake(s_front_lock, portMAX_DELAY);
  bool panel = !s_front || s_front->hal == tty->hal; /* the badge is the panel's */
  if (!s_front || s_front == tty || !panel) {
    if (tty->vc.cursor_r >= 0 && tty->vc.cursor_r < tty->vc.rows) {
      int cr = tty->vc.cursor_r;
      tty->row_dirty[cr >> 5] |= (1u << (cr & 31));
    }
    macjr_blit_overlay_t ov = {
        .row = tty->vc.rows - 1,
        .col = tty->vc.cols - 1 - s_badge_len,
        .len = s_badge_len,
        .cells = s_badge,
    };
    bool badge = panel && s_badge_len > 0 && ov.col >= 0;
    macjr_hal_blit_vc(tty->hal, &tty->vc, tty->row_dirty, tty->glyph_w, tty->glyph_h, tty->row_dirty_words,
                      badge ? &ov : NULL, &tty->shown);
    for (int i = 0; i < tty->row_dirty_words; i++) {
      tty->row_dirty[i] = 0;
    }
  }
  xSemaphoreGive(s_front_lock);
  xSemaphoreGive(tty->vc_lock);
}

void macjr_tty_set_badge(const char *label, uint8_t fg) {
  if (!s_front_lock) {
    return; /* no tty yet */
  }
  xSemaphoreTake(s_front_lock, portMAX_DELAY);
  int n = 0;
  if (label && *label) {
    s_badge[n++] = (macjr_cell_t){.ch = '[', .fg = 7, .bg = 0};
    for (const char *p = label; *p && n <= MACJR_TTY_BADGE_MAX; p++) {
      s_badge[n++] = (macjr_cell_t){.ch = (uint8_t)*p, .fg = (uint8_t)(fg & 15u), .bg = 0};
    }
    s_badge[n++] = (macjr_cell_t){.ch = ']', .fg = 7, .bg = 0};
  }
  s_badge_len = n;
  macjr_tty_t *front = s_front;
  xSemaphoreGive(s_front_lock);

  if (front) { /* its bottom row again: with the new badge, or without one */
    xSemaphoreTake(front->vc_lock, portMAX_DELAY);
    int r = front->vc.rows - 1;
    front->row_dirty[r >> 5] |= 1u << (r & 31);
    xSemaphoreGive(front->vc_lock);
    macjr_display_flush(front);
  }
}

macjr_tty_t *macjr_tty_set_front(macjr_tty_t *tty) {
  if (!tty || tty->sink) {
    return NULL; /* a stream tty is never on the display */
  }
  xSemaphoreTake(s_front_lock, portMAX_DELAY);
  macjr_tty_t *prev = s_front;
  s_front = tty;
  xSemaphoreGive(s_front_lock);
  xSemaphoreTake(tty->vc_lock, portMAX_DELAY);
  memset(tty->row_dirty, 0xFF, (size_t)tty->row_dirty_words * sizeof(uint32_t));
  xSemaphoreGive(tty->vc_lock);
  macjr_display_flush(tty);
  return prev;
}

macjr_tty_t *macjr_tty_front(void) {
  if (!s_front_lock) {
    return NULL;
  }
  xSemaphoreTake(s_front_lock, portMAX_DELAY);
  macjr_tty_t *front = s_front;
  xSemaphoreGive(s_front_lock);
  return front;
}

/* Allocate a tty of cols x rows cells drawn on `hal`, or sent to `sink`
 * (hal NULL), then bring up the console/termios/line-discipline state. Every
 * allocation/RTOS-object failure unwinds everything allocated so far before
 * returning NULL -- there's no partial/leaked tty on the failure path. */
static macjr_tty_t *tty_new(macjr_hal_display_t *hal, int cols, int rows, int glyph_w, int glyph_h,
                            macjr_tty_sink_t sink, void *sink_ctx) {
  if (cols < 1 || rows < 1) {
    return NULL;
  }

  if (!s_front_lock) { /* the first tty is made before any task draws */
    s_front_lock = xSemaphoreCreateMutex();
    if (!s_front_lock) {
      return NULL;
    }
  }

  macjr_tty_t *tty = (macjr_tty_t *)calloc(1, sizeof(*tty));
  if (!tty) {
    return NULL;
  }

  tty->hal = hal;
  tty->glyph_w = glyph_w;
  tty->glyph_h = glyph_h;
  tty->sink = sink;
  tty->sink_ctx = sink_ctx;
  tty->sink_cursor = -1;

  tty->cell_storage = (macjr_cell_t *)calloc((size_t)rows * (size_t)cols, sizeof(macjr_cell_t));
  if (!tty->cell_storage) {
    free(tty);
    return NULL;
  }

  /* One dirty bit per row, packed 32 to a word. */
  tty->row_dirty_words = (rows + 31) / 32;
  tty->row_dirty = (uint32_t *)calloc((size_t)tty->row_dirty_words, sizeof(uint32_t));
  if (!tty->row_dirty) {
    free(tty->cell_storage);
    free(tty);
    return NULL;
  }

  tty->vc_lock = xSemaphoreCreateMutex();
  tty->ldisc_lock = xSemaphoreCreateMutex();
  tty->line_sem = xSemaphoreCreateBinary();
  tty->raw_q = xQueueCreate(MACJR_RAW_QUEUE_LEN, sizeof(uint8_t));

  if (!tty->vc_lock || !tty->ldisc_lock || !tty->line_sem || !tty->raw_q) {
    /* Tear down whichever of the four RTOS objects above did get created. */
    if (tty->raw_q) {
      vQueueDelete(tty->raw_q);
    }
    if (tty->line_sem) {
      vSemaphoreDelete(tty->line_sem);
    }
    if (tty->ldisc_lock) {
      vSemaphoreDelete(tty->ldisc_lock);
    }
    if (tty->vc_lock) {
      vSemaphoreDelete(tty->vc_lock);
    }
    free(tty->row_dirty);
    free(tty->cell_storage);
    free(tty);
    return NULL;
  }

  macjr_vc_init(&tty->vc, rows, cols, tty->cell_storage);
  termios_default(&tty->term);
  tty->ws.ws_row = (uint16_t)rows;
  tty->ws.ws_col = (uint16_t)cols;
  tty->ws.ws_xpixel = (uint16_t)(cols * glyph_w);
  tty->ws.ws_ypixel = (uint16_t)(rows * glyph_h);

  macjr_ldisc_init(&tty->ldisc, tty);

  /* Force a full redraw on the first flush, since the panel's actual
   * contents (if any) are unknown at this point. */
  memset(tty->row_dirty, 0xFF, (size_t)tty->row_dirty_words * sizeof(uint32_t));

  return tty;
}

/* Allocate a tty sized to fill hal's pixel surface with glyph_w x glyph_h
 * cells. */
macjr_tty_t *macjr_tty_create(macjr_hal_display_t *hal, int glyph_w, int glyph_h) {
  if (!hal || glyph_w <= 0 || glyph_h <= 0) {
    return NULL;
  }
  return tty_new(hal, hal->width_px / glyph_w, hal->height_px / glyph_h, glyph_w, glyph_h, NULL, NULL);
}

macjr_tty_t *macjr_tty_create_stream(int cols, int rows, macjr_tty_sink_t sink, void *ctx) {
  if (!sink) {
    return NULL;
  }
  return tty_new(NULL, cols, rows, 8, 16, sink, ctx);
}

int macjr_tty_resize(macjr_tty_t *tty, int cols, int rows) {
  if (!tty || !tty->sink || cols < 1 || rows < 1) {
    return ESP_ERR_INVALID_ARG;
  }
  int words = (rows + 31) / 32;
  macjr_cell_t *cells = (macjr_cell_t *)calloc((size_t)rows * (size_t)cols, sizeof(macjr_cell_t));
  uint32_t *dirty = (uint32_t *)calloc((size_t)words, sizeof(uint32_t));
  if (!cells || !dirty) {
    free(cells);
    free(dirty);
    return ESP_ERR_NO_MEM;
  }
  xSemaphoreTake(tty->vc_lock, portMAX_DELAY);
  macjr_vc_t *vc = &tty->vc;
  for (int i = 0; i < rows * cols; i++) {
    cells[i] = (macjr_cell_t){.ch = ' ', .fg = vc->fg, .bg = vc->bg};
  }
  for (int r = 0; r < rows && r < vc->rows; r++) {
    memcpy(&cells[r * cols], &vc->cells[r * vc->cols], (size_t)(cols < vc->cols ? cols : vc->cols) * sizeof(macjr_cell_t));
  }
  free(tty->cell_storage);
  free(tty->row_dirty);
  tty->cell_storage = cells;
  tty->row_dirty = dirty;
  tty->row_dirty_words = words;
  vc->cells = cells;
  vc->rows = rows;
  vc->cols = cols;
  if (vc->cursor_r >= rows) {
    vc->cursor_r = rows - 1;
  }
  if (vc->cursor_c >= cols) {
    vc->cursor_c = cols - 1;
  }
  vc->wrap_pending = false;
  tty->ws.ws_row = (uint16_t)rows;
  tty->ws.ws_col = (uint16_t)cols;
  tty->ws.ws_xpixel = (uint16_t)(cols * tty->glyph_w);
  tty->ws.ws_ypixel = (uint16_t)(rows * tty->glyph_h);
  memset(tty->row_dirty, 0xFF, (size_t)words * sizeof(uint32_t));
  tty->sink_started = false; /* clear the terminal, then repaint it whole */
  xSemaphoreGive(tty->vc_lock);
  return ESP_OK;
}

void macjr_tty_destroy(macjr_tty_t *tty) {
  if (!tty) {
    return;
  }
  if (s_front_lock) {
    xSemaphoreTake(s_front_lock, portMAX_DELAY);
    if (s_front == tty) {
      s_front = NULL;
    }
    xSemaphoreGive(s_front_lock);
  }
  if (tty->raw_q) {
    vQueueDelete(tty->raw_q);
  }
  if (tty->line_sem) {
    vSemaphoreDelete(tty->line_sem);
  }
  if (tty->ldisc_lock) {
    vSemaphoreDelete(tty->ldisc_lock);
  }
  if (tty->vc_lock) {
    vSemaphoreDelete(tty->vc_lock);
  }
  macjr_hal_blit_forget(&tty->shown);
  free(tty->row_dirty);
  free(tty->cell_storage);
  free(tty);
}

struct macjr_tty_screen {
  macjr_vc_t vc;          /* cursor, colors, parser state; .cells is not used */
  macjr_cell_t cells[];   /* vc.rows * vc.cols */
};

macjr_tty_screen_t *macjr_tty_save_screen(macjr_tty_t *tty) {
  if (!tty) {
    return NULL;
  }
  size_t n = (size_t)tty->vc.rows * (size_t)tty->vc.cols;
  macjr_tty_screen_t *s = (macjr_tty_screen_t *)malloc(sizeof(*s) + n * sizeof(macjr_cell_t));
  if (!s) {
    return NULL;
  }
  xSemaphoreTake(tty->vc_lock, portMAX_DELAY);
  s->vc = tty->vc;
  memcpy(s->cells, tty->cell_storage, n * sizeof(macjr_cell_t));
  xSemaphoreGive(tty->vc_lock);
  return s;
}

void macjr_tty_restore_screen(macjr_tty_t *tty, macjr_tty_screen_t *screen) {
  if (!tty || !screen) {
    free(screen);
    return;
  }
  size_t n = (size_t)tty->vc.rows * (size_t)tty->vc.cols;
  xSemaphoreTake(tty->vc_lock, portMAX_DELAY);
  memcpy(tty->cell_storage, screen->cells, n * sizeof(macjr_cell_t));
  tty->vc = screen->vc;
  tty->vc.cells = tty->cell_storage;
  memset(tty->row_dirty, 0xFF, (size_t)tty->row_dirty_words * sizeof(uint32_t));
  xSemaphoreGive(tty->vc_lock);
  free(screen);
}

macjr_vc_t *macjr_tty_vc(macjr_tty_t *tty) {
  return tty ? &tty->vc : NULL;
}

struct macjr_termios *macjr_tty_termios(macjr_tty_t *tty) {
  return tty ? &tty->term : NULL;
}

struct macjr_winsize *macjr_tty_winsize(macjr_tty_t *tty) {
  return tty ? &tty->ws : NULL;
}

macjr_hal_display_t *macjr_tty_display(macjr_tty_t *tty) {
  return tty ? tty->hal : NULL;
}
