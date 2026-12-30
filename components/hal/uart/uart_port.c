/*
 * The ESP32-S3's UARTs for programs (uart_port.h).
 *
 * Each port's settings are kept here as well as in the UART:
 * uart_param_config() resets the configuration register, the inversion
 * and the software RTS level with it, so they are put back after every
 * format change; and a port is given back by its board state, not by
 * reading the hardware.
 */
#include "uart_port.h"

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define RX_BUF      1024 /* the driver's receive ring buffer; no transmit one */
#define FLOW_THRESH 96   /* RTS released at this many bytes in the 128-byte FIFO */

static const char *TAG = "uart_port";

typedef struct {
  bool open; /* the driver is installed */
  uart_port_pins_t pins;
  uart_port_format_t fmt;
  unsigned inv;
  unsigned flow;
  bool rts;
  bool loop; /* TXD fed back to RXD inside the chip */
  bool brk;  /* TXD held at its active level: a break */
} port_t;

/* As the board has them at boot (uart_port.h). */
static const port_t s_boot[UART_PORTS] = {
    [0] = {false, {43, 44, -1, -1}, {115200, 8, 'N', 1}, 0, 0, false, false, false},
    [1] = {false, {17, 18, -1, -1}, {9600, 8, 'N', 1}, 0, 0, false, false, false},
    [2] = {false, {-1, -1, -1, -1}, {115200, 8, 'N', 1}, 0, 0, false, false, false},
};

static const uint32_t s_inv_flag[UART_SIGNALS] = {
    [UART_SIG_TXD] = UART_SIGNAL_TXD_INV,
    [UART_SIG_RXD] = UART_SIGNAL_RXD_INV,
};

static port_t s_port[UART_PORTS];
static SemaphoreHandle_t s_lock[UART_PORTS]; /* NULL until uart_port_init() */

static bool valid(int port) {
  return port >= 0 && port < UART_PORTS && s_lock[port];
}

static void lock(int port) {
  xSemaphoreTake(s_lock[port], portMAX_DELAY);
}

static void unlock(int port) {
  xSemaphoreGive(s_lock[port]);
}

static esp_err_t to_config(const uart_port_format_t *fmt, unsigned flow, uart_config_t *cfg) {
  static const uart_word_length_t bits[] = {UART_DATA_5_BITS, UART_DATA_6_BITS, UART_DATA_7_BITS,
                                            UART_DATA_8_BITS};
  if (fmt->baud == 0 || fmt->baud > 5000000 || fmt->data_bits < 5 || fmt->data_bits > 8 ||
      (fmt->stop_bits != 1 && fmt->stop_bits != 2) || (flow & ~UART_FLOW_ALL)) {
    return ESP_ERR_INVALID_ARG;
  }
  uart_parity_t parity;
  switch (fmt->parity) {
  case 'N':
    parity = UART_PARITY_DISABLE;
    break;
  case 'E':
    parity = UART_PARITY_EVEN;
    break;
  case 'O':
    parity = UART_PARITY_ODD;
    break;
  default:
    return ESP_ERR_INVALID_ARG;
  }
  /* UART_FLOW_RTS/CTS are the driver's UART_HW_FLOWCTRL_RTS/CTS bits */
  *cfg = (uart_config_t){
      .baud_rate = (int)fmt->baud,
      .data_bits = bits[fmt->data_bits - 5],
      .parity = parity,
      .stop_bits = fmt->stop_bits == 2 ? UART_STOP_BITS_2 : UART_STOP_BITS_1,
      .flow_ctrl = (uart_hw_flowcontrol_t)flow,
      .rx_flow_ctrl_thresh = FLOW_THRESH,
      .source_clk = UART_SCLK_DEFAULT,
  };
  return ESP_OK;
}

static uint32_t inverse_flags(unsigned mask) {
  uint32_t flags = 0;
  for (int i = UART_SIG_TXD; i <= UART_SIG_RXD; i++) {
    if (mask & UART_INV(i)) {
      flags |= s_inv_flag[i];
    }
  }
  return flags;
}

/* The inversion as asked for; a break is the idle TXD line inverted. */
static esp_err_t apply_lines(int port, const port_t *st) {
  return uart_set_line_inverse(port, inverse_flags(st->inv ^ (st->brk ? UART_INV(UART_SIG_TXD) : 0)));
}

/* Format and flow control, then the inversion, loopback and RTS they reset. */
static esp_err_t apply_config(int port, const port_t *st) {
  uart_config_t cfg;
  esp_err_t err = to_config(&st->fmt, st->flow, &cfg);
  if (err == ESP_OK) {
    err = uart_param_config(port, &cfg);
  }
  if (err == ESP_OK) {
    err = apply_lines(port, st);
  }
  if (err == ESP_OK) {
    err = uart_set_loop_back(port, st->loop);
  }
  if (err == ESP_OK && !(st->flow & UART_FLOW_RTS)) {
    err = uart_set_rts(port, st->rts ? 1 : 0); /* 1: asserted */
  }
  return err;
}

