#ifndef MACJR_LCD_H
#define MACJR_LCD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Panel geometry (landscape: 320 wide x 240 tall). */
#define LCD_H_RES 320
#define LCD_V_RES 240

/* Tallest single transfer, in pixel rows: the height of display_hal's two
 * DMA row buffers (internal SRAM, 2 x 320 x 16 x 2 = 20 KB) and the bus's
 * max_transfer_sz. One 8x16 text row fits whole; taller draws go in bands. */
#define LCD_BUF_LINES 16

extern esp_lcd_panel_handle_t panel_handle;

/* Bring up SPI3 + ST7789. Safe to call once. */
esp_err_t lcd_init(void);

/* RGB888 -> RGB565, byte-swapped so the panel (which reads the high byte
 * first) gets it right when the buffer is sent as-is over SPI. */
uint16_t rgb_to_565(uint8_t r, uint8_t g, uint8_t b);

/*
 * Start drawing an RGB565 buffer into [x1,x2) x [y1,y2) and return without
 * waiting for the DMA transfer. `buf` must stay untouched until
 * lcd_wait(ticket) returns. Coordinates are exclusive on the high end, like
 * esp_lcd_panel_draw_bitmap.
 */
uint32_t lcd_blit_async(int x1, int y1, int x2, int y2, const void *buf);

/* Block until the transfer lcd_blit_async() returned `ticket` for (and every
 * transfer before it) has finished. */
void lcd_wait(uint32_t ticket);

/* Raw access to the panel's SPI bus, for /dev/spi. There is no MISO line:
 * the bus only sends. */
#define LCD_SPI_MAX_HZ (80 * 1000 * 1000)

typedef struct {
    const void *tx;    /* any memory; NULL sends zeros */
    size_t len;        /* bytes */
    uint32_t hz;       /* up to LCD_SPI_MAX_HZ */
    uint16_t delay_us; /* after the transfer, before CS changes */
    bool cs_change;    /* release CS before the next transfer */
} lcd_raw_xfer_t;

typedef struct {
    uint8_t mode;   /* SPI mode 0..3 */
    bool lsb_first;
    bool no_cs;     /* leave the panel's CS released */
    bool dc;        /* the panel's D/C line: true data, false a command */
} lcd_raw_cfg_t;

/* Send `n` transfers as one message, CS held from the first to the last.
 * Waits until they are out. The caller keeps other drawing off the bus:
 * use display_hal_raw_transfer(). */
esp_err_t lcd_raw_transfer(const lcd_raw_cfg_t *cfg, const lcd_raw_xfer_t *x, size_t n);

#ifdef __cplusplus
}
#endif

#endif
