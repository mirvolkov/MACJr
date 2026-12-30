/*
 * DB9_CONTROL.ELF -- a logger for the DB9 port's UART (UART1, TX 17, RX 18;
 * components/hal/uart): shows what comes in, sends lines typed.
 *
 *   ═══════════════[DB9 UART]═══════════════
 *    9600 8N1  normal
 *   ─RX────────────────────────────────1234─
 *   $GPRMC,102030.00,V,,,,,,,291226,,,N*7C
 *   ...
 *   ─TX──────────────────────────────────12─
 *   at+version
 *   > at_
 *    П>x x>П rate  С/П invert  В↑ send
 *    ШГ del  Cx back
 *
 * RX: received text, the newest at the bottom; CR, LF or both end a line,
 * a byte that isn't printable ASCII shows as a dot. TX: the last line sent
 * and the one being typed. В↑ sends it with CR LF after it (an empty one:
 * just CR LF). The numbers are bytes received and sent.
 *
 * П→x and x→П step the rate through s_rates; С/П steps the logic level
 * inversion: none, both data lines, RX only, TX only (Tab too, for a
 * keyboard without С/П). Data bits, parity and stop bits
 * are the port's (8N1 unless a script changed them).
 *
 * Rate and inversion are saved on exit (db9_rate, db9_inv in the config
 * store) and set again at the next start of this program; until a restart
 * of the board they also hold for /dev/uart and machine.UART(1).
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "db.h"
#include "keyboard.h"
#include "logdev.h"
#include "macjr.h"
#include "monitor.h"
#include "uart_port.h"

#define PORT       UART_PORT_DB9
#define KEY_FASTER KEY_MK_P_TO_X   /* П→x */
#define KEY_SLOWER KEY_MK_X_TO_P   /* x→П */
#define KEY_INV    KEY_MK_SP       /* С/П */
#define KEY_SEND   KEY_MK_ENTER    /* В↑ */
#define KEY_DEL    KEY_MK_STEP_BCK /* ←ШГ */
#define KEY_BACK   KEY_ESC         /* Cx */

#define DB_RATE    "db9_rate"
#define DB_INV     "db9_inv"

#define POLL_MS    10 /* the driver's 1 KB buffer fills in 40 ms at 256000 */
#define DRAW_MS    60 /* the screen redrawn at most this often */

#define ROW_STATUS 2
#define ROW_RX     3 /* the field's top bar, the text below it */
#define ROW_TX     (macjr_tty_rows(s_tty) - 4)
#define ROW_SENT   (ROW_TX + 1)
#define ROW_INPUT  (ROW_TX + 2)
#define ROW_HINT   (ROW_TX + 3) /* the two bottom rows */

#define RX_ROWS    64 /* received lines kept: more than any screen's field */
#define RX_COLS    160
#define TX_MAX     120

static const char *TAG = "db9";

/* 256000: the HLK-LD24xx radars' */
static const uint32_t s_rates[] = {1200,  2400,   4800,   9600,   19200,  38400,
                                   57600, 115200, 230400, 256000, 460800, 921600};
#define N_RATES ((int)(sizeof(s_rates) / sizeof(s_rates[0])))

static macjr_tty_t *s_tty;
static bool s_ok; /* the port is up */
static const char *s_msg;
static bool s_redraw;

static char s_rx[RX_ROWS][RX_COLS + 1]; /* a ring of lines */
static int s_last;                      /* the newest line */
static int s_col;                       /* its length */
static bool s_eol;                      /* it is complete: the next byte starts a new one */
static bool s_cr;                       /* the last byte was CR: an LF after it is part of it */
static unsigned s_rx_bytes, s_tx_bytes;

static char s_sent[TX_MAX + 1];
static char s_input[TX_MAX + 1];
static int s_len;

static void out(const char *s) {
  macjr_tty_write(s_tty, s, strlen(s));
}

