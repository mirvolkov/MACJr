#ifndef MACJR_I2C_BUS_H
#define MACJR_I2C_BUS_H

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Return the board's shared I2C master bus (SDA=8, SCL=9), creating it on
 * first call. Every driver on that line adds its own device to this bus;
 * the IDF I2C master driver serializes transfers between them. */
esp_err_t i2c_bus_get(i2c_master_bus_handle_t *out);

/* A driver notes the 7-bit address of the chip it runs (false: gives it
 * up), so that /dev/i2c (components/exec/i2cdev.c) keeps programs off it,
 * as Linux's i2c-dev does: I2C_SLAVE fails with EBUSY. */
void i2c_bus_claim(uint8_t addr, bool claimed);
bool i2c_bus_claimed(uint8_t addr);

#ifdef __cplusplus
}
#endif

#endif
