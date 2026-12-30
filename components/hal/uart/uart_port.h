#ifndef MACJR_UART_PORT_H
#define MACJR_UART_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The ESP32-S3's three UARTs, for programs (upython's machine.UART).
 *
 *   port  at boot                                  given back as
 *   0     the firmware's log: TX 43, RX 44,        TX 43, RX 44, 115200 8N1,
 *         115200 8N1, no driver                    nothing inverted, no flow
 *                                                  control, driver removed
 *   1     the DB9 connector: TX 17, RX 18,         TX 17, RX 18, no RTS and
 *         9600 8N1, nothing inverted; driver       CTS, no flow control; the
 *         for good (/dev/uart, components/exec)    format and inversion stay
 *   2     unused, no pins                          driver removed, its pins
 *                                                  reset
 *
 * The DB9 connector has 3.3 V TTL levels (an RS-232 device needs a level
 * shifter such as a MAX3232 in between). Its RTS and CTS pins are wired to
 * 3.3 V and GND: no GPIO belongs to them, and none may drive them.
 *
 * A program opens a port (uart_port_open(): the driver, with a 1 KB
 * receive buffer, if it isn't there) and sets it up; when the last
 * program ends the firmware gives back the ports programs opened, as the
 * right-hand column says (components/exec/exec_hw.c), killed ones too.
 * UART0 is the log's line: a program that moves or reformats it takes the
 * log with it until then.
 *
 * Reads and writes never wait, so a program that is killed can't leave a
 * driver locked; a program waits between them itself (with sys_delay(),
 * which ends at a kill). Nothing is sent from a transmit buffer: writes go
 * into the 128-byte FIFO.
 */

#define UART_PORTS    3
#define UART_PORT_DB9 1 /* the one on the DB9 connector */
#define UART_PIN_KEEP (-1) /* in uart_port_pins_t: leave that pin as it is */

/* The signals; TXD and RXD are also the bits of an inversion mask. */
typedef enum {
  UART_SIG_TXD,
  UART_SIG_RXD,
  UART_SIG_RTS,
  UART_SIG_CTS,
  UART_SIGNALS,
} uart_signal_t;

#define UART_INV(sig)  (1u << (sig))
#define UART_INV_ALL   (UART_INV(UART_SIG_TXD) | UART_INV(UART_SIG_RXD)) /* only data lines */

/* Hardware flow control */
#define UART_FLOW_RTS  1u /* RTS released while the receive FIFO fills up */
#define UART_FLOW_CTS  2u /* sending waits while CTS isn't asserted */
#define UART_FLOW_ALL  (UART_FLOW_RTS | UART_FLOW_CTS)

/* GPIOs; -1: none (or, to uart_port_set_pins(), UART_PIN_KEEP) */
typedef struct {
  int tx, rx, rts, cts;
} uart_port_pins_t;

typedef struct {
  uint32_t baud;
  uint8_t data_bits; /* 5..8 */
  char parity;       /* 'N', 'E' or 'O' */
  uint8_t stop_bits; /* 1 or 2 */
} uart_port_format_t;

/* Set up the ports' locks and state. At boot, before anything else here;
 * again does nothing. */
esp_err_t uart_port_init(void);

/* Make sure port's driver is there (the port as it is: see the table).
 * ESP_ERR_INVALID_ARG for a port that doesn't exist. */
esp_err_t uart_port_open(int port);

/* Give the port back as the table says. */
void uart_port_close(int port);

bool uart_port_is_open(int port);

/* Pins: set (UART_PIN_KEEP for one to leave; the one given up is
 * released) and as they are. ESP_ERR_INVALID_ARG for a GPIO that can't
 * be one (an input-only one as TX or RTS, a missing one). */
esp_err_t uart_port_set_pins(int port, const uart_port_pins_t *pins);
void uart_port_get_pins(int port, uart_port_pins_t *pins);

/* The frame format: set (inversion, flow control and RTS stay as they
 * are) and as it is. ESP_ERR_INVALID_ARG for one the UART doesn't take. */
esp_err_t uart_port_set_format(int port, const uart_port_format_t *fmt);
void uart_port_get_format(int port, uart_port_format_t *fmt);

/* Inverted data lines (UART_INV(UART_SIG_TXD), UART_INV(UART_SIG_RXD));
 * RTS and CTS are never inverted: ESP_ERR_INVALID_ARG for their bits. */
esp_err_t uart_port_set_inverse(int port, unsigned mask);
unsigned uart_port_inverse(int port);

/* Hardware flow control (UART_FLOW_* bits); RTS or CTS needs its pin. */
esp_err_t uart_port_set_flow(int port, unsigned flow);
unsigned uart_port_flow(int port);

/* RTS by hand: assert (a low pad) or release it (high), and whether it is
 * asserted. ESP_ERR_INVALID_STATE while RTS is under flow control. */
esp_err_t uart_port_set_rts(int port, bool asserted);
bool uart_port_rts(int port);

/* Whether the device asserts CTS: a low pad (false without a CTS pin). */
bool uart_port_cts(int port);

/* Loopback inside the chip: what is sent is received (for tests). */
esp_err_t uart_port_set_loop(int port, bool on);
bool uart_port_loop(int port);

/* Hold TXD at its active level (a break) until switched off. Let what was
 * written go out first (uart_port_tx_done()). */
esp_err_t uart_port_set_break(int port, bool on);

/* The level on signal sig's pad, -1 if it has no pin. */
int uart_port_level(int port, uart_signal_t sig);

/* Received bytes waiting; up to `len` of them into `buf` (0 if none); drop
 * them all. */
size_t uart_port_available(int port);
size_t uart_port_read(int port, void *buf, size_t len);
void uart_port_flush_input(int port);

/* Up to `len` bytes into the transmit FIFO: how many fit, 0 when full. */
size_t uart_port_write(int port, const void *buf, size_t len);

/* Whether everything written has gone out on the line. */
bool uart_port_tx_done(int port);

#ifdef __cplusplus
}
#endif

#endif
