#ifndef MACJR_DISPLAY_HAL_H
#define MACJR_DISPLAY_HAL_H

#include "lcd.h"
#include "tty/hal_display.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Initialize the ST7789 panel and return a macjr_hal_display_t that renders the
 * console onto it. Returns NULL on failure. The returned pointer is owned by
 * this module (static storage) — do not free it.
 */
macjr_hal_display_t *display_hal_init(void);

/*
 * Release the display draw lock on behalf of a task that was force-deleted
 * while it held it (the kernel's F+Cx path), and drop its half-built window.
 * `task` is a FreeRTOS TaskHandle_t, compared by identity only and never
 * dereferenced, so passing a just-deleted task is safe. A no-op if that task
 * did not hold the lock. Without this a killed program that drew on the HAL
 * itself would wedge the panel for everyone, the monitor included. Wire it
 * into the loader with exec_set_kill_cleanup().
 */
void macjr_display_abandon(void *task);

/*
 * Send raw bytes over the panel's SPI bus (/dev/spi), between the console's
 * frames. The panel obeys them; the console and the screenshot copy don't
 * know what they did.
 */
esp_err_t display_hal_raw_transfer(const lcd_raw_cfg_t *cfg, const lcd_raw_xfer_t *x, size_t n);

#ifdef __cplusplus
}
#endif

#endif
