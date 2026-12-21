/*
 * macjr_hal_display_t implementation backed by lcd.c's ST7789 SPI driver.
 * Buffers cell/glyph draws into a persistent row window so a full-screen
 * refresh costs a handful of SPI transfers instead of one per cell, and
 * keeps two such windows so the next one is drawn while DMA sends the last.
 */
#include "display_hal.h"
#include "lcd.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static const char *TAG = "tty_hal";

static inline uint16_t to565(uint32_t rgb888)
{
    return rgb_to_565((rgb888 >> 16) & 0xFF, (rgb888 >> 8) & 0xFF, rgb888 & 0xFF);
}

/*
 * The console draws a row of text at a time. Doing one malloc + one blocking
 * SPI transfer per call made a full refresh slow. Instead, accumulate
 * rows of pixels into a single persistent DMA buffer and only hit the SPI
 * bus when a call no longer fits the buffered window (or at end_frame).
 *
 * The window is double-buffered: flush_row() only queues the transfer and
 * switches to the other buffer, so drawing the next window overlaps with
 * sending this one. A buffer is reused only after its last transfer is done.
 *
 * The panel can't be read back, so whatever goes to it is also kept in
 * s_shadow, a copy of the screen in PSRAM, for screenshots.
 */
#define ROW_BUF_CAP LCD_BUF_LINES /* px tall: the bus's largest transfer */

static uint16_t *s_bufs[2];      /* both the same buffer if the second didn't fit */
static uint32_t s_buf_ticket[2]; /* lcd_wait() ticket of each buffer's last transfer */
static int s_cur;                /* buffer being drawn into */
static uint16_t *s_row_buf;      /* s_bufs[s_cur] */
static int s_row_y0 = -1; /* top y of the buffered window, -1 = empty */
static int s_row_h = 0;   /* valid rows currently held in s_row_buf */
static uint16_t *s_shadow; /* the whole screen as sent, NULL if it didn't fit */

/*
 * Pixels written in the current window, per buffered row: [x0, x1), empty
 * when x0 >= x1. The buffer is reused between windows without clearing, so
 * only these spans hold valid pixels; anything else is stale data from an
 * earlier window and must never reach the panel. ensure_row() keeps each
 * span gap-free.
 */
static int16_t s_dirty_x0[ROW_BUF_CAP];
static int16_t s_dirty_x1[ROW_BUF_CAP];

/*
 * The panel, its one SPI bus and the window state above are a single shared
 * resource with no reentrancy: the console (the tty's flush, on the program's
 * or the monitor's task) and a program that draws on the HAL itself (life,
 * the image viewer, on its own task) all reach them. Two tasks building
 * windows or queueing transfers at once would scramble the window and the
 * lcd.c transfer counters, leaving lcd_wait() blocked forever on a completion
 * that never comes -- which hangs both the drawer AND the monitor, and parks
 * the drawer in eBlocked where the kernel's F+Cx force-kill won't touch it.
 *
 * So a whole frame (the draws up to end_frame) is one critical section, held
 * on a binary semaphore. The first draw of a frame takes it and end_frame
 * gives it back; nested draws on the same task pass straight through. It is a
 * semaphore and not a mutex on purpose: if the kernel force-deletes a task
 * mid-frame, macjr_display_abandon() hands the lock back on the dead task's
 * behalf (a mutex may only be released by its holder) and drops the half-built
 * window, so the next drawer -- the monitor -- always gets in.
 */
static SemaphoreHandle_t s_draw_sem;
static portMUX_TYPE s_owner_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile TaskHandle_t s_draw_owner;
static macjr_hal_display_t s_hal; /* .frames is counted under the draw lock */

static void draw_begin(void)
{
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL(&s_owner_mux);
    bool mine = s_draw_owner == me;
    taskEXIT_CRITICAL(&s_owner_mux);
    if (mine || !s_draw_sem) {
        return; /* already in a frame on this task (or before init) */
    }
    xSemaphoreTake(s_draw_sem, portMAX_DELAY);
    taskENTER_CRITICAL(&s_owner_mux);
    s_draw_owner = me;
    s_hal.frames++;
    taskEXIT_CRITICAL(&s_owner_mux);
}

static void draw_end(void)
{
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL(&s_owner_mux);
    bool mine = s_draw_owner == me;
    if (mine) {
        s_draw_owner = NULL;
    }
    taskEXIT_CRITICAL(&s_owner_mux);
    if (mine && s_draw_sem) {
        xSemaphoreGive(s_draw_sem);
    }
}

/* Kernel only: a task holding the draw lock was just deleted (force-kill).
 * Discard its half-built window and release the lock in its place, so other
 * drawers -- above all the monitor -- are not shut out. A no-op if the task
 * did not hold it. The TaskHandle is used only as an identity to compare;
 * it is never dereferenced, so a since-deleted task is fine. */
