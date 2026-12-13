/*
 * MK52.ELF -- Elektronika MK-52 calculator: draws the screen and feeds /dev/kbrd keys to the
 * calculator core (mk52_core.c).
 *
 *   ══════════[Электроника МК-52]═══════════
 *
 *    ██ ███ █ ███ ███ █ █ ███ ███ ███ ███ -01
 *    ...  the VFD digit line (red): big block digits, five rows
 *    ...  (the font of the countdown timer), the exponent a superscript
 *
 *   АВТ   F  Г
 *
 * The big digits: 3 columns each (a minus 2, the point 1), a blank column
 * between glyphs, the exponent as plain text on the top row. -1.2345678-01
 * takes 40 columns, a program-mode line 39; a tty too narrow for what is
 * shown gets the plain one-line display.
 *
 * Labels are CP866 (the font's 128-255 page), written as \x escapes with
 * the text in a comment. The angle names follow the MK-52's Р-ГРД-Г switch.
 *
 * Everything is tty text, the digit line included.
 *
 * While a program runs the digit line is blank (the real VFD flickers) and
 * the core is stepped in 20 ms bursts between key checks, so С/П can stop
 * it and other tasks still get the CPU.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "keyboard.h"
#include "macjr.h"
#include "mk52_core.h"
#include "monitor.h"

#define RUN_SLICE_US 20000

#define DIGIT_H 5                          /* rows of the big digits */
#define DISP_ROW 3                         /* their top row, under the header */
#define STATUS_ROW (DISP_ROW + DIGIT_H + 2) /* a blank row between */
#define DISP_WIDTH (macjr_tty_cols(s_tty) - 1) /* plain line: right-aligned, a column short of the edge */
#define C_VFD "\x1b[91m"                   /* red, as the MK-52's VFD */

/* The big digit font: rows of full blocks (\xDB) and spaces, `w` columns
 * wide. 0-9 are the countdown timer's; the rest are what the display
 * shows: '-', '.', the program codes' L C Г E, and ЕГГОГ (O as 0). */
typedef struct {
  char c;
  int w;
  const char *row[DIGIT_H];
} glyph_t;

#define B "\xDB"
static const glyph_t GLYPHS[] = {
  {'0', 3, {B B B, B " " B, B " " B, B " " B, B B B}},
  {'1', 3, {" " B " ", B B " ", " " B " ", " " B " ", B B B}},
  {'2', 3, {B B B, "  " B, B B B, B "  ", B B B}},
  {'3', 3, {B B B, "  " B, " " B B, "  " B, B B B}},
  {'4', 3, {B " " B, B " " B, B B B, "  " B, "  " B}},
  {'5', 3, {B B B, B "  ", B B B, "  " B, B B B}},
  {'6', 3, {B B B, B "  ", B B B, B " " B, B B B}},
  {'7', 3, {B B B, "  " B, "  " B, " " B " ", " " B " "}},
  {'8', 3, {B B B, B " " B, B B B, B " " B, B B B}},
  {'9', 3, {B B B, B " " B, B B B, "  " B, B B B}},
  {'O', 3, {B B B, B " " B, B " " B, B " " B, B B B}},
  {'L', 3, {B "  ", B "  ", B "  ", B "  ", B B B}},
  {'C', 3, {B B B, B "  ", B "  ", B "  ", B B B}},
  {'\x83', 3, {B B B, B "  ", B "  ", B "  ", B "  "}}, /* Г */
  {'E', 3, {B B B, B "  ", B B " ", B "  ", B B B}},
  {'-', 2, {"  ", "  ", B B, "  ", "  "}},
  {'.', 1, {" ", " ", " ", " ", B}},
  {' ', 1, {" ", " ", " ", " ", " "}},
};
#undef B

#define TXT_TITLE "\x9D\xAB\xA5\xAA\xE2\xE0\xAE\xAD\xA8\xAA\xA0 \x8C\x8A-52" /* Электроника МК-52 */
#define TXT_AUTO "\x80\x82\x92"   /* АВТ: run mode */
#define TXT_PRG "\x8F\x90\x83"    /* ПРГ: program mode */
#define TXT_RAD "\x90"            /* Р: radians */
#define TXT_GRD "\x83\x90\x84"    /* ГРД: grads */
#define TXT_DEG "\x83"            /* Г: degrees */
#define TXT_RUN "\x91\x97\xF0\x92" /* СЧЁТ: a program is running */