/* Clear row r, print the formatted text at its start. */
static void row(int r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void row(int r, const char *fmt, ...) {
  char buf[RX_COLS + 64];
  int n = snprintf(buf, sizeof(buf), "\x1b[%d;1H\x1b[0m\x1b[K", r);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  out(buf);
}

/* ---- the received text ---- */

static int rx_width(void) {
  int cols = macjr_tty_cols(s_tty);
  return cols < RX_COLS ? cols : RX_COLS;
}

static void rx_new_line(void) {
  s_last = (s_last + 1) % RX_ROWS;
  s_rx[s_last][0] = '\0';
  s_col = 0;
}

static void rx_byte(uint8_t c) {
  bool lf_of_cr = c == '\n' && s_cr;
  s_cr = c == '\r';
  if (lf_of_cr) {
    return;
  }
  if (s_eol || (s_col >= rx_width() && c != '\r' && c != '\n')) {
    rx_new_line();
    s_eol = false;
  }
  if (c == '\r' || c == '\n') {
    s_eol = true;
    return;
  }
  s_rx[s_last][s_col++] = c >= 32 && c < 127 ? (char)c : '\xFA'; /* · */
  s_rx[s_last][s_col] = '\0';
}

/* Take what has come in. */
static void receive(void) {
  uint8_t buf[256];
  size_t n;
  for (int i = 0; i < 8 && (n = uart_port_read(PORT, buf, sizeof(buf))) > 0; i++) {
    for (size_t k = 0; k < n; k++) {
      rx_byte(buf[k]);
    }
    s_rx_bytes += n;
    s_redraw = true;
  }
}

/* ---- drawing ---- */

/* A field's top bar: ─RX──────1234─ */
static void draw_bar(int r, const char *name, unsigned count) {
  char num[12];
  int len = snprintf(num, sizeof(num), "%u", count);
  row(r, "\x1b[90m\xC4\x1b[96m%s\x1b[90m", name);
  for (int i = macjr_tty_cols(s_tty) - 2 - (int)strlen(name) - len; i > 0; i--) {
    out("\xC4");
  }
  out(num);
  out("\xC4");
}

static void draw(void) {
  int cols = macjr_tty_cols(s_tty);
  uart_port_format_t fmt;
  uart_port_get_format(PORT, &fmt);
  unsigned inv = uart_port_inverse(PORT);

  out("\x1b[?25l");
  macjr_tty_header(s_tty, "DB9 UART");
  if (s_msg) {
    row(ROW_STATUS, "\x1b[91m %s", s_msg);
  } else {
    row(ROW_STATUS, "\x1b[97m %lu %u%c%u  %s", (unsigned long)fmt.baud, fmt.data_bits, fmt.parity, fmt.stop_bits,
        inv == 0                        ? "\x1b[37mnormal"
        : inv == UART_INV_ALL           ? "\x1b[95minverted"
        : inv == UART_INV(UART_SIG_TXD) ? "\x1b[95mTX inverted"
                                        : "\x1b[95mRX inverted");
  }

  draw_bar(ROW_RX, "RX", s_rx_bytes);
  int rows = ROW_TX - ROW_RX - 1;
  for (int i = 0; i < rows; i++) { /* the newest at the bottom */
    int back = rows - 1 - i;
    const char *text = back < RX_ROWS ? s_rx[(s_last + RX_ROWS - back) % RX_ROWS] : "";
    row(ROW_RX + 1 + i, "\x1b[37m%.*s", cols, text);
  }

  draw_bar(ROW_TX, "TX", s_tx_bytes);
  row(ROW_SENT, "\x1b[90m%.*s", cols, s_sent);
  int room = cols - 4; /* "> ", the cursor and a free last column */
  int skip = s_len > room ? s_len - room : 0;
  row(ROW_INPUT, "\x1b[93m> \x1b[97m%s\x1b[93m_", s_input + skip);

  row(ROW_HINT, "\x1b[90m \x8F>x x>\x8F rate  \x91/\x8F invert  \x82^ send"); /* П С/П В↑ */
  row(ROW_HINT + 1, "\x1b[90m \x98\x83 del  Cx back\x1b[0m");                /* ШГ */
  macjr_display_flush(s_tty);
}

/* ---- settings ---- */

static void set_rate(uint32_t rate) {
  uart_port_format_t fmt;
  uart_port_get_format(PORT, &fmt);
  if (fmt.baud == rate) {
    return;
  }
  fmt.baud = rate;
  if (uart_port_set_format(PORT, &fmt) != ESP_OK) {
    s_msg = "Setting the rate failed";
    log_write(LOG_ERROR, TAG, "rate %lu failed", (unsigned long)rate);
    return;
  }
  log_write(LOG_INFO, TAG, "rate %lu", (unsigned long)rate);
}

/* The next rate up (dir 1) or down (-1) from the port's, which may be one
 * that isn't in the list. */
static void step_rate(int dir) {
  uart_port_format_t fmt;
  uart_port_get_format(PORT, &fmt);
  for (int i = dir > 0 ? 0 : N_RATES - 1; i >= 0 && i < N_RATES; i += dir) {
    if (dir > 0 ? s_rates[i] > fmt.baud : s_rates[i] < fmt.baud) {
      set_rate(s_rates[i]);
      return;
    }
  }
}

static void set_inverse(unsigned mask) {
  if (uart_port_inverse(PORT) == mask) {
    return;
  }
  if (uart_port_set_inverse(PORT, mask) != ESP_OK) {
    s_msg = "Inverting failed";
    log_write(LOG_ERROR, TAG, "inverting failed");
    return;
  }
  log_write(LOG_INFO, TAG, "TX %s, RX %s", mask & UART_INV(UART_SIG_TXD) ? "inverted" : "normal",
            mask & UART_INV(UART_SIG_RXD) ? "inverted" : "normal");
}

static bool load(const char *key, unsigned *v) {
  char buf[12];
  if (db_read(key, buf, sizeof(buf)) != ESP_OK) {
    return false;
  }
  char *end;
  *v = (unsigned)strtoul(buf, &end, 10);
  return end != buf && !*end;
}

/* A write goes to the card and waits for it: only when the value changed. */
static void save(const char *key, unsigned v) {
  unsigned was;
  if (load(key, &was) && was == v) {
    return;
  }
  char buf[12];
  snprintf(buf, sizeof(buf), "%u", v);
  esp_err_t err = db_update(key, buf);
  if (err == ESP_ERR_NOT_FOUND) {
    err = db_create(key, buf);
  }
  if (err != ESP_OK) {
    log_write(LOG_ERROR, TAG, "saving %s failed", key);
  }
}

static void load_settings(void) {
  unsigned v;
  if (load(DB_RATE, &v) && v > 0) {
    set_rate(v);
  }
  if (load(DB_INV, &v)) {
    set_inverse(v & UART_INV_ALL);
  }
}

static void save_settings(void) {
  uart_port_format_t fmt;
  uart_port_get_format(PORT, &fmt);
  save(DB_RATE, fmt.baud);
  save(DB_INV, uart_port_inverse(PORT));
}

/* ---- keys ---- */

/* The character key `code` types, 0 if none. */
static char char_of(uint8_t code) {
  static const struct {
    uint8_t code;
    char c;
  } keys[] = {
      {KEY_MK_0, '0'},   {KEY_MK_1, '1'},   {KEY_MK_2, '2'},    {KEY_MK_3, '3'},     {KEY_MK_4, '4'},   {KEY_MK_5, '5'},
      {KEY_MK_6, '6'},   {KEY_MK_7, '7'},   {KEY_MK_8, '8'},    {KEY_MK_9, '9'},     {KEY_MK_DOT, '.'}, {KEY_MK_NEG, '-'},
      {KEY_MK_PLUS, '+'}, {KEY_MK_MINUS, '-'}, {KEY_MK_MUL, '*'}, {KEY_MK_DIV, '/'},
  };
  if (code >= 32 && code < 127) {
    return (char)code; /* K + key, or a USB keyboard */
  }
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
    if (keys[i].code == code) {
      return keys[i].c;
    }
  }
  return 0;
}

