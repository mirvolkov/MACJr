#ifndef MACJR_DS1302_H
#define MACJR_DS1302_H

#include <time.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * DS1302 battery-backed clock, on three GPIOs of its own (its bus is
 * neither I2C nor SPI). It keeps UTC in whole seconds, years 2000-2099;
 * the time zone stays the TZ variable's business.
 *
 *   signal   GPIO
 *   CLK      48
 *   DAT      38   both ways
 *   CE/RST   39   active high
 *
 * The firmware sets the system clock from it at boot
 * (ds1302_to_system()), and net_ntp_sync() writes the time it got back
 * (ds1302_from_system()). Calls are thread-safe.
 */

/* Set the pins up. Doesn't talk to the chip. */
esp_err_t ds1302_init(void);

/* The chip's time. ESP_ERR_INVALID_STATE when it was never set or lost its
 * battery, ESP_ERR_INVALID_RESPONSE when what came back is no time at all
 * (no chip, bad wiring). */
esp_err_t ds1302_get(time_t *t);

/* Set the chip to `t` and start it, then read it back:
 * ESP_ERR_INVALID_RESPONSE when it didn't take. Turns the trickle charger
 * off: a CR2032 must not be charged. */
esp_err_t ds1302_set(time_t t);

/* System clock from the chip, right to about half a second. */
esp_err_t ds1302_to_system(void);

/* Chip from the system clock. Waits for the next full second (the chip has
 * no fractions), so it can take a second. */
esp_err_t ds1302_from_system(void);

#ifdef __cplusplus
}
#endif

#endif