void macjr_display_abandon(void *task)
{
    taskENTER_CRITICAL(&s_owner_mux);
    bool mine = s_draw_owner == (TaskHandle_t)task;
    if (mine) {
        s_draw_owner = NULL;
        s_row_y0 = -1; /* drop the partial window; never send its stale rows */
        s_row_h = 0;
        s_hal.frames++; /* the panel has only part of that frame */
    }
    taskEXIT_CRITICAL(&s_owner_mux);
    if (mine && s_draw_sem) {
        xSemaphoreGive(s_draw_sem);
    }
}

/* Send the dirty spans: runs of fully written rows go out as one transfer
 * (the common console case), partial rows one segment at a time. */
static void flush_row(macjr_hal_display_t *d)
{
    if (s_row_y0 < 0) {
        return;
    }
    for (int r = 0; s_shadow && r < s_row_h; r++) {
        if (s_dirty_x0[r] < s_dirty_x1[r]) {
            size_t row = (size_t)r * (size_t)d->width_px + s_dirty_x0[r];
            size_t screen = (size_t)(s_row_y0 + r) * (size_t)d->width_px + s_dirty_x0[r];
            memcpy(&s_shadow[screen], &s_row_buf[row], (size_t)(s_dirty_x1[r] - s_dirty_x0[r]) * sizeof(uint16_t));
        }
    }
    int run = -1; /* first row of the pending full-width run */
    uint32_t ticket = 0;
    bool sent = false;
    for (int r = 0; r <= s_row_h; r++) {
        bool full = r < s_row_h && s_dirty_x0[r] == 0 && s_dirty_x1[r] == d->width_px;
        if (full) {
            if (run < 0) {
                run = r;
            }
            continue;
        }
        if (run >= 0) {
            ticket = lcd_blit_async(0, s_row_y0 + run, d->width_px, s_row_y0 + r,
                                    &s_row_buf[(size_t)run * (size_t)d->width_px]);
            sent = true;
            run = -1;
        }
        if (r < s_row_h && s_dirty_x0[r] < s_dirty_x1[r]) {
            ticket = lcd_blit_async(s_dirty_x0[r], s_row_y0 + r, s_dirty_x1[r], s_row_y0 + r + 1,
                                    &s_row_buf[(size_t)r * (size_t)d->width_px + s_dirty_x0[r]]);
            sent = true;
        }
    }
    if (sent) {
        /* Leave this buffer to DMA and draw on in the other one, once the
         * transfer that last read it is done. */
        s_buf_ticket[s_cur] = ticket;
        s_cur ^= 1;
        s_row_buf = s_bufs[s_cur];
        lcd_wait(s_bufs[0] == s_bufs[1] ? ticket : s_buf_ticket[s_cur]);
    }
    s_row_y0 = -1;
    s_row_h = 0;
}

static void hal_begin_frame(macjr_hal_display_t *d)
{
    (void)d;
    draw_begin();
}

static void hal_end_frame(macjr_hal_display_t *d)
{
    flush_row(d);
    draw_end();
}

/* Would writing [x0, x1) on buffered row r leave unwritten pixels between it
 * and that row's existing span? */
static bool leaves_gap(int r, int x0, int x1)
{
    return s_dirty_x0[r] < s_dirty_x1[r] && (x0 > s_dirty_x1[r] || x1 < s_dirty_x0[r]);
}

/*
 * Make sure the on-screen part of rect (x, y, w, h) is in the buffer and
 * mark it written, flushing/restarting the window if the rect doesn't fit
 * or would split a row's span. Returns false if nothing is on screen.
 */
static bool ensure_row(macjr_hal_display_t *d, int x, int y, int w, int h)
{
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w > d->width_px ? d->width_px : x + w;
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h > d->height_px ? d->height_px : y + h;
    if (x0 >= x1 || y0 >= y1) {
        return false;
    }

    bool fits = s_row_y0 >= 0 && y0 >= s_row_y0 && y1 <= s_row_y0 + ROW_BUF_CAP;
    for (int yy = y0; fits && yy < y1; yy++) {
        int r = yy - s_row_y0;
        fits = r >= s_row_h || !leaves_gap(r, x0, x1);
    }
    if (!fits) {
        flush_row(d);
        s_row_y0 = y0;
    }

    int rel = y1 - s_row_y0;
    for (int r = s_row_h; r < rel; r++) {
        s_dirty_x0[r] = 0;
        s_dirty_x1[r] = 0;
    }
    if (rel > s_row_h) {
        s_row_h = rel;
    }
    for (int r = y0 - s_row_y0; r < rel; r++) {
        if (s_dirty_x0[r] >= s_dirty_x1[r]) {
            s_dirty_x0[r] = x0;
            s_dirty_x1[r] = x1;
        } else {
            if (x0 < s_dirty_x0[r]) s_dirty_x0[r] = x0;
            if (x1 > s_dirty_x1[r]) s_dirty_x1[r] = x1;
        }
    }
    return true;
}

