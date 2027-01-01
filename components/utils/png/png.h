#ifndef MACJR_PNG_H
#define MACJR_PNG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Largest width decoded; rows are buffered, the whole image never is. */
#define PNG_MAX_WIDTH 2048

/* Called once, after the header: image size. Return false to stop. */
typedef bool (*png_header_cb_t)(void *ctx, uint32_t width, uint32_t height);

/* Called for every row, top to bottom: `rgb` is width * 3 bytes (R, G, B).
 * Transparent pixels are blended onto black. */
typedef void (*png_row_cb_t)(void *ctx, uint32_t y, const uint8_t *rgb);

/* Decode the PNG file at `path`. Handles all standard color types and bit
 * depths, palettes and palette transparency; not interlaced (Adam7) images.
 * Returns ESP_ERR_NOT_FOUND if the file can't be opened,
 * ESP_ERR_NOT_SUPPORTED for interlaced or too-wide images, ESP_ERR_INVALID_RESPONSE
 * for a damaged file. */
esp_err_t png_decode_file(const char *path, png_header_cb_t on_header, png_row_cb_t on_row, void *ctx);

/* Decode the baseline JPEG file at `path`, using the same header/row callbacks
 * as png_decode_file (one on_header, then on_row top to bottom, `rgb` =
 * width * 3 bytes). Large images are down-scaled by a power of two during
 * decode so the result is near the screen size. Built on the ESP32-S3 ROM's
 * TJpgDec; baseline only (no progressive JPEG). Returns ESP_ERR_NOT_FOUND if
 * the file can't be opened, ESP_ERR_NO_MEM, ESP_ERR_NOT_SUPPORTED for a
 * progressive/too-wide image, or ESP_ERR_INVALID_RESPONSE for a damaged file. */
esp_err_t jpeg_decode_file(const char *path, png_header_cb_t on_header, png_row_cb_t on_row, void *ctx);

/* The same for a JPEG in memory, `len` bytes at `data`: also a camera's
 * picture (MJPEG), which may come without its Huffman tables. */
esp_err_t jpeg_decode_mem(const uint8_t *data, size_t len, png_header_cb_t on_header, png_row_cb_t on_row, void *ctx);

/* Write `rgb` (width * height pixels of R, G, B, rows packed) as an
 * uncompressed PNG file at `path`. ESP_ERR_NOT_FOUND if the file can't be
 * created, ESP_FAIL if writing failed (the file is removed). */
esp_err_t png_write_file(const char *path, uint32_t width, uint32_t height, const uint8_t *rgb);

#ifdef __cplusplus
}
#endif

#endif
