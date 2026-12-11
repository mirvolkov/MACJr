/*
 * ESPSDR_TX_CW.ELF -- CW (Morse carrier) transmitter on the ESP32-S3 Wi-Fi
 * radio (components/hal/espsdr, raw I/Q playback), at a frequency typed in
 * as digits.
 *
 *   ═════════════[CW transmitter]═══════════════  (macjr_tty_header)
 *
 *   TX        ON / OFF / KEY DOWN / ARMED
 *
 *   Freq      2437.125000 MHz         (typing: the digits so far)
 *   Actual    2437.125000 MHz  +0.012 Hz
 *   Plan      ch 5 +12.125000  N 15360    (or LO 2205.000000 +5.000)
 *   Mode      continuous / key A^ / beacon CQ
 *   Speed     12 WPM
 *   Power     backoff 15.0 dB
 *
 *   (status / error line)
 *
 *    0-9 . freq  В↑ set  ←ШГ del  /-/ side
 *    ↔ mode   +/- wpm   П→x x→П power
 *    С/П transmit  А↑ key  Cx exit
 *
 * How the frequency is made. The playback engine only centres on a Wi-Fi
 * channel (2412 + 5*(ch-1) MHz), so the carrier is a complex baseband tone
 * looped in the DAC at 40 Msps: k whole cycles in N = 256*m samples
 * (m 1..63), an offset of k * 40 MHz / N from the channel centre, phase
 * continuous across the loop wrap. Every channel, m and k with the offset
 * 1..15 MHz away from the centre is tried, the closest wins: typically
 * within ~35 Hz, at worst ~1.2 kHz, shown
 * on the Actual line, for 2397..2487 MHz.
 *
 * Out of that, 1843..2805 MHz: the centre is the RF PLL itself, tuned by
 * software (espsdr_tx_start_hz: the PA is prepared on the nearest channel,
 * then the PLL moves, ~15 ms) to an LO on its ~458 Hz grid (~381 Hz below
 * 2.21 GHz) about 5 MHz below the frequency, and the tone fills the rest
 * to within ~1 Hz. The Plan line then shows the LO in yellow.
 * Experimental: far from 2.4 GHz the radio's filters and PA give less power
 * and nothing guarantees a clean carrier; nominal frequencies all carry the
 * crystal's error (10-20 ppm: 25-50 kHz at 2.4 GHz).
 *
 * What also goes out: the LO
 * leakage at the channel centre (while armed, keyed or not) and the IQ
 * image at centre - offset, both lower; /-/ mirrors the tone (if your
 * receiver finds it on the image side, the radio's I/Q sign is the other
 * way round).
 *
 * Modes (↔): continuous -- С/П carrier on/off; key -- С/П arms the
 * transmitter, the carrier is on while А↑ is held; beacon -- С/П starts
 * or stops "CQ CQ CQ" in Morse at the WPM speed, repeated after a pause.
 * Keying only pauses and resumes the playback (espsdr_tx_key), so it is
 * clean and immediate; the PA preparation (a short burst at the channel
 * centre) happens once, at the start.
 *
 * TRANSMITS RF. Use a dummy load or a shielded setup, or an amateur licence
 * for the band. Cx stops the carrier and exits; a forced kill (F+Cx) leaves
 * it transmitting until the board is reset.
 */
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "espsdr.h"
#include "keyboard.h"
#include "macjr.h"
#include "monitor.h"

#define RATE_HZ   40000000u
#define BIN_HZ    156250u    /* RATE_HZ / 256: the tone grid for m = 1 */
#define M_MAX     (ESPSDR_TX_MAX_SAMPLES / ESPSDR_TX_ALIGN) /* 63 */
#define OFF_MIN   1000000    /* Hz from the channel centre (LO leakage) */
#define OFF_MAX   15000000   /* Hz: inside the 40 Msps band, off its edges */
#define PLL_SCAN  150        /* LO grid points tried each side */
#define AMPL      400        /* of 511: the tone's I/Q amplitude */

#define WPM_MIN   5
#define WPM_MAX   40
#define BEACON_GAP_MS 3000   /* off between beacon repeats */
#define BEACON_TEXT "CQ CQ CQ"

