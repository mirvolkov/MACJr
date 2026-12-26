/*
 * A shell over the USB cable: see serterm.h.
 *
 * One task owns the port: it waits for a key, asks the terminal its size,
 * makes a stream tty and a key source, adds them as a remote terminal and
 * spawns the shell. Then it feeds what arrives to the key source, ^C to
 * exec_term_interrupt(), re-asks the size while the line is quiet, and
 * reaps the shell. The tty's output (from whichever program's task) goes
 * straight to the port, under a lock shared with the size query.
 */
#include "serterm.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "exec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "keyboard.h"
#include "tty/tty.h"

static const char *TAG = "serterm";

#define RX_BUF        1024
#define TX_BUF        4096
#define POLL_MS       20
#define ESC_IDLE_MS   60    /* a lone Esc counts after this much quiet */
#define SIZE_WAIT_MS  300   /* for the terminal's cursor report */
#define SIZE_QUIET_MS 1000  /* re-ask the size after this much quiet... */
#define SIZE_EVERY_MS 2000  /* ...at most this often */
#define WRITE_WAIT_MS 200   /* the host not reading: drop the output */
#define COLS_DEFAULT  80
#define ROWS_DEFAULT  24
#define COLS_MIN      20
#define ROWS_MIN      8
#define COLS_MAX      160
#define ROWS_MAX      60

/* cursor far down-right, report it, cursor back */
static const char SIZE_QUERY[] = "\0337\033[999;999H\033[6n\0338";

static SemaphoreHandle_t s_tx_lock;
static const char *s_shell; /* the program a session runs */
static int s_uart = -1;

/* ---- the port ------------------------------------------------------------ */

static void port_write(const void *buf, size_t len) {
  const uint8_t *p = buf;
  xSemaphoreTake(s_tx_lock, portMAX_DELAY);
  while (len > 0 && usb_serial_jtag_is_connected()) {
    int n = usb_serial_jtag_write_bytes(p, len, pdMS_TO_TICKS(WRITE_WAIT_MS));
    if (n <= 0) {
      break; /* nobody reads: dropped */
    }
    p += n;
    len -= (size_t)n;
  }
  xSemaphoreGive(s_tx_lock);
}

static void port_puts(const char *s) {
  port_write(s, strlen(s));
}

/* the tty's output (any program's task, the tty locked) */
static void sink(void *ctx, const void *buf, size_t len) {
  (void)ctx;
  port_write(buf, len);
}

/* ESP_LOG: to the UART pins only, not into the shell */
static int log_to_uart(const char *fmt, va_list ap) {
  char line[256];
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  if (n > 0) {
    write(s_uart, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
  }
  return n;
}

/* ---- the terminal's size ------------------------------------------------- */

/* Parser for a cursor report ESC [ rows ; cols R, picked out of the input
 * so programs never see it. */
typedef struct {
  int state; /* 0 none, 1 ESC, 2 rows (after ESC [), 3 cols */
  int rows, cols;
  uint8_t held[16]; /* the bytes taken while it might be a report */
  size_t nheld;
} report_t;

typedef struct {
  macjr_tty_t *tty;
  int src;
  int pid;
  kbd_term_t term;
  report_t rep;
  int64_t last_rx_us;
  int64_t last_query_us;
  bool query_pending;
  int cols, rows;
} sess_t;

static int clampi(int v, int lo, int hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

static void got_size(sess_t *s, int rows, int cols) {
  s->query_pending = false;
  cols = clampi(cols, COLS_MIN, COLS_MAX);
  rows = clampi(rows, ROWS_MIN, ROWS_MAX);
  if (cols == s->cols && rows == s->rows) {
    return;
  }
  s->cols = cols;
  s->rows = rows;
  if (s->tty) {
    ESP_LOGI(TAG, "resized to %dx%d", cols, rows);
    macjr_tty_resize(s->tty, cols, rows);
    macjr_display_flush(s->tty);
  }
}

/* Bytes for the program in front: ^C kills it (the shell gets it as a
 * key), the rest are keys. */
static void feed(sess_t *s, const uint8_t *d, size_t n) {
  if (!s->tty) {
    return;
  }
  size_t from = 0;
  for (size_t i = 0; i < n; i++) {
    if (d[i] == 0x03) {
      keyboard_term_feed(s->src, &s->term, d + from, i - from);
      from = i + 1;
      if (!exec_term_interrupt(s->tty, s->pid)) {
        keyboard_term_feed(s->src, &s->term, &d[i], 1); /* the shell is in front: its key */
      }
    }
  }
  keyboard_term_feed(s->src, &s->term, d + from, n - from);
}

/* Not a report after all: the bytes held go to the program. */
static void flush_held(sess_t *s) {
  report_t *r = &s->rep;
  uint8_t held[sizeof(r->held)];
  size_t n = r->nheld;
  memcpy(held, r->held, n);
  *r = (report_t){0};
  feed(s, held, n);
}

static bool digit(int *v, uint8_t c) {
  if (c < '0' || c > '9' || *v >= 1000) {
    return false;
  }
  *v = *v * 10 + (c - '0');
  return true;
}

/* One byte of input: a cursor report ESC [ rows ; cols R is picked out
 * (programs never see it), anything else goes to the program. */
static void input_byte(sess_t *s, uint8_t c) {
  report_t *r = &s->rep;
  for (;;) {
    bool held = false;
    switch (r->state) {
    case 0:
      if (c != 0x1b) {
        feed(s, &c, 1);
        return;
      }
      held = true;
      r->state = 1;
      break;
    case 1:
      held = c == '[' && (r->state = 2);
      break;
    case 2: /* rows */
      held = digit(&r->rows, c) || (c == ';' && r->rows > 0 && (r->state = 3));
      break;
    case 3: /* cols */
      if (c == 'R' && r->cols > 0) {
        int rows = r->rows, cols = r->cols;
        *r = (report_t){0};
        got_size(s, rows, cols);
        return;
      }
      held = digit(&r->cols, c);
      break;
    }
    if (held) {
      r->held[r->nheld++] = c; /* at most ESC [ 4 ; 4: fits */
      return;
    }
    flush_held(s); /* and c again, from the start */
  }
}

static void input(sess_t *s, const uint8_t *d, size_t n) {
  for (size_t i = 0; i < n; i++) {
    input_byte(s, d[i]);
  }
}

static void ask_size(sess_t *s) {
  port_puts(SIZE_QUERY);
  s->query_pending = true;
  s->last_query_us = esp_timer_get_time();
}

/* ---- a session ----------------------------------------------------------- */

static void end_session(sess_t *s) {
  if (s->pid) {
    exec_kill(s->pid);
    int st;
    exec_wait(s->pid, &st);
    s->pid = 0;
  }
  if (s->tty) {
    exec_term_remove(s->tty);
  }
  if (s->src > 0) {
    keyboard_source_free(s->src);
  }
  macjr_tty_destroy(s->tty);
  s->tty = NULL;
  s->src = -1;
}

static bool start_session(sess_t *s) {
  /* the size first: a cursor report, or the default */
  s->cols = s->rows = 0;
  s->rep = (report_t){0};
  ask_size(s);
  uint8_t buf[64];
  int64_t until = esp_timer_get_time() + SIZE_WAIT_MS * 1000LL;
  while (s->query_pending && esp_timer_get_time() < until) {
    int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(POLL_MS));
    input(s, buf, (size_t)n); /* no tty yet: typing before the report is dropped */
  }
  s->rep = (report_t){0};
  if (s->cols == 0) {
    s->cols = COLS_DEFAULT;
    s->rows = ROWS_DEFAULT;
  }
  s->query_pending = false;

  s->src = keyboard_source_new();
  s->tty = s->src > 0 ? macjr_tty_create_stream(s->cols, s->rows, sink, s) : NULL;
  if (!s->tty || exec_term_add(s->tty, s->src) != ESP_OK) {
    ESP_LOGE(TAG, "no room for a terminal");
    port_puts("\r\nserterm: no room for a terminal\r\n");
    if (s->tty) {
      macjr_tty_destroy(s->tty);
      s->tty = NULL;
    }
    if (s->src > 0) {
      keyboard_source_free(s->src);
    }
    s->src = -1;
    return false;
  }
  s->term = (kbd_term_t){0};
  char *argv[] = {"sh", NULL};
  int pid = 0;
  esp_err_t err = exec_spawn(s->tty, s_shell, NULL, 1, argv, &pid);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "shell not started: %s", esp_err_to_name(err));
    port_puts("\r\nserterm: the shell didn't start (too many processes?)\r\n");
    end_session(s);
    return false;
  }
  s->pid = pid;
  s->last_rx_us = s->last_query_us = esp_timer_get_time();
  ESP_LOGI(TAG, "shell pid %d on a %dx%d tty", pid, s->cols, s->rows);
  return true;
}