static void send_bytes(const char *p, size_t len) {
  while (len > 0) {
    size_t n = uart_port_write(PORT, p, len);
    p += n;
    len -= n;
    s_tx_bytes += n;
    if (n == 0) { /* the FIFO is full */
      receive();
      sys_delay(1);
    }
  }
}

static void send_input(void) {
  send_bytes(s_input, (size_t)s_len);
  send_bytes("\r\n", 2);
  strcpy(s_sent, s_input);
  s_input[0] = '\0';
  s_len = 0;
}

/* Handle a key; false when the program should end. */
static bool on_key(uint8_t code) {
  if (code == KEY_BACK) {
    if (s_len == 0) {
      return false;
    }
    s_input[0] = '\0';
    s_len = 0;
    return true;
  }
  if (!s_ok) {
    return true;
  }
  s_msg = NULL;
  char c = char_of(code);
  if (c) {
    if (s_len < TX_MAX) {
      s_input[s_len++] = c;
      s_input[s_len] = '\0';
    }
  } else if (code == KEY_DEL || code == '\b' || code == 127) {
    if (s_len > 0) {
      s_input[--s_len] = '\0';
    }
  } else if (code == KEY_SEND) {
    send_input();
  } else if (code == KEY_FASTER) {
    step_rate(1);
  } else if (code == KEY_SLOWER) {
    step_rate(-1);
  } else if (code == KEY_INV || code == '\t') {
    set_inverse((uart_port_inverse(PORT) + 3) & UART_INV_ALL); /* 0, both, RX, TX */
  }
  return true;
}

/* A key, waiting for one up to POLL_MS; -1 if none came. */
static int wait_key(int fd) {
  if (fd < 0) {
    sys_delay(POLL_MS);
    return -1;
  }
  fd_set keys;
  FD_ZERO(&keys);
  FD_SET(fd, &keys);
  struct timeval timeout = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
  uint8_t k;
  if (select(fd + 1, &keys, NULL, NULL, &timeout) > 0 && read(fd, &k, 1) == 1) {
    return k;
  }
  return -1;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void)argc;
  (void)argv;
  s_tty = tty;
  /* Before the config store: opened after the first db_read() since boot,
   * the keyboard gave no keys (seen on the board, cause not found). */
  int fd = open(KBD_DEV_PATH, O_RDONLY);
  s_ok = uart_port_open(PORT) == ESP_OK; /* open since boot: only says so */
  if (s_ok) {
    load_settings();
  } else {
    s_msg = "The UART is not up";
    log_write(LOG_ERROR, TAG, "the UART is not up");
  }
  out("\x1b[0m\x1b[2J");
  draw();

  unsigned drawn = sys_millis();
  for (;;) {
    int key = wait_key(fd);
    receive();
    if (key >= 0 && !KBD_IS_CHORD(key) && !monitor_is_open()) { /* else the keys are the monitor's */
      if (!on_key((uint8_t)key)) {
        break;
      }
      s_redraw = true;
    }
    if (s_redraw && sys_millis() - drawn >= DRAW_MS) {
      s_redraw = false;
      draw();
      drawn = sys_millis();
    }
  }
  if (s_ok) {
    save_settings();
  }
  if (fd >= 0) {
    close(fd);
  }
  out("\x1b[0m");
  return 0;
}
