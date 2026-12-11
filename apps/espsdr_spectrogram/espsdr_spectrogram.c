/*
 * ESPSDR_SPECTROGRAM.ELF -- a spectrogram of the ESP32-S3 radio's band (components/hal/
 * espsdr, raw I/Q receive): a scrolling waterfall and a spectrum graph.
 *
 *   2440.000 MHz  16 Msps  gain 24          <- tty, top row
 *   ▂▃▂▅█▆▃▂▂▂ ...                          <- spectrum (display HAL)
 *   ░░▒▒▓▓░░ ...                            <- waterfall, newest on top
 *   2432       2440       2448              <- tty, bottom row: the scale
 *
 * Each frame captures NFFT * AVG samples, runs an averaged, Hann-windowed
 * periodogram (NFFT bins, DC in the middle), and paints one waterfall row.
 * The colours span RANGE_DB above a floor that follows the quietest bin.
 *
 *   +/-      tune by the step         ↔   step 1 / 5 / 20 MHz
 *   П→x x→П  gain up / down            В↑  16 / 80 Msps (16 / 80 MHz span)
 *   Cx       exit
 *
 * The system monitor (F + K) may come up over it at any time: the capture
 * and the waterfall go on behind it, and show again when it closes.
 *
 * Draws on the display HAL (an agreed exception, like the image viewer):
 * the graphics take the screen between the tty's top and bottom rows, laid
 * out from the display's and the tty's sizes. Receive only; the radio is
 * taken from Wi-Fi while this runs.
 */
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "espsdr.h"
#include "keyboard.h"
#include "macjr.h"
#include "monitor.h"

#define NFFT     512
#define AVG      16
#define SNAP     (NFFT * AVG) /* samples per frame (<= ESPSDR_RX_MAX_SAMPLES) */
#define RANGE_DB 40.0f        /* across the palette */
#define GAIN_STEP 4
#define HINT_MS  4000         /* the keys on the bottom row at the start */
#define POLL_MS  50

#define KEY_TUNE_UP   KEY_MK_PLUS
#define KEY_TUNE_DOWN KEY_MK_MINUS
#define KEY_STEP      KEY_MK_SWAP
#define KEY_GAIN_UP   KEY_MK_P_TO_X
#define KEY_GAIN_DOWN KEY_MK_X_TO_P
#define KEY_RATE      KEY_MK_ENTER

static const uint32_t s_steps[] = {1000000u, 5000000u, 20000000u};
#define NSTEPS ((int) (sizeof(s_steps) / sizeof(s_steps[0])))

static macjr_tty_t *s_tty;
static macjr_hal_display_t *s_d;
static int s_w, s_spec_y, s_spec_h, s_wf_y, s_wf_h; /* the graphics' place */

static float s_re[NFFT], s_im[NFFT], s_win[NFFT], s_db[NFFT];
static uint8_t s_pal[256][3];
static uint8_t *s_idx; /* s_w palette indices: the newest row */
static float s_floor;
static bool s_floor_set;

/* in-place radix-2 FFT */
static void fft(float *re, float *im, int n) {
  for (int i = 1, j = 0; i < n; i++) {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1) {
      j ^= bit;
    }
    j ^= bit;
    if (i < j) {
      float t = re[i];
      re[i] = re[j];
      re[j] = t;
      t = im[i];
      im[i] = im[j];
      im[j] = t;
    }
  }
  for (int len = 2; len <= n; len <<= 1) {
    float ang = -2.0f * (float) M_PI / len;
    float wr = cosf(ang), wi = sinf(ang);
    for (int i = 0; i < n; i += len) {
      float cr = 1.0f, ci = 0.0f;
      for (int k = 0; k < len / 2; k++) {
        int a = i + k, b = a + len / 2;
        float xr = re[b] * cr - im[b] * ci;
        float xi = re[b] * ci + im[b] * cr;
        re[b] = re[a] - xr;
        im[b] = im[a] - xi;
        re[a] += xr;
        im[a] += xi;
        float ncr = cr * wr - ci * wi;
        ci = cr * wi + ci * wr;
        cr = ncr;
      }
    }
  }
}