/* Fill a solid rectangle. */
static void fill_band(macjr_hal_display_t *d, int x, int y, int w, int h, uint32_t rgb888)
{
    if (!ensure_row(d, x, y, w, h)) {
        return;
    }
    uint16_t c = to565(rgb888);
    int width = d->width_px;
    int x0 = x < 0 ? 0 : x, x1 = x + w > width ? width : x + w;
    int y0 = y < 0 ? 0 : y, y1 = y + h > d->height_px ? d->height_px : y + h;
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *out = &s_row_buf[(size_t)(yy - s_row_y0) * (size_t)width + x0];
        for (int n = x1 - x0; n > 0; n--) {
            *out++ = c;
        }
    }
}

/* Expand a 1-bpp glyph mask (MSB = leftmost) into RGB565 in the row buffer. */
static void blit_band(macjr_hal_display_t *d, int x, int y, int w, int h, int row_bytes,
                      const uint8_t *bitmap, uint32_t fg_rgb888, uint32_t bg_rgb888)
{
    if (!ensure_row(d, x, y, w, h)) {
        return;
    }
    uint16_t fg = to565(fg_rgb888);
    uint16_t bg = to565(bg_rgb888);
    int width = d->width_px;
    int x0 = x < 0 ? 0 : x, x1 = x + w > width ? width : x + w;
    int y0 = y < 0 ? 0 : y, y1 = y + h > d->height_px ? d->height_px : y + h;
    for (int yy = y0; yy < y1; yy++) {
        const uint8_t *line = bitmap + (size_t)(yy - y) * row_bytes;
        uint16_t *out = &s_row_buf[(size_t)(yy - s_row_y0) * (size_t)width + x0];
        for (int col = x0 - x; col < x1 - x; col++) {
            *out++ = (line[col >> 3] & (0x80u >> (col & 7))) ? fg : bg;
        }
    }
}

/* Convert packed RGB888 pixels into RGB565 in the row buffer. */
static void rgb_band(macjr_hal_display_t *d, int x, int y, int w, int h, const uint8_t *rgb)
{
    if (!ensure_row(d, x, y, w, h)) {
        return;
    }
    for (int row = 0; row < h; row++) {
        int yy = y + row;
        if (yy < 0 || yy >= d->height_px) {
            continue;
        }
        const uint8_t *src = rgb + (size_t)row * w * 3;
        uint16_t *out = &s_row_buf[(size_t)(yy - s_row_y0) * (size_t)d->width_px];
        for (int col = 0; col < w; col++, src += 3) {
            int xx = x + col;
            if (xx < 0 || xx >= d->width_px) {
                continue;
            }
            out[xx] = rgb_to_565(src[0], src[1], src[2]);
        }
    }
}

/* The row buffer holds ROW_BUF_CAP rows, so taller draws go in bands. */
static void hal_fill_rect(macjr_hal_display_t *d, int x, int y, int w, int h, uint32_t rgb888)
{
    draw_begin(); /* first draw of a frame claims the panel; end_frame frees it */
    for (int done = 0; done < h; done += ROW_BUF_CAP) {
        int bh = h - done < ROW_BUF_CAP ? h - done : ROW_BUF_CAP;
        fill_band(d, x, y + done, w, bh, rgb888);
    }
}

static void hal_blit_1bpp(macjr_hal_display_t *d, int x, int y, int w, int h, int row_bytes,
                          const uint8_t *bitmap, uint32_t fg_rgb888, uint32_t bg_rgb888)
{
    draw_begin();
    for (int done = 0; done < h; done += ROW_BUF_CAP) {
        int bh = h - done < ROW_BUF_CAP ? h - done : ROW_BUF_CAP;
        blit_band(d, x, y + done, w, bh, row_bytes, bitmap + (size_t)done * row_bytes, fg_rgb888,
                  bg_rgb888);
    }
}

static void hal_blit_rgb888(macjr_hal_display_t *d, int x, int y, int w, int h, const uint8_t *rgb)
{
    draw_begin();
    for (int done = 0; done < h; done += ROW_BUF_CAP) {
        int bh = h - done < ROW_BUF_CAP ? h - done : ROW_BUF_CAP;
        rgb_band(d, x, y + done, w, bh, rgb + (size_t)done * w * 3);
    }
}

/* A run of 8x16 glyphs, the console's way to draw text: the window is set up
 * once for the whole run, and pixels are written two at a time, looked up by
 * two bits of the glyph. */
