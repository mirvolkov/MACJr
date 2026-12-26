#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "soc/spi_periph.h"
#include "lcd.h"

/*
 * Low-level ST7789 SPI panel driver: brings up SPI3 + the panel, and exposes
 * an asynchronous blit (lcd_blit_async) plus lcd_wait(): display_hal.c waits
 * for each transfer before it touches the row buffer again.
 */

// Pin definitions (ESP32-S3, ST7789)
#define ST7789_CS  1   // Chip select
#define ST7789_DC  45  // Data/Command
#define ST7789_SCK 47  // SPI clock
#define ST7789_SDA 21  // SPI data (MOSI)
#define ST7789_RST 14  // Reset (was GPIO35, an octal-PSRAM data line)

// Display / SPI configuration
#define LCD_HOST           SPI3_HOST
#define LCD_PIXEL_CLOCK_HZ LCD_SPI_MAX_HZ // 80 MHz
#define LCD_CMD_BITS       8
#define LCD_PARAM_BITS     8

// Frame rate control in normal mode: the chip's default, 0x0F, is 60 Hz
#define ST7789_FRCTRL2  0xC6
#define ST7789_FR_119HZ 0x00

static const char *TAG = "ST7789";

esp_lcd_panel_io_handle_t io_handle = NULL;
esp_lcd_panel_handle_t panel_handle = NULL;

// Signaled from the SPI "color transfer done" ISR; lets lcd_wait() block
// until the panel has finished reading a caller's buffer. Transfers complete
// in the order they were queued, so counting them is enough to tell which
// buffers are free again.
static SemaphoreHandle_t s_trans_done = NULL;
static uint32_t s_queued;             // transfers handed to the panel so far
static volatile uint32_t s_completed; // transfers the ISR has seen finish

static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    BaseType_t woken = pdFALSE;
    s_completed++;
    if (s_trans_done) {
        xSemaphoreGiveFromISR(s_trans_done, &woken);
    }
    return woken == pdTRUE;
}

// RGB888 -> RGB565. The ST7789 takes each pixel high byte first, but the
// little-endian buffer would send the low byte first, so swap here.
uint16_t rgb_to_565(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    return (uint16_t)((c << 8) | (c >> 8));
}

uint32_t lcd_blit_async(int x1, int y1, int x2, int y2, const void *buf)
{
    // Returns once the transfer is queued; the panel driver itself first
    // waits for the previous one to finish before sending the next window.
    esp_lcd_panel_draw_bitmap(panel_handle, x1, y1, x2, y2, buf);
    return ++s_queued;
}

void lcd_wait(uint32_t ticket)
{
    // The binary semaphore may fold several completions into one give, so
    // re-check the counter after every wake-up rather than counting gives.
    while ((int32_t)(s_completed - ticket) < 0) {
        xSemaphoreTake(s_trans_done, portMAX_DELAY);
    }
}

esp_err_t lcd_init(void)
{
    ESP_LOGI(TAG, "Initializing SPI3 bus at %d MHz", LCD_PIXEL_CLOCK_HZ / 1000000);
    ESP_LOGI(TAG, "Pins: CS=%d DC=%d SCK=%d SDA=%d RST=%d",
             ST7789_CS, ST7789_DC, ST7789_SCK, ST7789_SDA, ST7789_RST);

    s_trans_done = xSemaphoreCreateBinary();
    if (!s_trans_done) {
        ESP_LOGE(TAG, "failed to create trans-done semaphore");
        return ESP_ERR_NO_MEM;
    }

    spi_bus_config_t buscfg = {
        .mosi_io_num = ST7789_SDA,
        .miso_io_num = -1,
        .sclk_io_num = ST7789_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * LCD_BUF_LINES * sizeof(uint16_t),
        .flags = SPICOMMON_BUSFLAG_MASTER,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    ESP_LOGI(TAG, "Installing panel IO");
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = ST7789_CS,
        .dc_gpio_num = ST7789_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 10,
        .on_color_trans_done = on_color_trans_done,
        .user_ctx = NULL,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        .flags = {
            .dc_low_on_data = 0,
            .octal_mode = 0,
            .lsb_first = 0,
        },
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io_handle));

    ESP_LOGI(TAG, "Installing ST7789 panel driver");
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = ST7789_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));

    /* Refresh the panel as fast as it goes. Our writes are not in step with
       its refresh (no TE pin wired, and it doesn't answer reads of its scan
       line), so a change can be shown half done for one refresh: most visible
       on a list's selection bar. At 119 Hz that is 8 ms instead of 17. */
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io_handle, ST7789_FRCTRL2,
                                              (uint8_t[]){ ST7789_FR_119HZ }, 1));

    /* This ST7789 panel needs INVON to show true colors -- without it, black
       cells render white (and vice versa). */
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
    /* Landscape: swap the panel's native x/y axes (it's a portrait-native
       controller) to match LCD_H_RES/LCD_V_RES above. */
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_handle, true));
    /* Mirror the (post-swap) vertical axis to correct the panel's physical
       orientation in its enclosure. */
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_handle, false, true));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_handle, 0, 0));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    ESP_LOGI(TAG, "LCD ready: %dx%d @ %d MHz", LCD_H_RES, LCD_V_RES, LCD_PIXEL_CLOCK_HZ / 1000000);
    return ESP_OK;
}