static bool pin_ok(int gpio, bool output) {
  return gpio == UART_PIN_KEEP || (output ? GPIO_IS_VALID_OUTPUT_GPIO(gpio) : GPIO_IS_VALID_GPIO(gpio));
}

/* Route the pins given (UART_PIN_KEEP: as they are); the outputs' pads
 * read back too (uart_port_level()), idle inputs are pulled up. */
static esp_err_t apply_pins(int port, const uart_port_pins_t *p) {
  if (p->tx < 0 && p->rx < 0 && p->rts < 0 && p->cts < 0) {
    return ESP_OK;
  }
  esp_err_t err = uart_set_pin(port, p->tx, p->rx, p->rts, p->cts);
  if (err != ESP_OK) {
    return err;
  }
  if (p->tx >= 0) {
    gpio_input_enable(p->tx);
  }
  if (p->rts >= 0) {
    gpio_input_enable(p->rts);
  }
  if (p->rx >= 0) {
    gpio_pullup_en(p->rx);
  }
  if (p->cts >= 0) {
    gpio_pullup_en(p->cts);
  }
  return ESP_OK;
}

esp_err_t uart_port_init(void) {
  for (int i = 0; i < UART_PORTS; i++) {
    if (s_lock[i]) {
      continue;
    }
    s_port[i] = s_boot[i];
    s_lock[i] = xSemaphoreCreateMutex();
    if (!s_lock[i]) {
      return ESP_ERR_NO_MEM;
    }
  }
  return ESP_OK;
}

esp_err_t uart_port_open(int port) {
  if (!valid(port)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  esp_err_t err = ESP_OK;
  port_t *st = &s_port[port];
  if (!st->open) {
    err = apply_config(port, st);
    if (err == ESP_OK) {
      err = apply_pins(port, &st->pins);
    }
    if (err == ESP_OK) {
      err = uart_driver_install(port, RX_BUF, 0, 0, NULL, 0);
    }
    if (err == ESP_OK) {
      st->open = true;
    } else {
      ESP_LOGE(TAG, "UART%d: %s", port, esp_err_to_name(err));
    }
  }
  unlock(port);
  return err;
}

void uart_port_close(int port) {
  if (!valid(port)) {
    return;
  }
  lock(port);
  port_t *st = &s_port[port];
  if (st->open) {
    uart_wait_tx_done(port, pdMS_TO_TICKS(50)); /* what is in the FIFO goes out */
  }
  if (port == UART_PORT_DB9) {
    /* its pins, no flow control; the format and inversion stay */
    if (st->pins.rts >= 0) { /* a program's: stop driving it */
      gpio_reset_pin(st->pins.rts);
    }
    if (st->pins.cts >= 0) {
      gpio_reset_pin(st->pins.cts);
    }
    st->pins = s_boot[port].pins;
    st->flow = 0;
    st->rts = false;
    st->loop = st->brk = false;
    apply_config(port, st);
    apply_pins(port, &st->pins);
  } else if (st->open) {
    uart_driver_delete(port);
    if (port == 0) {
      /* the log's line again (UART0 stays on: it is the console) */
      *st = s_boot[0];
      apply_config(port, st);
      apply_pins(port, &st->pins);
    } else {
      const int pins[] = {st->pins.tx, st->pins.rx, st->pins.rts, st->pins.cts};
      for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] >= 0) {
          gpio_reset_pin(pins[i]);
        }
      }
      *st = s_boot[port];
    }
  }
  unlock(port);
}

bool uart_port_is_open(int port) {
  return valid(port) && s_port[port].open;
}