/* 0..255 -> black, blue, cyan, green, yellow, red, white */
static void pal888(int v, uint8_t *o) {
  int r, g, b;
  if (v < 32) {
    r = 0, g = 0, b = v * 4;
  } else if (v < 96) {
    r = 0, g = (v - 32) * 4, b = 128 + (v - 32) * 2;
  } else if (v < 160) {
    r = (v - 96) * 4, g = 255, b = 255 - (v - 96) * 4;
  } else if (v < 224) {
    r = 255, g = 255 - (v - 160) * 4, b = 0;
  } else {
    r = 255, g = (v - 224) * 4, b = (v - 224) * 4;
  }
  o[0] = r > 255 ? 255 : r < 0 ? 0 : r;
  o[1] = g > 255 ? 255 : g < 0 ? 0 : g;
  o[2] = b > 255 ? 255 : b < 0 ? 0 : b;
}

/* One averaged periodogram of `iq` into s_idx. */
static void analyze(const uint32_t *iq) {
  static float acc[NFFT];
  memset(acc, 0, sizeof(acc));
  for (int j = 0; j < AVG; j++) {
    const uint32_t *blk = iq + (size_t) j * NFFT;
    for (int k = 0; k < NFFT; k++) {
      s_re[k] = espsdr_i(blk[k]) * s_win[k];
      s_im[k] = espsdr_q(blk[k]) * s_win[k];
    }
    fft(s_re, s_im, NFFT);
    for (int k = 0; k < NFFT; k++) {
      int src = (k + NFFT / 2) & (NFFT - 1); /* DC in the middle */
      acc[k] += s_re[src] * s_re[src] + s_im[src] * s_im[src];
    }
  }
  float fmin = 1e30f;
  for (int k = 0; k < NFFT; k++) {
    s_db[k] = 10.0f * log10f(acc[k] / AVG + 1e-3f);
    if (k != NFFT / 2 && s_db[k] < fmin) { /* not the DC spike */
      fmin = s_db[k];
    }
  }
  if (!s_floor_set) {
    s_floor = fmin;
    s_floor_set = true;
  } else {
    s_floor += 0.1f * (fmin - s_floor);
  }
  float scale = 255.0f / RANGE_DB;
  for (int x = 0; x < s_w; x++) {
    float fb = (float) x * (NFFT - 1) / (s_w - 1);
    int b0 = (int) fb, b1 = b0 < NFFT - 1 ? b0 + 1 : b0;
    float d = s_db[b0] + (fb - b0) * (s_db[b1] - s_db[b0]);
    int v = (int) ((d - s_floor) * scale);
    s_idx[x] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t) v;
  }
}

static void out(const char *s) {
  macjr_tty_write(s_tty, s, strlen(s));
}

/* The top row: where the receiver is. */
static void draw_status(const char *err) {
  espsdr_rx_info_t info;
  char line[96];
  espsdr_rx_info(&info);
  if (err) {
    snprintf(line, sizeof(line), "\x1b[1;1H\x1b[2K\x1b[91m%s", err);
  } else {
    snprintf(line, sizeof(line), "\x1b[1;1H\x1b[2K\x1b[97m%lu.%03lu MHz \x1b[96m%s gain %u",
             (unsigned long) (info.lo_hz / 1000000u), (unsigned long) (info.lo_hz / 1000u % 1000u),
             info.rate == ESPSDR_RX_80M ? "80M" : "16M", info.gain);
  }
  out(line);
  macjr_display_flush(s_tty);
}

/* The bottom row: the frequency scale (left edge, centre, right edge), or
 * the keys while `hint`. */
