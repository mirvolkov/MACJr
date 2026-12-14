/*
 * A tty with no display (macjr_tty_create_stream): its flush sends the rows
 * that changed to a byte stream as text for a terminal at the other end --
 * an SSH client -- instead of drawing glyphs. The terminal shows the
 * tty's cells (its own size, the client's window): each changed row
 * whole (cursor to its start, then its cells), 16-color SGR where the
 * colors change, the CP866 page as UTF-8, then the cursor where the
 * program left it. The first flush clears the terminal's screen.
 */
#include "tty_internal.h"

#include <stdio.h>
#include <string.h>

/* CP866 128-255 (the font's page, font_builtin.c) as Unicode. */
static const uint16_t s_cp866[128] = {
  /* 0x80 А..Я */
  0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
  0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F,
  0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427,
  0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F,
  /* 0xA0 а..п */
  0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437,
  0x0438, 0x0439, 0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F,
  /* 0xB0 shades and box drawing */
  0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
  0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
  0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
  0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
  0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
  0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
  /* 0xE0 р..я */
  0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
  0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F,
  /* 0xF0 Ё ё Є є Ї ї Ў ў ° ∙ · √ № ¤ ■ nbsp */
  0x0401, 0x0451, 0x0404, 0x0454, 0x0407, 0x0457, 0x040E, 0x045E,
  0x00B0, 0x2219, 0x00B7, 0x221A, 0x2116, 0x00A4, 0x25A0, 0x00A0,
};

/* Output gathered and handed to the sink in pieces. */
typedef struct {
  macjr_tty_t *tty;
  char buf[256];
  size_t len;
} out_t;

static void out_flush(out_t *o) {
  if (o->len) {
    o->tty->sink(o->tty->sink_ctx, o->buf, o->len);
    o->len = 0;
  }
}

static void out_bytes(out_t *o, const char *s, size_t n) {
  if (o->len + n > sizeof(o->buf)) {
    out_flush(o);
  }
  memcpy(o->buf + o->len, s, n);
  o->len += n;
}

static void out_str(out_t *o, const char *s) {
  out_bytes(o, s, strlen(s));
}

/* A cell's character: ASCII as is, the CP866 page as UTF-8. */
static void out_glyph(out_t *o, uint16_t ch) {
  uint32_t u;
  if (ch >= 0x20 && ch < 0x7F) {
    char c = (char)ch;
    out_bytes(o, &c, 1);
    return;
  }
  if (ch >= 0x80 && ch <= 0xFF) {
    u = s_cp866[ch - 0x80];
  } else if (ch == 30) {
    u = 0x25B2; /* ▲ (the scroll bar's) */
  } else if (ch == 31) {
    u = 0x25BC; /* ▼ */
  } else {
    out_bytes(o, " ", 1); /* control codes, 0x7F: blank, as on the panel */
    return;
  }
  char utf8[3];
  if (u < 0x800) {
    utf8[0] = (char)(0xC0 | (u >> 6));
    utf8[1] = (char)(0x80 | (u & 0x3F));
    out_bytes(o, utf8, 2);
  } else {
    utf8[0] = (char)(0xE0 | (u >> 12));
    utf8[1] = (char)(0x80 | ((u >> 6) & 0x3F));
    utf8[2] = (char)(0x80 | (u & 0x3F));
    out_bytes(o, utf8, 3);
  }
}

/* SGR for ANSI colors 0-15 (8-15: the bright ones). A bright color goes
 * as its plain one and then the bright code (90-97 / 100-107): a terminal
 * that doesn't know the bright codes (a VT102 one, minicom) ignores them
 * and keeps the plain color rather than its default gray. Dark gray (8)
 * falls back to light gray, not to black on black. */
static void out_colors(out_t *o, uint8_t fg, uint8_t bg) {
  char s[40];
  int n = snprintf(s, sizeof(s), "\x1b[0;%d", fg < 8 ? 30 + fg : fg == 8 ? 37 : 30 + (fg - 8));
  if (fg >= 8) {
    n += snprintf(s + n, sizeof(s) - n, ";%d", 90 + (fg - 8));
  }
  n += snprintf(s + n, sizeof(s) - n, ";%d", 40 + (bg & 7));
  if (bg >= 8) {
    n += snprintf(s + n, sizeof(s) - n, ";%d", 100 + (bg - 8));
  }
  snprintf(s + n, sizeof(s) - n, "m");
  out_str(o, s);
}

/* Under tty->vc_lock (macjr_display_flush()). */
void macjr_tty_stream_flush(macjr_tty_t *tty) {
  out_t o = {.tty = tty};
  char s[40];
  const macjr_vc_t *vc = &tty->vc;
  int cr = vc->cursor_r < 0 ? 0 : vc->cursor_r >= vc->rows ? vc->rows - 1 : vc->cursor_r;
  int cc = vc->cursor_c < 0 ? 0 : vc->cursor_c >= vc->cols ? vc->cols - 1 : vc->cursor_c;
  int shown = vc->cursor_visible ? 1 : 0;
  bool dirty = false;
  for (int i = 0; i < tty->row_dirty_words; i++) {
    dirty |= tty->row_dirty[i] != 0;
  }
  if (!dirty && tty->sink_started && cr == tty->sink_cr && cc == tty->sink_cc && shown == tty->sink_cursor) {
    return; /* nothing new for the terminal */
  }
  if (!tty->sink_started) {
    out_str(&o, "\x1b[0m\x1b[H\x1b[2J"); /* the terminal's screen: ours from now on */
    tty->sink_started = true;
  }
  for (int r = 0; r < vc->rows; r++) {
    if (!(tty->row_dirty[r >> 5] & (1u << (r & 31)))) {
      continue;
    }
    snprintf(s, sizeof(s), "\x1b[%d;1H", r + 1);
    out_str(&o, s);
    int fg = -1, bg = -1;
    for (int c = 0; c < vc->cols; c++) {
      const macjr_cell_t *cell = &vc->cells[r * vc->cols + c];
      if (cell->fg != fg || cell->bg != bg) {
        fg = cell->fg;
        bg = cell->bg;
        out_colors(&o, (uint8_t)fg, (uint8_t)bg);
      }
      out_glyph(&o, cell->ch);
    }
  }
  for (int i = 0; i < tty->row_dirty_words; i++) {
    tty->row_dirty[i] = 0;
  }
  snprintf(s, sizeof(s), "\x1b[0m\x1b[%d;%dH", cr + 1, cc + 1);
  out_str(&o, s);
  tty->sink_cr = cr;
  tty->sink_cc = cc;
  if (shown != tty->sink_cursor) {
    out_str(&o, shown ? "\x1b[?25h" : "\x1b[?25l");
    tty->sink_cursor = shown;
  }
  out_flush(&o);
}
