#ifndef MACJR_HWDEV_H
#define MACJR_HWDEV_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The board's ports as devices, used as on Linux; programs find the
 * requests under Linux's header names in sdk/include.
 *
 *   /dev/uart  the DB9 serial port (uartdev.c): read(), write(), select(),
 *              <termios.h>, TIOCM* for RTS and CTS
 *   /dev/i2c   the I2C bus on the external port (i2cdev.c):
 *              <linux/i2c-dev.h>, <i2c/smbus.h>
 *   /dev/spi   the display's SPI bus (spidev.c): <linux/spi/spidev.h>
 *
 * ESP-IDF has the path /dev/uart taken for its consoles (/dev/uart/0), so
 * the DB9 port is registered under its Linux name, UART_DEV_TTYS, and
 * exec_open() takes a program's UART_DEV there.
 */
#define UART_DEV      "/dev/uart"
#define UART_DEV_TTYS "/dev/ttyS1"
#define I2C_DEV       "/dev/i2c"
#define SPI_DEV       "/dev/spi"

/* st_rdev of their descriptors (Linux's major and minor numbers): how exec
 * tells them from other devices */
#define UART_RDEV 0x0441
#define I2C_RDEV  0x5900
#define SPI_RDEV  0x9900

/* Register the three, at boot, once the ports and the display are up. One
 * that fails is logged and left out of /dev; gives the first error. */
esp_err_t hwdev_init(void);

/* The parts of it */
esp_err_t uartdev_init(void);
esp_err_t i2cdev_init(void);
esp_err_t spidev_init(void);

#ifdef __cplusplus
}
#endif

#endif