/* ---- raw transfers (/dev/spi) -------------------------------------------- */

#define RAW_CHUNK 2048 /* the DMA buffer they go through, only while sending */

static spi_device_handle_t s_raw; /* on the panel's bus, without a CS of its own */
static lcd_raw_cfg_t s_raw_cfg;   /* what s_raw was made for */

static esp_err_t raw_device(const lcd_raw_cfg_t *cfg)
{
    if (s_raw && s_raw_cfg.mode == cfg->mode && s_raw_cfg.lsb_first == cfg->lsb_first) {
        return ESP_OK;
    }
    if (s_raw) {
        spi_bus_remove_device(s_raw);
        s_raw = NULL;
    }
    spi_device_interface_config_t dev = {
        .mode = cfg->mode,
        .clock_speed_hz = LCD_SPI_MAX_HZ, /* each transfer has its own */
        .spics_io_num = -1,
        /* half duplex: it only sends, and full duplex has a lower speed limit */
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY | (cfg->lsb_first ? SPI_DEVICE_TXBIT_LSBFIRST : 0),
        .queue_size = 1,
    };
    esp_err_t err = spi_bus_add_device(LCD_HOST, &dev, &s_raw);
    if (err == ESP_OK) {
        s_raw_cfg = *cfg;
    } else {
        s_raw = NULL;
    }
    return err;
}

esp_err_t lcd_raw_transfer(const lcd_raw_cfg_t *cfg, const lcd_raw_xfer_t *x, size_t n)
{
    esp_err_t err = raw_device(cfg);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t *buf = heap_caps_malloc(RAW_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    err = spi_device_acquire_bus(s_raw, portMAX_DELAY);
    if (err != ESP_OK) {
        free(buf);
        return err;
    }
    /* CS by hand, so it stays low across chunks; the panel's driver has the
     * pin on the SPI peripheral's CS0, where it goes back to below. D/C it
     * sets before every transfer of its own. */
    gpio_set_level(ST7789_CS, 1);
    gpio_set_direction(ST7789_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(ST7789_DC, cfg->dc);

    for (size_t i = 0; i < n && err == ESP_OK; i++) {
        if (!cfg->no_cs) {
            gpio_set_level(ST7789_CS, 0);
        }
        for (size_t at = 0; at < x[i].len && err == ESP_OK;) {
            size_t part = x[i].len - at < RAW_CHUNK ? x[i].len - at : RAW_CHUNK;
            if (x[i].tx) {
                memcpy(buf, (const uint8_t *)x[i].tx + at, part);
            } else {
                memset(buf, 0, part);
            }
            spi_transaction_t t = {
                .length = part * 8,
                .tx_buffer = buf,
                .override_freq_hz = x[i].hz,
            };
            err = spi_device_transmit(s_raw, &t);
            at += part;
        }
        if (x[i].delay_us) {
            esp_rom_delay_us(x[i].delay_us);
        }
        if (x[i].cs_change) {
            gpio_set_level(ST7789_CS, 1);
        }
    }

    gpio_set_level(ST7789_CS, 1);
    esp_rom_gpio_connect_out_signal(ST7789_CS, spi_periph_signal[LCD_HOST].spics_out[0], false, false);
    spi_device_release_bus(s_raw);
    free(buf);
    return err;
}