static const char *TAG = "mk52";

static macjr_tty_t *s_tty;

/* /dev/kbrd code -> calculator key; see the layout table in keyboard.h. */
static int key_of(uint8_t code) {
  switch (code) {
  case KEY_MK_0: return MK_KEY_0;
  case KEY_MK_1: return MK_KEY_1;
  case KEY_MK_2: return MK_KEY_2;
  case KEY_MK_3: return MK_KEY_3;
  case KEY_MK_4: return MK_KEY_4;
  case KEY_MK_5: return MK_KEY_5;
  case KEY_MK_6: return MK_KEY_6;
  case KEY_MK_7: return MK_KEY_7;
  case KEY_MK_8: return MK_KEY_8;
  case KEY_MK_9: return MK_KEY_9;
  case KEY_MK_DOT: return MK_KEY_DOT;
  case KEY_MK_NEG: return MK_KEY_NEG;
  case KEY_MK_EE: return MK_KEY_EE;
  case KEY_MK_CX: return MK_KEY_CX;
  case KEY_MK_ENTER: return MK_KEY_ENTER;
  case KEY_MK_SWAP: return MK_KEY_SWAP;
  case KEY_MK_PLUS: return MK_KEY_PLUS;
  case KEY_MK_MINUS: return MK_KEY_MINUS;
  case KEY_MK_MUL: return MK_KEY_MUL;
  case KEY_MK_DIV: return MK_KEY_DIV;
  case KEY_MK_F: return MK_KEY_F;
  case KEY_MK_K: return MK_KEY_K;
  case KEY_MK_X_TO_P: return MK_KEY_STO;
  case KEY_MK_P_TO_X: return MK_KEY_RCL;
  case KEY_MK_STEP_FWD: return MK_KEY_SST;
  case KEY_MK_STEP_BCK: return MK_KEY_BST;
  case KEY_MK_BP: return MK_KEY_BP;
  case KEY_MK_PP: return MK_KEY_PP;
  case KEY_MK_VO: return MK_KEY_VO;
  case KEY_MK_SP: return MK_KEY_SP;
  case KEY_MK_A_UP: return MK_KEY_A_UP;
  case KEY_MK_UPDOWN: return MK_KEY_UPDOWN;
  default: return -1;
  }
}

static void out(const char *s) {
  macjr_tty_write(s_tty, s, strlen(s));
}

static void draw_static(void) {
  out("\x1b[?25l\x1b[0m\x1b[2J");
  macjr_tty_header(s_tty, TXT_TITLE);
}

static const glyph_t *glyph_of(char c) {
  for (size_t i = 0; i < sizeof(GLYPHS) / sizeof(GLYPHS[0]); i++) {
    if (GLYPHS[i].c == c) {
      return &GLYPHS[i];
    }
  }
  return NULL;
}

/* Split a number's display into mantissa and exponent: "-1.2345678-01"
 * and the entry form "1.5 -03" end in a sign (or a space) and two digits,
 * which a number without an exponent never does past its first column.
 * `exp` gets "-01" / " 03", or "" if there is none; `mant` the rest,
 * trailing spaces cut. */
static void split_exp(const char *s, char *mant, char *exp) {
  size_t n = strlen(s);
  exp[0] = '\0';
  strcpy(mant, s);
  if (n >= 4 && (s[n - 3] == '-' || s[n - 3] == ' ') && s[n - 2] >= '0' && s[n - 2] <= '9' &&
      s[n - 1] >= '0' && s[n - 1] <= '9') {
    strcpy(exp, s + n - 3);
    mant[n - 3] = '\0';
    for (size_t l = strlen(mant); l > 0 && mant[l - 1] == ' '; l--) {
      mant[l - 1] = '\0';
    }
  }
}

/* The width of `big` in big glyphs (a blank column between them) and of
 * `exp` after it; -1 if a character has no glyph. */