#define ROW_TX    3
#define ROW_FREQ  5
#define ROW_REAL  6
#define ROW_PLAN  7
#define ROW_MODE  8
#define ROW_SPEED 9
#define ROW_POWER 10
#define ROW_MSG   12
#define ROW_STEP  13 /* last espsdr bring-up step (debug trace) */
#define ROW_HINT  (macjr_tty_rows(s_tty) - 2) /* the three bottom rows */

#define KEY_SET       KEY_MK_ENTER    /* В↑  apply the typed frequency */
#define KEY_DEL       KEY_MK_STEP_BCK /* ←ШГ erase a typed digit */
#define KEY_SIDE      KEY_MK_NEG      /* /-/ mirror the tone */
#define KEY_MODE      KEY_MK_SWAP     /* ↔   */
#define KEY_WPM_UP    KEY_MK_PLUS     /* +   */
#define KEY_WPM_DOWN  KEY_MK_MINUS    /* −   */
#define KEY_PWR_UP    KEY_MK_P_TO_X   /* П→x more backoff = less power */
#define KEY_PWR_DOWN  KEY_MK_X_TO_P   /* x→П */
#define KEY_TX        KEY_MK_SP       /* С/П */
#define KEY_PADDLE    KEY_MK_A_UP     /* А↑  held = carrier in key mode */
#define KEY_BACK      KEY_ESC         /* Cx  */

enum { MODE_CONT, MODE_KEY, MODE_BEACON, MODE_COUNT };
static const char *const s_mode_name[MODE_COUNT] = {
  "continuous", "key \x80^ held", "beacon " BEACON_TEXT,
};

typedef struct {
  bool pll;        /* off the channel grid: the PLL tuned (espsdr_tx_start_hz) */
  unsigned chan;   /* 1..13, channel plan */
  uint32_t lo_hz;  /* the centre: channel or PLL LO */
  unsigned m;      /* N = 256 * m samples */
  int k;           /* tone cycles per loop, sign = side of the centre */
  double err_hz;   /* actual - wanted */
} plan_t;

static macjr_tty_t *s_tty;
static uint32_t *s_buf;            /* the tone waveform, in heap */

static uint64_t s_want = 2437125000ull; /* Hz */
static plan_t s_plan;
static int s_side = 1;             /* +1, or -1 mirrored */
static int s_mode = MODE_CONT;
static unsigned s_wpm = 12;
static unsigned s_backoff = 60;    /* quarter-dB (60 = 15.0 dB) */
static bool s_on;                  /* playback started (PA up) */
static bool s_keyed;               /* carrier actually out */
static const char *s_msg;

static char s_edit[16];            /* the frequency being typed, MHz */
static bool s_editing;

/* ---- the beacon: Morse as on/off durations in dot units ---- */

static const char *const s_morse_az[26] = {
  ".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..", ".---",
  "-.-", ".-..", "--", "-.", "---", ".--.", "--.-", ".-.", "...", "-",
  "..-", "...-", ".--", "-..-", "-.--", "--..",
};
static const char *const s_morse_09[10] = {
  "-----", ".----", "..---", "...--", "....-", ".....", "-....", "--...",
  "---..", "----.",
};

#define SCHED_MAX 160
static int8_t s_sched[SCHED_MAX];  /* > 0: on for n units, < 0: off */
static int s_nsched, s_pos;
static unsigned s_until;           /* sys_millis() the current entry ends */

static void sched_add(int units) {
  if (s_nsched && (s_sched[s_nsched - 1] < 0) == (units < 0)) {
    s_sched[s_nsched - 1] += units; /* merge gaps (letter, word) */
  } else if (s_nsched < SCHED_MAX) {
    s_sched[s_nsched++] = (int8_t)units;
  }
}

