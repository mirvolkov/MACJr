/*
 * DB9_CONTROL.ELF -- the external DB9 serial port (components/hal/uart).
 *
 *   ═════════════[DB9 port]══════════════
 *
 *   Pin      Lvl State                Inv
 *   > 3 TXD   H  idle
 *     2 RXD   L  space                INV
 *     7 RTS   L  POWER ON
 *     8 CTS   H  inactive
 *     5 GND      ground
 *
 *   UART1  9600 8N1
 *
 *   П>x x>П pin  В↑ invert  С/П power
 *   Cx exit
 *
 * Left is the DB9 pin, right its state: the level on the pin
 * (read back every POLL_MS, so RXD and CTS follow the line), what that
 * level means to the UART, and for TXD and RXD whether
 * uart_set_line_inverse() inverts them. В↑ toggles the inversion of the
 * selected data line; RTS and CTS are never inverted.
 *
 * RTS is a switched power output (through a transistor driver on the
 * board): С/П asserts or releases it. Asserted RTS is a low pad, as
 * RS-232's convention has it, so the driver switches on a low input (a
 * PNP or P-MOSFET high side). The pad level is shown, so it's clear what
 * the driver sees. CTS is an input: active is a low pad. Without flow control CTS only shows; a script
 * may turn it on (machine.UART(1, flow=...)), and the screen says so until
 * the script ends and the port is given back.
 *
 * The port is the firmware's and stays as it is after the program ends
 * (the power stays on). What is set here is also saved (uart_db9_save())
 * and comes back at the next boot: SAVE_MS after the last key and on
 * exit, since a write to the SD card takes a few hundred ms and would
 * hold up every switch. A Python script (machine.UART(1))
 * changes the same port; the screen shows what it did.
 *
 * Every change goes to /dev/log with the tag "db9".
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "keyboard.h"
#include "logdev.h"
#include "macjr.h"
#include "monitor.h"
#include "uart_db9.h"

#define DB9        UART_DB9_NUM
#define KEY_UP     KEY_MK_P_TO_X /* П→x */
#define KEY_DOWN   KEY_MK_X_TO_P /* x→П */
#define KEY_INV    KEY_MK_ENTER  /* В↑ */
#define KEY_POWER  KEY_MK_SP     /* С/П */
#define KEY_BACK   KEY_ESC       /* Cx */
#define POLL_MS    100           /* how often the pads are read */
#define SAVE_MS    2000          /* settings saved this long after the last change */

#define ROW_TITLE  3
#define ROW_PIN    4 /* the first pin; the others below */
#define ROW_FORMAT (ROW_PIN + N_PINS + 1)
#define ROW_MSG    (macjr_tty_rows(s_tty) - 2)
#define ROW_HINT   (macjr_tty_rows(s_tty) - 1) /* the two bottom rows */
#define COL_LEVEL  11
#define COL_STATE  14
#define COL_INV    (macjr_tty_cols(s_tty) - 3) /* "INV", right-aligned */

#define SIG_GND    UART_SIGNALS /* the row after the signals */

typedef struct {
  int db9; /* the connector's pin number */
  const char *name;
} pin_t;

static const pin_t s_pins[] = {
    [UART_SIG_TXD] = {3, "TXD"}, [UART_SIG_RXD] = {2, "RXD"}, [UART_SIG_RTS] = {7, "RTS"},
    [UART_SIG_CTS] = {8, "CTS"}, [SIG_GND] = {5, "GND"},
};
#define N_PINS ((int)(sizeof(s_pins) / sizeof(s_pins[0])))
#define N_SEL  UART_SIGNALS /* the rows that can be selected: GND can't */

static const char *TAG = "db9";

static macjr_tty_t *s_tty;
static bool s_ok; /* the port is up */
/* as last drawn, to redraw what changed */
static int s_level[UART_SIGNALS];
static unsigned s_inv;
static bool s_rts;
static uart_port_format_t s_fmt;
static unsigned s_flow;
static bool s_moved; /* a script moved UART1 off the DB9 pins */
static int s_sel;
static const char *s_msg;
static bool s_dirty;        /* changed since the last save */
static unsigned s_changed;  /* sys_millis() of the last change */

static void out(const char *s) {
  macjr_tty_write(s_tty, s, strlen(s));
}

