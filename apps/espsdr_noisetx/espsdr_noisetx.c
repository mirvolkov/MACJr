/*
 * ESPSDR_NOISETX.ELF -- wideband white-noise transmitter on the ESP32-S3 Wi-Fi
 * radio (components/hal/espsdr, raw I/Q playback). A buffer of random I/Q
 * samples looped at 40 or 80 Msps fills the whole native bandwidth with
 * noise, centered on a 2.4 GHz channel -- a signal to measure the real
 * occupied width of with an external SDR.
 *
 *   ═══════════[Noise transmitter]══════════════  (macjr_tty_header)
 *
 *   TX        ON                   (green ON / red OFF)
 *
 *   Channel   7    2442 MHz
 *   Rate      80 Msps  (±40 MHz)
 *   Span      2402 - 2482 MHz
 *   Power     backoff 15.0 dB
 *
 *   (status / error line)
 *
 *    +/- channel   В↑ rate   П→x x→П power
 *    С/П transmit   Cx exit
 *
 * The playback loops 16128 random samples, so the spectrum is a dense comb
 * (~5 kHz lines) filling the band envelope, not truly continuous noise;
 * for a width measurement it reads as a flat block.
 *
 * TRANSMITS RF. Use a dummy load or a shielded setup, or an amateur licence
 * for the band. Cx stops the carrier and exits; a forced kill (F+Cx) leaves
 * it transmitting until the board is reset.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_random.h"
#include "espsdr.h"
#include "keyboard.h"
#include "macjr.h"

#define N_SAMPLES ESPSDR_TX_MAX_SAMPLES /* 16128, a multiple of 256 */

#define ROW_TX    3
#define ROW_CHAN  5
#define ROW_RATE  6
#define ROW_SPAN  7
#define ROW_POWER 8
#define ROW_MSG   10
#define ROW_STEP  11 /* last espsdr bring-up step (debug trace) */
#define ROW_HINT  (macjr_tty_rows(s_tty) - 1) /* the two bottom rows */

#define KEY_CHAN_UP   KEY_MK_PLUS   /* +  */
#define KEY_CHAN_DOWN KEY_MK_MINUS  /* −  */
#define KEY_RATE      KEY_MK_ENTER  /* В↑ */
#define KEY_PWR_UP    KEY_MK_P_TO_X /* П→x */
#define KEY_PWR_DOWN  KEY_MK_X_TO_P /* x→П */
#define KEY_TX        KEY_MK_SP     /* С/П */
#define KEY_BACK      KEY_ESC       /* Cx  */

static macjr_tty_t *s_tty;
static uint32_t *s_buf;     /* the noise waveform, in heap */

static unsigned s_chan = 7;        /* 2.4 GHz channel 1..13 */
static uint32_t s_rate = 80000000; /* 40 or 80 Msps */
static unsigned s_backoff = 60;    /* quarter-dB (60 = 15.0 dB) */
static bool s_tx;                  /* transmitting */
static const char *s_msg;

static unsigned center_mhz(void) { return 2412u + 5u * (s_chan - 1u); }

static void out(const char *s) { macjr_tty_write(s_tty, s, strlen(s)); }