static void hal_blit_glyphs(macjr_hal_display_t *d, int x, int y, int n, const macjr_hal_glyph_t *glyphs)
{
    int width = d->width_px;
    if (n <= 0) {
        return;
    }
    if ((x & 1) || x < 0 || x + n * 8 > width || y < 0 || y + 16 > d->height_px) {
        for (int i = 0; i < n; i++) { /* cut by an edge, or pairs not word-aligned */
            hal_blit_1bpp(d, x + i * 8, y, 8, 16, 1, glyphs[i].bitmap, glyphs[i].fg_rgb888, glyphs[i].bg_rgb888);
        }
        return;
    }
    draw_begin();
    ensure_row(d, x, y, n * 8, 16);
    uint32_t *top = (uint32_t *)(void *)&s_row_buf[(size_t)(y - s_row_y0) * (size_t)width + x];
    size_t stride = (size_t)width / 2; /* in pairs of pixels */
    uint32_t pair[4] = {0};            /* by two bits, the left pixel's the high one */
    for (int i = 0; i < n; i++, top += 4) {
        const macjr_hal_glyph_t *g = &glyphs[i];
        if (i == 0 || g->fg_rgb888 != g[-1].fg_rgb888 || g->bg_rgb888 != g[-1].bg_rgb888) {
            uint32_t fg = to565(g->fg_rgb888), bg = to565(g->bg_rgb888);
            pair[0] = bg | bg << 16; /* the left pixel comes first in memory: the low half */
            pair[1] = bg | fg << 16;
            pair[2] = fg | bg << 16;
            pair[3] = fg | fg << 16;
        }
        uint32_t *out = top;
        for (int row = 0; row < 16; row++, out += stride) {
            uint32_t bits = g->bitmap[row];
            out[0] = pair[bits >> 6];
            out[1] = pair[(bits >> 4) & 3];
            out[2] = pair[(bits >> 2) & 3];
            out[3] = pair[bits & 3];
        }
    }
}

/* From the panel's byte-swapped RGB565, low bits filled from the high ones
 * so that white stays 255. */
static void hal_read_rgb888(macjr_hal_display_t *d, uint8_t *rgb)
{
    size_t n = (size_t)d->width_px * (size_t)d->height_px;
    for (size_t i = 0; i < n; i++) {
        uint16_t v = __builtin_bswap16(s_shadow[i]);
        uint8_t r = v >> 11, g = (v >> 5) & 0x3F, b = v & 0x1F;
        *rgb++ = (uint8_t)(r << 3 | r >> 2);
        *rgb++ = (uint8_t)(g << 2 | g >> 4);
        *rgb++ = (uint8_t)(b << 3 | b >> 2);
    }
}

/* Bring up the LCD panel and a DMA-capable row buffer, then wire up the
 * macjr_hal_display_t entry points above. See display_hal.h for ownership. */
macjr_hal_display_t *display_hal_init(void)
{
    if (lcd_init() != ESP_OK) {
        ESP_LOGE(TAG, "lcd_init failed");
        return NULL;
    }

    s_draw_sem = xSemaphoreCreateBinary();
    if (!s_draw_sem) {
        ESP_LOGE(TAG, "failed to create the draw lock");
        return NULL;
    }
    xSemaphoreGive(s_draw_sem); /* starts free */

    size_t buf_size = (size_t)LCD_H_RES * ROW_BUF_CAP * sizeof(uint16_t);
    s_bufs[0] = heap_caps_malloc(buf_size, MALLOC_CAP_DMA);
    if (!s_bufs[0]) {
        ESP_LOGE(TAG, "failed to allocate row buffer");
        return NULL;
    }
    s_bufs[1] = heap_caps_malloc(buf_size, MALLOC_CAP_DMA);
    if (!s_bufs[1]) {
        ESP_LOGW(TAG, "no room for a second row buffer, drawing and sending in turn");
        s_bufs[1] = s_bufs[0];
    }
    s_row_buf = s_bufs[0];
    s_shadow = heap_caps_calloc((size_t)LCD_H_RES * LCD_V_RES, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!s_shadow) {
        ESP_LOGW(TAG, "no room for a copy of the screen: no screenshots");
    }

    s_hal.ctx = NULL;
    s_hal.width_px = LCD_H_RES;
    s_hal.height_px = LCD_V_RES;
    s_hal.begin_frame = hal_begin_frame;
    s_hal.end_frame = hal_end_frame;
    s_hal.fill_rect = hal_fill_rect;
    s_hal.blit_1bpp_mask = hal_blit_1bpp;
    s_hal.blit_rgb888 = hal_blit_rgb888;
    s_hal.blit_glyphs = hal_blit_glyphs;
    s_hal.read_rgb888 = s_shadow ? hal_read_rgb888 : NULL;
    return &s_hal;
}