/* Move to row r, column c (1-based), print the formatted text. */
static void at(int r, int c, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void at(int r, int c, const char *fmt, ...) {
  char buf[96];
  int n = snprintf(buf, sizeof(buf), "\x1b[%d;%dH", r, c);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  out(buf);
}

static bool inverted(int sig) {
  return s_inv & UART_INV(sig);
}

/* ---- drawing ---- */

/* What signal sig's pad level means to the UART, with its colour. */
static const char *state_of(int sig, int level) {
  int logic = level ^ (inverted(sig) ? 1 : 0); /* the level the UART sees */
  switch (sig) {
  case UART_SIG_TXD:
    return logic ? "\x1b[37midle" : "\x1b[93mbreak";
  case UART_SIG_RXD:
    return logic ? "\x1b[37midle" : "\x1b[93mspace";
  case UART_SIG_RTS:
    if (s_flow & UART_FLOW_RTS) {
      return logic ? "\x1b[37mflow: wait" : "\x1b[37mflow: send";
    }
    return s_rts ? "\x1b[92mPOWER ON" : "\x1b[90moff";
  case UART_SIG_CTS:
    return logic ? "\x1b[90minactive" : "\x1b[92mactive";
  default:
    return "";
  }
}

static void draw_pin(int i) {
  const pin_t *p = &s_pins[i];
  int r = ROW_PIN + i;
  bool sel = i == s_sel;
  at(r, 1, "\x1b[0m\x1b[K%s%s%d %s", sel ? "\x1b[93m> " : "  ", sel ? "\x1b[93m" : "\x1b[96m", p->db9, p->name);
  if (i == SIG_GND) {
    at(r, COL_STATE, "\x1b[90mground");
    return;
  }
  if (!s_ok) {
    return;
  }
  int level = s_level[i];
  at(r, COL_LEVEL, "%s", level ? "\x1b[97mH" : "\x1b[34mL");
  at(r, COL_STATE, "%s", state_of(i, level));
  if (inverted(i)) {
    at(r, COL_INV, "\x1b[95mINV");
  }
}

static bool moved(void) {
  uart_port_pins_t p;
  uart_port_get_pins(DB9, &p);
  return p.tx != UART_DB9_GPIO_TXD || p.rx != UART_DB9_GPIO_RXD || p.rts != UART_DB9_GPIO_RTS ||
         p.cts != UART_DB9_GPIO_CTS;
}

static void draw_format(void) {
  if (!s_ok) {
    return;
  }
  at(ROW_FORMAT, 1, "\x1b[0m\x1b[K\x1b[90mUART%d  \x1b[37m%lu %u%c%u", UART_DB9_NUM, (unsigned long)s_fmt.baud,
     s_fmt.data_bits, s_fmt.parity, s_fmt.stop_bits);
  if (s_flow) {
    out(s_flow == UART_FLOW_ALL ? "  RTS/CTS flow" : s_flow & UART_FLOW_RTS ? "  RTS flow" : "  CTS flow");
  }
  at(ROW_FORMAT + 1, 1, "\x1b[0m\x1b[K\x1b[93m%s", s_moved ? "UART1 moved off the DB9 pins" : "");
}

static void draw_all(void) {
  out("\x1b[?25l\x1b[0m\x1b[2J");
  macjr_tty_header(s_tty, "DB9 port");
  at(ROW_TITLE, 1, "\x1b[90mPin");
  at(ROW_TITLE, COL_LEVEL - 1, "Lvl State");
  at(ROW_TITLE, COL_INV, "Inv");
  for (int i = 0; i < N_PINS; i++) {
    draw_pin(i);
  }
  draw_format();
  const char *msg = s_ok ? s_msg : "The DB9 port is not up";
  at(ROW_MSG, 1, "\x1b[91m%s", msg ? msg : "");
  at(ROW_HINT, 1, "\x1b[90m \x8F>x x>\x8F pin  \x82^ invert  \x91/\x8F power"); /* П В↑ С/П */
  at(ROW_HINT + 1, 1, "\x1b[90m Cx exit");
  out("\x1b[0m");
  macjr_display_flush(s_tty);
}

/* Read the pads and the port's settings (a script may change them too);
 * redraw what changed. */
static void poll_port(void) {
  if (!s_ok) {
    return;
  }
  bool all = uart_port_inverse(DB9) != s_inv || uart_port_rts(DB9) != s_rts || uart_port_flow(DB9) != s_flow;
  s_inv = uart_port_inverse(DB9);
  s_rts = uart_port_rts(DB9);
  if (uart_port_flow(DB9) != s_flow || moved() != s_moved) {
    s_flow = uart_port_flow(DB9);
    s_moved = moved();
    draw_format();
  }
  bool changed = false;
  for (int i = 0; i < N_SEL; i++) {
    int level = uart_port_level(DB9, i);
    if (all || level != s_level[i]) {
      s_level[i] = level;
      draw_pin(i);
      changed = true;
    }
  }
  uart_port_format_t fmt;
  uart_port_get_format(DB9, &fmt);
  if (memcmp(&fmt, &s_fmt, sizeof(fmt)) != 0) {
    s_fmt = fmt;
    draw_format();
    changed = true;
  }
  if (changed) {
    out("\x1b[0m");
    macjr_display_flush(s_tty);
  }
}

/* ---- keys ---- */

static bool invertible(int sig) {
  return UART_INV_ALL & UART_INV(sig);
}

static void toggle_inverse(void) {
  if (!invertible(s_sel)) {
    s_msg = "Only TXD and RXD invert";
    return;
  }
  unsigned inv = s_inv ^ UART_INV(s_sel);
  if (uart_port_set_inverse(DB9, inv) != ESP_OK) {
    s_msg = "Inverting failed";
    log_write(LOG_ERROR, TAG, "%s: inverting failed", s_pins[s_sel].name);
    return;
  }
  s_inv = inv;
  log_write(LOG_INFO, TAG, "%s %s", s_pins[s_sel].name, inverted(s_sel) ? "inverted" : "normal");
  s_dirty = true;
  s_changed = sys_millis();
}

static void toggle_power(void) {
  if (uart_port_set_rts(DB9, !s_rts) != ESP_OK) {
    s_msg = s_flow & UART_FLOW_RTS ? "RTS is under flow control" : "Switching RTS failed";
    log_write(LOG_ERROR, TAG, "switching the power %s failed", s_rts ? "off" : "on");
    return;
  }
  s_rts = !s_rts;
  log_write(LOG_INFO, TAG, "power %s", s_rts ? "on" : "off");
  s_dirty = true;
  s_changed = sys_millis();
}

/* Handle a key; false when the program should end. */
static bool on_key(uint8_t code) {
  s_msg = NULL;
  if (code == KEY_UP) {
    s_sel = (s_sel + N_SEL - 1) % N_SEL;
  } else if (code == KEY_DOWN) {
    s_sel = (s_sel + 1) % N_SEL;
  } else if (code == KEY_INV && s_ok) {
    toggle_inverse();
  } else if (code == KEY_POWER && s_ok) {
    toggle_power();
  } else if (code == KEY_BACK) {
    return false;
  }
  return true;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void)argc;
  (void)argv;
  s_tty = tty;
  s_sel = 0;
  s_msg = NULL;
  s_dirty = false;
  s_ok = uart_db9_init() == ESP_OK; /* up since boot: only says so */
  if (s_ok) {
    s_inv = uart_port_inverse(DB9);
    s_rts = uart_port_rts(DB9);
    uart_port_get_format(DB9, &s_fmt);
    s_flow = uart_port_flow(DB9);
    s_moved = moved();
    for (int i = 0; i < N_SEL; i++) {
      s_level[i] = uart_port_level(DB9, i);
    }
  } else {
    log_write(LOG_ERROR, TAG, "the DB9 port is not up");
  }
  draw_all();

  int fd = open(KBD_DEV_PATH, O_RDONLY);
  bool monitor_was_open = false;
  for (;;) {
    int key = -1;
    if (fd >= 0) {
      fd_set keys;
      FD_ZERO(&keys);
      FD_SET(fd, &keys);
      struct timeval timeout = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
      uint8_t k;
      if (select(fd + 1, &keys, NULL, NULL, &timeout) > 0 && read(fd, &k, 1) == 1) {
        key = k;
      }
    } else {
      sys_delay(POLL_MS);
    }
    if (monitor_is_open()) {
      monitor_was_open = true;
      continue; /* the keys are the monitor's */
    }
    if (monitor_was_open) {
      monitor_was_open = false;
      draw_all();
    }
    if (key >= 0 && !KBD_IS_CHORD(key)) {
      if (!on_key((uint8_t)key)) {
        break;
      }
      draw_all();
    }
    poll_port();
    if (s_dirty && sys_millis() - s_changed >= SAVE_MS) {
      uart_db9_save();
      s_dirty = false;
    }
  }
  if (s_dirty) {
    uart_db9_save();
  }
  if (fd >= 0) {
    close(fd);
  }
  return 0;
}