static void line(int r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void line(int r, const char *fmt, ...) {
  char buf[96];
  int n = snprintf(buf, sizeof(buf), "\x1b[%d;1H", r);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  out(buf);
  out("\x1b[K");
}

static void draw(void) {
  unsigned c = center_mhz();
  unsigned half = (unsigned)(s_rate / 2000000u); /* MHz */
  line(ROW_TX, "\x1b[96mTX        %s", s_tx ? "\x1b[92mON " : "\x1b[91mOFF");
  line(ROW_CHAN, "\x1b[96mChannel   \x1b[97m%-2u   %u MHz", s_chan, c);
  line(ROW_RATE, "\x1b[96mRate      \x1b[97m%u Msps  (\xb1%u MHz)", (unsigned)(s_rate / 1000000u), half);
  line(ROW_SPAN, "\x1b[96mSpan      \x1b[97m%u - %u MHz", c - half, c + half);
  line(ROW_POWER, "\x1b[96mPower     \x1b[97mbackoff %u.%u dB", s_backoff / 4, (s_backoff % 4) * 25 / 10);
  line(ROW_MSG, "\x1b[91m%s", s_msg ? s_msg : "");
  /* CP866: В↑ П→x x→П С/П (no arrows in the font) */
  line(ROW_HINT, "\x1b[90m +/- channel  \x82^ rate  \x8Fx/x\x8F power");
  line(ROW_HINT + 1, "\x1b[90m \x91/\x8F transmit   Cx exit");
  out("\x1b[0m");
  macjr_display_flush(s_tty);
}

/* espsdr trace hook: show each bring-up step before it runs, so a hang
 * leaves the step it stopped in on the screen. */
static void on_step(const char *step) {
  line(ROW_STEP, "\x1b[90mstep: %s", step);
  macjr_display_flush(s_tty);
  sys_delay(20); /* let the panel take it before the step runs */
}

/* Apply the current channel/rate/power: (re)start playback if TX is on. */
static void apply(void) {
  if (!s_tx) {
    return;
  }
  espsdr_tx_stop();
  esp_err_t err = espsdr_tx_start(s_chan, s_rate, s_backoff);
  if (err != ESP_OK) {
    s_tx = false;
    s_msg = "transmit start failed";
  }
}

static void toggle_tx(void) {
  if (s_tx) {
    espsdr_tx_stop();
    s_tx = false;
    s_msg = NULL;
    return;
  }
  esp_err_t err = espsdr_tx_start(s_chan, s_rate, s_backoff);
  if (err == ESP_OK) {
    s_tx = true;
    s_msg = NULL;
  } else {
    s_msg = "transmit start failed";
  }
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  s_tty = tty;
  out("\x1b[0m\x1b[2J\x1b[?25l");
  macjr_tty_header(s_tty, "Noise transmitter");
  macjr_display_flush(s_tty);

  /* Open the radio before the 64 KB buffer so they don't fight over RAM.
   * The trace hook shows each bring-up step on row 11 while this undocumented
   * RF path is still experimental. */
  espsdr_set_trace(on_step);
  esp_err_t err = espsdr_open();
  if (err != ESP_OK) {
    line(ROW_MSG, "\x1b[91mradio init failed: %s", esp_err_to_name(err));
    macjr_display_flush(s_tty);
    sys_delay(4000);
    espsdr_close();
    espsdr_set_trace(NULL);
    return 1;
  }

  s_buf = malloc((size_t)N_SAMPLES * sizeof(uint32_t));
  if (!s_buf) {
    line(ROW_MSG, "\x1b[91mout of memory");
    macjr_display_flush(s_tty);
    sys_delay(1500);
    espsdr_close();
    espsdr_set_trace(NULL);
    return 1;
  }

  /* White noise: each 32-bit word is a random 10-bit I and 10-bit Q (the
   * low 20 bits), upper bits zero as the playback engine requires. */
  for (unsigned i = 0; i < N_SAMPLES; i++) {
    s_buf[i] = esp_random() & 0x000fffffu;
  }

  err = espsdr_tx_load(s_buf, N_SAMPLES);
  if (err != ESP_OK) {
    line(ROW_MSG, "\x1b[91mload failed: %s", esp_err_to_name(err));
    macjr_display_flush(s_tty);
    sys_delay(2000);
    espsdr_close();
    espsdr_set_trace(NULL);
    free(s_buf);
    return 1;
  }

  draw();
  for (;;) {
    int k = sys_getkey();
    switch (k) {
    case KEY_CHAN_UP:
      if (s_chan < 13) { s_chan++; apply(); }
      break;
    case KEY_CHAN_DOWN:
      if (s_chan > 1) { s_chan--; apply(); }
      break;
    case KEY_RATE:
      s_rate = s_rate == 80000000 ? 40000000 : 80000000;
      apply();
      break;
    case KEY_PWR_UP: /* more backoff = less power */
      if (s_backoff < 120) { s_backoff += 4; apply(); }
      break;
    case KEY_PWR_DOWN:
      if (s_backoff >= 4) { s_backoff -= 4; apply(); }
      break;
    case KEY_TX:
      toggle_tx();
      break;
    case KEY_BACK:
      espsdr_tx_stop();
      espsdr_close();
      espsdr_set_trace(NULL);
      free(s_buf);
      return 0;
    }
    draw();
  }
}