static void draw_scale(bool hint, uint32_t step) {
  int cols = macjr_tty_cols(s_tty);
  char line[160];
  int n = snprintf(line, sizeof(line), "\x1b[%d;1H\x1b[2K", macjr_tty_rows(s_tty));
  if (hint) {
    snprintf(line + n, sizeof(line) - n,
             "\x1b[37m+- %luMHz  <-> step  \x8Fx/x\x8F gain  \x82^ span", (unsigned long) (step / 1000000u));
  } else {
    espsdr_rx_info_t info;
    espsdr_rx_info(&info);
    unsigned half = info.rate == ESPSDR_RX_80M ? 40u : 8u; /* MHz */
    unsigned mhz = info.lo_hz / 1000000u;
    char l[8], c[8], r[8];
    snprintf(l, sizeof(l), "%u", mhz - half);
    snprintf(c, sizeof(c), "%u", mhz);
    snprintf(r, sizeof(r), "%u", mhz + half);
    char row[64];
    int w = cols < (int) sizeof(row) - 1 ? cols : (int) sizeof(row) - 1;
    memset(row, ' ', w);
    row[w] = '\0';
    memcpy(row, l, strlen(l));
    int cpos = (w - (int) strlen(c)) / 2;
    memcpy(row + cpos, c, strlen(c));
    memcpy(row + w - strlen(r), r, strlen(r));
    snprintf(line + n, sizeof(line) - n, "\x1b[37m%s", row);
  }
  out(line);
  out("\x1b[1;1H");
  macjr_display_flush(s_tty);
}