esp_err_t uart_port_set_pins(int port, const uart_port_pins_t *pins) {
  if (!valid(port) || !pins || !pin_ok(pins->tx, true) || !pin_ok(pins->rx, false) || !pin_ok(pins->rts, true) ||
      !pin_ok(pins->cts, false)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  esp_err_t err = s_port[port].open ? apply_pins(port, pins) : ESP_ERR_INVALID_STATE;
  if (err == ESP_OK) {
    uart_port_pins_t *p = &s_port[port].pins;
    p->tx = pins->tx >= 0 ? pins->tx : p->tx;
    p->rx = pins->rx >= 0 ? pins->rx : p->rx;
    p->rts = pins->rts >= 0 ? pins->rts : p->rts;
    p->cts = pins->cts >= 0 ? pins->cts : p->cts;
  }
  unlock(port);
  return err;
}

void uart_port_get_pins(int port, uart_port_pins_t *pins) {
  *pins = valid(port) ? s_port[port].pins : (uart_port_pins_t){-1, -1, -1, -1};
}

/* Apply `next` (format, flow) over the port's state; on failure back to
 * the one that worked. Lock held. */
static esp_err_t change(int port, const port_t *next) {
  if (!s_port[port].open) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t err = apply_config(port, next);
  if (err == ESP_OK) {
    s_port[port] = *next;
  } else {
    apply_config(port, &s_port[port]);
  }
  return err;
}

esp_err_t uart_port_set_format(int port, const uart_port_format_t *fmt) {
  uart_config_t cfg;
  if (!valid(port) || !fmt || to_config(fmt, 0, &cfg) != ESP_OK) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  port_t next = s_port[port];
  next.fmt = *fmt;
  esp_err_t err = change(port, &next);
  unlock(port);
  return err;
}

void uart_port_get_format(int port, uart_port_format_t *fmt) {
  *fmt = valid(port) ? s_port[port].fmt : s_boot[0].fmt;
}

esp_err_t uart_port_set_inverse(int port, unsigned mask) {
  if (!valid(port) || (mask & ~UART_INV_ALL)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  port_t next = s_port[port];
  next.inv = mask;
  esp_err_t err = next.open ? apply_lines(port, &next) : ESP_ERR_INVALID_STATE;
  if (err == ESP_OK) {
    s_port[port] = next;
  }
  unlock(port);
  return err;
}

unsigned uart_port_inverse(int port) {
  return valid(port) ? s_port[port].inv : 0;
}

esp_err_t uart_port_set_flow(int port, unsigned flow) {
  if (!valid(port) || (flow & ~UART_FLOW_ALL)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  port_t next = s_port[port];
  next.flow = flow;
  esp_err_t err = ESP_ERR_INVALID_ARG;
  if ((!(flow & UART_FLOW_RTS) || next.pins.rts >= 0) && (!(flow & UART_FLOW_CTS) || next.pins.cts >= 0)) {
    err = change(port, &next);
  }
  unlock(port);
  return err;
}

unsigned uart_port_flow(int port) {
  return valid(port) ? s_port[port].flow : 0;
}

esp_err_t uart_port_set_rts(int port, bool asserted) {
  if (!valid(port)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  esp_err_t err = ESP_ERR_INVALID_STATE;
  if (s_port[port].open && !(s_port[port].flow & UART_FLOW_RTS)) {
    err = uart_set_rts(port, asserted ? 1 : 0);
  }
  if (err == ESP_OK) {
    s_port[port].rts = asserted;
  }
  unlock(port);
  return err;
}

bool uart_port_rts(int port) {
  return valid(port) && s_port[port].rts;
}

esp_err_t uart_port_set_loop(int port, bool on) {
  if (!valid(port)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  esp_err_t err = s_port[port].open ? uart_set_loop_back(port, on) : ESP_ERR_INVALID_STATE;
  if (err == ESP_OK) {
    s_port[port].loop = on;
  }
  unlock(port);
  return err;
}

bool uart_port_loop(int port) {
  return valid(port) && s_port[port].loop;
}

esp_err_t uart_port_set_break(int port, bool on) {
  if (!valid(port)) {
    return ESP_ERR_INVALID_ARG;
  }
  lock(port);
  port_t next = s_port[port];
  next.brk = on;
  esp_err_t err = next.open ? apply_lines(port, &next) : ESP_ERR_INVALID_STATE;
  if (err == ESP_OK) {
    s_port[port] = next;
  }
  unlock(port);
  return err;
}

int uart_port_level(int port, uart_signal_t sig) {
  if (!valid(port) || sig >= UART_SIGNALS) {
    return -1;
  }
  const uart_port_pins_t *p = &s_port[port].pins;
  const int gpio[] = {p->tx, p->rx, p->rts, p->cts};
  return gpio[sig] >= 0 ? gpio_get_level(gpio[sig]) : -1;
}

bool uart_port_cts(int port) {
  return uart_port_level(port, UART_SIG_CTS) == 0;
}

size_t uart_port_available(int port) {
  size_t n = 0;
  if (!uart_port_is_open(port) || uart_get_buffered_data_len(port, &n) != ESP_OK) {
    return 0;
  }
  return n;
}

size_t uart_port_read(int port, void *buf, size_t len) {
  size_t n = uart_port_available(port);
  if (n == 0 || len == 0) {
    return 0;
  }
  int got = uart_read_bytes(port, buf, n < len ? n : len, 0);
  return got > 0 ? (size_t)got : 0;
}

void uart_port_flush_input(int port) {
  if (uart_port_is_open(port)) {
    uart_flush_input(port);
  }
}

size_t uart_port_write(int port, const void *buf, size_t len) {
  if (!uart_port_is_open(port) || len == 0) {
    return 0;
  }
  int n = uart_tx_chars(port, buf, len);
  return n > 0 ? (size_t)n : 0;
}

bool uart_port_tx_done(int port) {
  return !uart_port_is_open(port) || uart_wait_tx_done(port, 0) == ESP_OK;
}
