#ifndef MACJR_UART_DB9_H
#define MACJR_UART_DB9_H

#include "uart_port.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The external DB9 serial port: UART1 (uart_port.h) at 3.3 V TTL levels
 * (an RS-232 device needs a level shifter such as a MAX3232 in between).
 *
 *   DB9 pin   signal   GPIO
 *   3         TXD      17   out
 *   2         RXD      18   in, pulled up
 *   7         RTS      15   out, by hand (a switched power output through
 *                           a transistor driver: asserted is a low pad)
 *                           unless under flow control
 *   8         CTS      16   in, pulled up, asserted low
 *   5         GND
 *
 * Only TXD and RXD can be inverted. The firmware opens it at boot (9600
 * 8N1, the inversion and RTS as last saved with uart_db9_save(), else
 * nothing inverted and RTS released) and keeps it, driver included, for
 * good. Everything else is uart_port_*() on UART_DB9_NUM.
 */

#define UART_DB9_NUM 1
#define UART_DB9_GPIO_TXD 17
#define UART_DB9_GPIO_RXD 18
#define UART_DB9_GPIO_RTS 15
#define UART_DB9_GPIO_CTS 16

/* Set the ports up (uart_port_init()) and open UART1 on the DB9 pins with
 * the saved inversion and RTS. Called at boot, after the config store is
 * up; once done, again only says whether the port is up. */
esp_err_t uart_db9_init(void);

/* Keep the inversion and RTS as they are now in the config store
 * (db9_inv=<mask>, db9_rts=0|1), for the next boot. A value that changed
 * is written to the SD card, which takes a few hundred ms: call it after
 * a change has settled, not on every one. */
void uart_db9_save(void);

#ifdef __cplusplus
}
#endif

#endif