/* The whole screen again: the tty rows, the graphics black. */
static void redraw(bool hint, uint32_t step, const char *err) {
  out("\x1b[0m\x1b[2J\x1b[?25l");
  macjr_display_flush(s_tty);
  if (s_d->fill_rect) {
    s_d->fill_rect(s_d, 0, s_spec_y, s_w, s_spec_h + s_wf_h, 0);
  }
  draw_status(err);
  draw_scale(hint, step);
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void) argc;
  (void) argv;
  s_tty = tty;
  s_d = macjr_tty_display(tty);
  if (!s_d || !s_d->blit_rgb888) {
    out("ESPSDR_SPECTROGRAM: this display can't show pictures\r\n");
    return 1;
  }
  /* between the top and the bottom tty rows: a fifth for the spectrum */
  int cell_h = s_d->height_px / macjr_tty_rows(tty);
  s_w = s_d->width_px;
  s_spec_y = cell_h;
  int area = s_d->height_px - 2 * cell_h;
  s_spec_h = area / 5;
  s_wf_y = s_spec_y + s_spec_h;
  s_wf_h = area - s_spec_h;

  uint32_t *iq = malloc(SNAP * sizeof(uint32_t));
  uint8_t *wf = malloc((size_t) s_wf_h * s_w * 3);
  uint8_t *sp = malloc((size_t) s_spec_h * s_w * 3);
  s_idx = malloc(s_w);
  if (!iq || !wf || !sp || !s_idx) {
    free(iq), free(wf), free(sp), free(s_idx);
    out("ESPSDR_SPECTROGRAM: out of memory\r\n");
    return 1;
  }
  memset(wf, 0, (size_t) s_wf_h * s_w * 3);
  for (int k = 0; k < NFFT; k++) {
    s_win[k] = 0.5f * (1.0f - cosf(2.0f * (float) M_PI * k / (NFFT - 1)));
  }
  for (int v = 0; v < 256; v++) {
    pal888(v, s_pal[v]);
  }

  out("\x1b[0m\x1b[2J\x1b[?25l\x1b[1;1H\x1b[97mSDR: taking the radio...");
  macjr_display_flush(tty);
  esp_err_t err = espsdr_open();
  if (err != ESP_OK) {
    char msg[64];
    snprintf(msg, sizeof(msg), "\x1b[2;1H\x1b[91mespsdr_open: %s\r\n", esp_err_to_name(err));
    out(msg);
    macjr_display_flush(tty);
    sys_delay(3000);
    free(iq), free(wf), free(sp), free(s_idx);
    return 1;
  }

  int step = 1; /* 5 MHz */
  bool hint = true;
  bool was_open = false;
  const char *msg = NULL;
  unsigned long hint_until = sys_millis() + HINT_MS;
  redraw(hint, s_steps[step], NULL);

  int fd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  for (;;) {
    /* The monitor on screen owns the screen and the keys, but the radio
     * goes on: the waterfall keeps scrolling in memory, only unpainted. */
    bool open_now = monitor_is_open();
    if (!open_now && was_open) { /* it covered everything: the text rows back */
      redraw(hint, s_steps[step], msg);
    }
    was_open = open_now;
    if (!open_now && hint && (long) (sys_millis() - hint_until) >= 0) {
      hint = false;
      draw_scale(false, s_steps[step]);
    }

    uint8_t key;
    /* read even under the monitor, so its keys (scrolling) don't pile up
     * here and turn into tuning afterwards */
    if (fd >= 0 && read(fd, &key, 1) == 1 && !open_now && !KBD_IS_CHORD(key)) {
      if (key == KEY_ESC) {
        break;
      }
      espsdr_rx_info_t info;
      espsdr_rx_info(&info);
      err = ESP_OK;
      bool retuned = true;
      switch (key) {
      case KEY_TUNE_UP:
      case KEY_TUNE_DOWN: {
        int64_t hz = (int64_t) info.lo_hz + (key == KEY_TUNE_UP ? 1 : -1) * (int64_t) s_steps[step];
        if (hz < ESPSDR_RX_MIN_HZ) {
          hz = ESPSDR_RX_MIN_HZ;
        } else if (hz > ESPSDR_RX_MAX_HZ) {
          hz = ESPSDR_RX_MAX_HZ;
        }
        err = espsdr_rx_tune((uint32_t) hz);
        break;
      }
      case KEY_GAIN_UP:
      case KEY_GAIN_DOWN: {
        int g = (int) info.gain + (key == KEY_GAIN_UP ? GAIN_STEP : -GAIN_STEP);
        err = espsdr_rx_gain(g < 0 ? 0 : g > 127 ? 127 : (unsigned) g);
        break;
      }
      case KEY_RATE:
        err = espsdr_rx_rate(info.rate == ESPSDR_RX_80M ? ESPSDR_RX_16M : ESPSDR_RX_80M);
        break;
      case KEY_STEP:
        step = (step + 1) % NSTEPS;
        hint = true;
        hint_until = sys_millis() + HINT_MS;
        retuned = false;
        break;
      default: /* any other key: the keys again */
        hint = true;
        hint_until = sys_millis() + HINT_MS;
        retuned = false;
        break;
      }
      msg = err == ESP_OK ? NULL : "Radio refused that setting";
      if (retuned) {
        s_floor_set = false; /* a new band: find its floor again */
      }
      draw_status(msg);
      draw_scale(hint, s_steps[step]);
    }

    if (espsdr_rx_capture(iq, SNAP) < 0) {
      sys_delay(POLL_MS);
      continue;
    }
    analyze(iq);

    /* waterfall: down one row, the new one on top */
    memmove(wf + (size_t) s_w * 3, wf, (size_t) (s_wf_h - 1) * s_w * 3);
    for (int x = 0; x < s_w; x++) {
      memcpy(wf + (size_t) x * 3, s_pal[s_idx[x]], 3);
    }
    /* spectrum: a column per pixel, as high as the newest row says */
    memset(sp, 0, (size_t) s_spec_h * s_w * 3);
    for (int x = 0; x < s_w; x++) {
      int h = s_idx[x] * s_spec_h / 256;
      for (int y = 0; y < h; y++) {
        memcpy(sp + ((size_t) (s_spec_h - 1 - y) * s_w + x) * 3, s_pal[s_idx[x]], 3);
      }
    }
    if (monitor_is_open()) {
      continue; /* opened while computing: don't paint over it */
    }
    s_d->blit_rgb888(s_d, 0, s_spec_y, s_w, s_spec_h, sp);
    s_d->blit_rgb888(s_d, 0, s_wf_y, s_w, s_wf_h, wf);
    if (s_d->end_frame) {
      s_d->end_frame(s_d);
    }
  }

  espsdr_close();
  if (fd >= 0) {
    close(fd);
  }
  free(iq);
  free(wf);
  free(sp);
  free(s_idx);
  out("\x1b[0m\x1b[2J\x1b[?25h");
  return 0;
}