static int big_width(const char *big, const char *exp) {
  int w = 0;
  for (const char *c = big; *c; c++) {
    const glyph_t *g = glyph_of(*c);
    if (!g) {
      return -1;
    }
    w += (c != big) + g->w;
  }
  if (exp[0]) {
    w += 1 + (int)strlen(exp);
  }
  return w;
}

/* The VFD digit line: `big` in the big font, `exp` as a superscript after
 * it, right-aligned; plain text when it doesn't fit the tty. */
static void draw_disp(const char *big, const char *exp) {
  char line[512];
  int cols = macjr_tty_cols(s_tty);
  int w = big_width(big, exp);
  for (int r = 0; r < DIGIT_H; r++) {
    snprintf(line, sizeof(line), "\x1b[%d;1H\x1b[K", DISP_ROW + r);
    out(line);
  }
  if (w < 0 || w > cols) { /* the plain line, on the digits' middle row */
    snprintf(line, sizeof(line), "\x1b[%d;1H" C_VFD "%*s%s", DISP_ROW + DIGIT_H / 2, DISP_WIDTH - (int)strlen(exp),
             big, exp);
    out(line);
  } else if (w > 0) {
    for (int r = 0; r < DIGIT_H; r++) {
      int p = snprintf(line, sizeof(line), "\x1b[%d;%dH" C_VFD, DISP_ROW + r, cols - w + 1);
      for (const char *c = big; *c && p < (int)sizeof(line) - 16; c++) {
        p += snprintf(line + p, sizeof(line) - p, "%s%s", c != big ? " " : "", glyph_of(*c)->row[r]);
      }
      if (r == 0 && exp[0]) {
        snprintf(line + p, sizeof(line) - p, " %s", exp);
      }
      out(line);
    }
  }
  out("\x1b[0m");
  macjr_display_flush(s_tty);
}

static void draw_state(const mk52_t *m) {
  static const char *angle[] = {TXT_RAD, TXT_GRD, TXT_DEG};
  char disp[32] = "", mant[32], exp[8];
  char line[64];

  snprintf(line, sizeof(line), "\x1b[%d;1H\x1b[K\x1b[97m %-4s  \x1b[93m%c  \x1b[97m%-3s  \x1b[91m%s",
           STATUS_ROW, m->mode == MK_MODE_PRG ? TXT_PRG : TXT_AUTO, m->prefix ? m->prefix : ' ',
           angle[m->angle], m->running ? TXT_RUN : "");
  out(line);

  if (!m->running) {
    mk52_display(m, disp, sizeof(disp));
  }
  if (m->mode == MK_MODE_PRG) { /* codes and address: all big */
    strcpy(mant, disp);
    exp[0] = '\0';
  } else {
    split_exp(disp, mant, exp);
  }
  draw_disp(mant, exp);
}

/* Never returns: the calculator runs until power off. Cx comes as ESC
 * but stays the calculator's clear key here. */
int main(int argc, char *argv[], macjr_tty_t *tty) {
  static mk52_t m;
  s_tty = tty;
  mk52_reset(&m);

  int fd = open(KBD_DEV_PATH, O_RDONLY);
  if (fd < 0) {
    ESP_LOGE(TAG, "open %s failed", KBD_DEV_PATH); /* no errno in programs */
  }
  draw_static();
  draw_state(&m);

  for (;;) {
    uint8_t code;

    if (m.running) {
      int64_t until = esp_timer_get_time() + RUN_SLICE_US;
      while (m.running && esp_timer_get_time() < until) {
        mk52_step(&m);
      }
      if (fd >= 0 && read(fd, &code, 1) == 1 && key_of(code) >= 0) {
        mk52_key(&m, (mk52_key_t)key_of(code));
      }
      if (!m.running) {
        fcntl(fd, F_SETFL, 0);
        draw_state(&m);
      }
      vTaskDelay(1);
      continue;
    }

    if (fd < 0 || read(fd, &code, 1) != 1) { /* blocks until a key */
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    int key = key_of(code);
    if (key < 0) {
      continue;
    }
    mk52_key(&m, (mk52_key_t)key);
    if (m.running) {
      fcntl(fd, F_SETFL, O_NONBLOCK);
    }
    draw_state(&m);
  }
}