static void sched_build(const char *text) {
  s_nsched = 0;
  for (const char *p = text; *p; p++) {
    const char *code = NULL;
    if (*p >= 'A' && *p <= 'Z') {
      code = s_morse_az[*p - 'A'];
    } else if (*p >= '0' && *p <= '9') {
      code = s_morse_09[*p - '0'];
    } else if (*p == '/') {
      code = "-..-.";
    }
    if (!code) { /* a space: a word gap is 7, the letter gap gave 3 */
      sched_add(-4);
      continue;
    }
    for (const char *e = code; *e; e++) {
      sched_add(*e == '-' ? 3 : 1);
      sched_add(e[1] ? -1 : -3);
    }
  }
}

static unsigned unit_ms(void) { return 1200u / s_wpm; } /* PARIS timing */

/* ---- screen ---- */

static void out(const char *s) { macjr_tty_write(s_tty, s, strlen(s)); }

static void line(int r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void line(int r, const char *fmt, ...) {
  char buf[112];
  int n = snprintf(buf, sizeof(buf), "\x1b[%d;1H", r);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  out(buf);
  out("\x1b[K");
}

static unsigned center_mhz(unsigned chan) { return 2412u + 5u * (chan - 1u); }

/* Hz as "MMMM.uuuuuu" (integer math: no float printf needed). */
static void fmt_mhz(char *buf, size_t size, uint64_t hz) {
  snprintf(buf, size, "%lu.%06lu", (unsigned long)(hz / 1000000u), (unsigned long)(hz % 1000000u));
}

static double offset_hz(const plan_t *p) { return (double)p->k * BIN_HZ / p->m; }

static void draw_tx(void) {
  const char *st;
  if (!s_on) {
    st = "\x1b[91mOFF     ";
  } else if (s_keyed) {
    st = s_mode == MODE_CONT ? "\x1b[92mON      " : "\x1b[92mKEY DOWN";
  } else {
    st = "\x1b[93mARMED   ";
  }
  line(ROW_TX, "\x1b[96mTX        %s", st);
  macjr_display_flush(s_tty);
}

static void draw(void) {
  char a[24], b[24];
  draw_tx();
  if (s_editing) {
    line(ROW_FREQ, "\x1b[96mFreq      \x1b[93m%s_\x1b[90m MHz", s_edit);
  } else {
    fmt_mhz(a, sizeof(a), s_want);
    line(ROW_FREQ, "\x1b[96mFreq      \x1b[97m%s MHz", a);
  }
  double off = offset_hz(&s_plan);
  double real = (double)s_plan.lo_hz + off;
  long ehz_m = (long)round(s_plan.err_hz * 1000.0); /* milli-Hz */
  fmt_mhz(a, sizeof(a), (uint64_t)round(real));
  line(ROW_REAL, "\x1b[96mActual    \x1b[97m%s MHz  \x1b[90m%c%ld.%03ld Hz", a,
       ehz_m < 0 ? '-' : '+', labs(ehz_m) / 1000, labs(ehz_m) % 1000);
  long off_hz = (long)round(off);
  snprintf(b, sizeof(b), "%c%ld.%06ld", off_hz < 0 ? '-' : '+', labs(off_hz) / 1000000, labs(off_hz) % 1000000);
  if (s_plan.pll) {
    fmt_mhz(a, sizeof(a), s_plan.lo_hz);
    line(ROW_PLAN, "\x1b[96mPlan      \x1b[93mLO %s %s", a, b);
  } else {
    line(ROW_PLAN, "\x1b[96mPlan      \x1b[37mch %u %s  N %u", s_plan.chan, b, s_plan.m * ESPSDR_TX_ALIGN);
  }
  line(ROW_MODE, "\x1b[96mMode      \x1b[97m%s%s", s_mode_name[s_mode], s_side < 0 ? "  \x1b[90m(mirrored)" : "");
  line(ROW_SPEED, "\x1b[96mSpeed     \x1b[97m%u WPM", s_wpm);
  line(ROW_POWER, "\x1b[96mPower     \x1b[97mbackoff %u.%u dB", s_backoff / 4, (s_backoff % 4) * 25 / 10);
  line(ROW_MSG, "\x1b[91m%s", s_msg ? s_msg : "");
  /* CP866: В↑ ←ШГ П→x x→П С/П А↑ (no arrows in the font) */
  line(ROW_HINT, "\x1b[90m 0-9 . freq  \x82^ set  <\x98\x83 del  /-/ side");
  line(ROW_HINT + 1, "\x1b[90m <-> mode   +/- wpm   \x8Fx/x\x8F power");
  line(ROW_HINT + 2, "\x1b[90m \x91/\x8F transmit  \x80^ key  Cx exit");
  out("\x1b[0m");
  macjr_display_flush(s_tty);
}

/* espsdr trace hook: show each bring-up step before it runs, so a hang
 * leaves the step it stopped in on the screen. */
static void on_step(const char *step) {
  line(ROW_STEP, "\x1b[90mstep: %s", step);
  macjr_display_flush(s_tty);
}

/* ---- the frequency plan and the waveform ---- */

/* The closest tone m/k from `lo` (Hz) to `hz`, if it beats `best`. */
static void try_center(uint64_t hz, uint32_t lo, unsigned chan, plan_t *best, bool *found) {
  double off = (double)hz - (double)lo;
  if (fabs(off) < OFF_MIN || fabs(off) > OFF_MAX) {
    return;
  }
  for (unsigned m = 1; m <= M_MAX; m++) {
    int k = (int)round(off * m / BIN_HZ);
    double err = (double)k * BIN_HZ / m - off;
    /* the closest; on a tie the offset nearest 5 MHz, mid-band */
    double score = fabs(err), cur = *found ? fabs(best->err_hz) : 0;
    if (!*found || score < cur - 1e-6 ||
        (score < cur + 1e-6 && fabs(fabs(off) - 5e6) < fabs(fabs(offset_hz(best)) - 5e6))) {
      best->pll = chan == 0;
      best->chan = chan;
      best->lo_hz = lo;
      best->m = m;
      best->k = k;
      best->err_hz = err;
      *found = true;
    }
  }
}

/* The plan for `hz`: from a channel centre if one is in reach (the proven
 * path), else from a PLL LO ~5 MHz below it (at the top edge, the highest
 * LO) -- a few hundred grid points around it are tried, which with the
 * tone gives an error within ~1 Hz. False out of range. */
static bool plan_for(uint64_t hz, plan_t *best) {
  bool found = false;
  for (unsigned ch = 1; ch <= 13; ch++) {
    try_center(hz, center_mhz(ch) * 1000000u, ch, best, &found);
  }
  if (found || hz < ESPSDR_RX_MIN_HZ || hz > (uint64_t)ESPSDR_RX_MAX_HZ + OFF_MAX) {
    return found;
  }
  int64_t base = (int64_t)hz - 5000000;
  base = base < ESPSDR_RX_MIN_HZ ? ESPSDR_RX_MIN_HZ : base > ESPSDR_RX_MAX_HZ ? ESPSDR_RX_MAX_HZ : base;
  uint32_t last = 0;
  for (int j = -PLL_SCAN; j <= PLL_SCAN; j++) {
    int64_t want = base + (int64_t)j * 400; /* under the grid step: none skipped */
    uint32_t lo = want > 0 && want <= UINT32_MAX ? espsdr_tx_lo_grid((uint32_t)want) : 0;
    if (lo && lo != last) {
      try_center(hz, lo, 0, best, &found);
      last = lo;
    }
  }
  return found;
}

/* The loop: k whole cycles of e^(j*2*pi*n*k/N), so the wrap is seamless. */
static void build_wave(const plan_t *p) {
  unsigned n_samples = p->m * ESPSDR_TX_ALIGN;
  long k = (long)p->k * s_side;
  if (k < 0) {
    k += n_samples; /* same tone, index kept non-negative */
  }
  for (unsigned n = 0; n < n_samples; n++) {
    /* the phase from the exact integer index, no drift */
    float ph = 2.0f * (float)M_PI * (float)(((unsigned long long)n * (unsigned long)k) % n_samples) / (float)n_samples;
    s_buf[n] = espsdr_pack((int)roundf(AMPL * cosf(ph)), (int)roundf(AMPL * sinf(ph)));
  }
}

/* ---- transmitter control ---- */

static void tx_off(void) {
  espsdr_tx_stop();
  s_on = false;
  s_keyed = false;
}

/* Load the tone and start playback; the carrier keyed or paused. */
static bool tx_on(bool keyed) {
  espsdr_tx_stop();
  build_wave(&s_plan);
  esp_err_t err = espsdr_tx_load(s_buf, s_plan.m * ESPSDR_TX_ALIGN);
  if (err == ESP_OK) {
    err = s_plan.pll ? espsdr_tx_start_hz(s_plan.lo_hz, RATE_HZ, s_backoff)
                     : espsdr_tx_start(s_plan.chan, RATE_HZ, s_backoff);
  }
  if (err != ESP_OK) {
    s_on = s_keyed = false;
    s_msg = "transmit start failed";
    return false;
  }
  s_on = true;
  s_keyed = true;
  if (!keyed) {
    espsdr_tx_key(false);
    s_keyed = false;
  }
  s_msg = NULL;
  return true;
}

static void key(bool down) {
  if (s_on && down != s_keyed) {
    espsdr_tx_key(down);
    s_keyed = down;
    draw_tx();
  }
}

/* A setting changed: start again with it, keeping the carrier state. */
static void reapply(void) {
  if (s_on) {
    tx_on(s_keyed);
  }
}

static void beacon_start(void) {
  s_pos = 0;
  s_until = sys_millis() + (unsigned)s_sched[0] * unit_ms();
  key(true);
}

/* Advance the beacon schedule; called every millisecond or so. */
static void beacon_tick(void) {
  if ((int)(sys_millis() - s_until) < 0) {
    return;
  }
  unsigned now = s_until;
  if (++s_pos >= s_nsched) { /* the message is over: pause, again */
    s_pos = -1;
    key(false);
    s_until = now + BEACON_GAP_MS;
    return;
  }
  int u = s_sched[s_pos];
  key(u > 0);
  s_until = now + (unsigned)abs(u) * unit_ms();
}

static void toggle_tx(void) {
  if (s_on) {
    tx_off();
    s_msg = NULL;
    return;
  }
  switch (s_mode) {
  case MODE_CONT:
    tx_on(true);
    break;
  case MODE_KEY:
    tx_on(false);
    break;
  case MODE_BEACON:
    if (tx_on(false)) {
      beacon_start();
    }
    break;
  }
}

/* ---- frequency entry ---- */

static int digit_of(int k) {
  switch (k) {
  case KEY_MK_0: return '0';
  case KEY_MK_1: return '1';
  case KEY_MK_2: return '2';
  case KEY_MK_3: return '3';
  case KEY_MK_4: return '4';
  case KEY_MK_5: return '5';
  case KEY_MK_6: return '6';
  case KEY_MK_7: return '7';
  case KEY_MK_8: return '8';
  case KEY_MK_9: return '9';
  case KEY_MK_DOT: return '.';
  }
  if ((k >= '0' && k <= '9') || k == '.') {
    return k; /* a USB keyboard */
  }
  return 0;
}

static void edit_char(int c) {
  if (!s_editing) {
    s_editing = true;
    s_edit[0] = 0;
  }
  size_t n = strlen(s_edit);
  if (c == '.' && strchr(s_edit, '.')) {
    return;
  }
  const char *dot = strchr(s_edit, '.');
  if ((dot && strlen(dot + 1) >= 6) || (!dot && c != '.' && n >= 4) || n + 1 >= sizeof(s_edit)) {
    return; /* MHz: 4 digits, then up to 6 decimals (Hz) */
  }
  s_edit[n] = (char)c;
  s_edit[n + 1] = 0;
}

/* "2437.125" MHz -> Hz, exact (no float). */
static bool parse_mhz(const char *s, uint64_t *hz) {
  uint64_t mhz = 0, frac = 0;
  int nfrac = -1;
  for (; *s; s++) {
    if (*s == '.') {
      nfrac = 0;
    } else if (nfrac < 0) {
      mhz = mhz * 10 + (uint64_t)(*s - '0');
    } else if (nfrac < 6) {
      frac = frac * 10 + (uint64_t)(*s - '0');
      nfrac++;
    }
  }
  if (nfrac < 0) {
    nfrac = 0;
  }
  while (nfrac++ < 6) {
    frac *= 10;
  }
  *hz = mhz * 1000000u + frac;
  return mhz > 0;
}

static void edit_apply(void) {
  s_editing = false;
  uint64_t hz;
  plan_t p;
  if (!parse_mhz(s_edit, &hz)) {
    s_msg = "type the frequency in MHz";
    return;
  }
  if (!plan_for(hz, &p)) {
    s_msg = "out of range: 1843..2805 MHz";
    return;
  }
  s_want = hz;
  s_plan = p;
  s_msg = NULL;
  reapply();
}

/* ---- main ---- */

static int quit(int code, int fd) {
  tx_off();
  espsdr_close();
  espsdr_set_trace(NULL);
  free(s_buf);
  if (fd >= 0) {
    close(fd);
  }
  return code;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  s_tty = tty;
  out("\x1b[0m\x1b[2J\x1b[?25l");
  macjr_tty_header(s_tty, "CW transmitter");
  macjr_display_flush(s_tty);

  plan_for(s_want, &s_plan);
  sched_build(BEACON_TEXT);

  /* Open the radio before the 64 KB buffer so they don't fight over RAM. */
  espsdr_set_trace(on_step);
  esp_err_t err = espsdr_open();
  if (err != ESP_OK) {
    line(ROW_MSG, "\x1b[91mradio init failed: %s", esp_err_to_name(err));
    macjr_display_flush(s_tty);
    sys_delay(4000);
    return quit(1, -1);
  }
  s_buf = malloc((size_t)ESPSDR_TX_MAX_SAMPLES * sizeof(uint32_t));
  if (!s_buf) {
    line(ROW_MSG, "\x1b[91mout of memory");
    macjr_display_flush(s_tty);
    sys_delay(1500);
    return quit(1, -1);
  }

  draw();
  int fd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  bool was_open = false;
  for (;;) {
    /* The monitor on screen owns the screen and the keys; the beacon goes
     * on meanwhile, the hand key goes up. */
    bool open_now = monitor_is_open();
    if (!open_now && was_open) {
      draw();
    }
    was_open = open_now;

    if (s_on && s_mode == MODE_KEY) {
      key(!open_now && keyboard_key_down(KEY_PADDLE));
    } else if (s_on && s_mode == MODE_BEACON) {
      beacon_tick();
    }

    uint8_t k;
    /* read even under the monitor, so its keys don't pile up here */
    if (fd < 0 || read(fd, &k, 1) != 1 || open_now || KBD_IS_CHORD(k)) {
      sys_delay(1);
      continue;
    }
    int c = digit_of(k);
    if (c) {
      edit_char(c);
    } else if (s_editing && k == KEY_DEL) {
      size_t n = strlen(s_edit);
      if (n) {
        s_edit[n - 1] = 0;
      }
    } else if (s_editing && k == KEY_SET) {
      edit_apply();
    } else if (s_editing && k == KEY_BACK) {
      s_editing = false; /* drop the typing, keep the frequency */
    } else {
      switch (k) {
      case KEY_BACK:
        return quit(0, fd);
      case KEY_TX:
        toggle_tx();
        break;
      case KEY_MODE:
        tx_off();
        s_mode = (s_mode + 1) % MODE_COUNT;
        break;
      case KEY_SIDE:
        s_side = -s_side;
        reapply();
        break;
      case KEY_WPM_UP:
        if (s_wpm < WPM_MAX) { s_wpm++; }
        break;
      case KEY_WPM_DOWN:
        if (s_wpm > WPM_MIN) { s_wpm--; }
        break;
      case KEY_PWR_UP:
        if (s_backoff < 120) { s_backoff += 4; reapply(); }
        break;
      case KEY_PWR_DOWN:
        if (s_backoff >= 4) { s_backoff -= 4; reapply(); }
        break;
      default:
        continue; /* А↑ and the rest: nothing to redraw */
      }
    }
    draw();
  }
}