static void serterm_task(void *arg) {
  (void)arg;
  static sess_t s = {.src = -1};
  uint8_t buf[128];
  port_puts("\r\nMacJr: press any key for a shell\r\n");
  for (;;) {
    if (!s.tty) { /* idle: a key starts a session */
      int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), portMAX_DELAY);
      if (n > 0 && !start_session(&s)) {
        vTaskDelay(pdMS_TO_TICKS(1000));
      }
      continue;
    }
    int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(POLL_MS));
    int64_t now = esp_timer_get_time();
    if (n > 0) {
      s.last_rx_us = now;
      input(&s, buf, (size_t)n);
    } else if (now - s.last_rx_us > ESC_IDLE_MS * 1000LL) {
      if (s.rep.state != 0) {
        flush_held(&s); /* a lone Esc, or typing that looked like a report */
      }
      if (s.term.len > 0) {
        keyboard_term_idle(s.src, &s.term);
      }
    }
    if (now - s.last_rx_us > SIZE_QUIET_MS * 1000LL && now - s.last_query_us > SIZE_EVERY_MS * 1000LL &&
        usb_serial_jtag_is_connected()) {
      ask_size(&s); /* the window may have been resized */
    }
    int st = 0;
    if (sys_waitpid(s.pid, &st, SYS_WNOHANG) == s.pid) {
      ESP_LOGI(TAG, "shell ended, exit code %d", st);
      s.pid = 0;
      end_session(&s);
      port_puts("\r\n\033[0m[logout] press any key for a shell\r\n");
    }
  }
}

esp_err_t serterm_start(const char *shell) {
  s_shell = shell;
  s_tx_lock = xSemaphoreCreateMutex();
  if (!s_tx_lock) {
    return ESP_ERR_NO_MEM;
  }
  usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = RX_BUF, .tx_buffer_size = TX_BUF};
  esp_err_t err = usb_serial_jtag_driver_install(&cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "USB serial driver: %s", esp_err_to_name(err));
    return err;
  }
  usb_serial_jtag_vfs_use_driver(); /* stray printf()s go through the driver too */
  s_uart = open("/dev/uart/0", O_WRONLY);
  if (s_uart >= 0) {
    ESP_LOGI(TAG, "shell on the USB port; the log goes to the UART pins from now on");
    esp_log_set_vprintf(log_to_uart);
  } else {
    ESP_LOGW(TAG, "no /dev/uart/0: the log stays on the USB port too");
  }
  if (xTaskCreatePinnedToCore(serterm_task, "serterm", 4096, NULL, 4, NULL, 0) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}
