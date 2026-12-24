/*
 * Hardware abstraction: your TFT driver implements this.
 * The TTY/console stack only calls these entry points (Linux "fbdev" / DRM KMS analog).
 */
#ifndef MACJR_HAL_DISPLAY_H
#define MACJR_HAL_DISPLAY_H

#include <stddef.h>
#include <stdint.h>

typedef struct macjr_hal_display macjr_hal_display_t;

/* One character for blit_glyphs: an 8x16 bitmap (a byte per row, MSB is the
 * leftmost pixel) and its colors. */
typedef struct {
  const uint8_t *bitmap;
  uint32_t fg_rgb888;
  uint32_t bg_rgb888;
} macjr_hal_glyph_t;

struct macjr_hal_display {
  void *ctx;
  int width_px;
  int height_px;

  /* Optional: tear control / lock panel bus between begin/end. */
  void (*begin_frame)(macjr_hal_display_t *d);
  void (*end_frame)(macjr_hal_display_t *d);

  void (*fill_rect)(macjr_hal_display_t *d, int x, int y, int w, int h, uint32_t rgb888);

  /*
   * Draw an w x h 1-bpp mask; each row is row_bytes bytes, MSB is leftmost pixel.
   * Pixels with bit=1 get fg, else bg (for opaque text background).
   */
  void (*blit_1bpp_mask)(macjr_hal_display_t *d, int x, int y, int w, int h, int row_bytes,
                         const uint8_t *bitmap, uint32_t fg_rgb888, uint32_t bg_rgb888);

  /* Optional: draw a w x h true-color image, 3 bytes per pixel (R, G, B),
   * rows packed (w * 3 bytes each). NULL if the panel can't do it. */
  void (*blit_rgb888)(macjr_hal_display_t *d, int x, int y, int w, int h, const uint8_t *rgb);

  /* Optional: copy what the panel shows into `rgb`, width_px * height_px
   * pixels of 3 bytes (R, G, B). NULL if the panel can't do it. */
  void (*read_rgb888)(macjr_hal_display_t *d, uint8_t *rgb);

  /* Optional: draw n glyphs side by side, the first one's top left corner
   * at (x, y): a run of text in one call. */
  void (*blit_glyphs)(macjr_hal_display_t *d, int x, int y, int n, const macjr_hal_glyph_t *glyphs);

  /* Goes up by one with every frame started, whoever draws it, and when a
   * frame is dropped half-way. The console compares it to tell whether the
   * panel still shows what it drew last. A HAL that doesn't count leaves it
   * at 0: the console then redraws every row written to. */
  uint32_t frames;

  /* Optional: draw a w x h true-color image of 32-bit pixels 0x00RRGGBB
   * (the top byte is ignored), rows packed (w pixels each). Cheaper than
   * blit_rgb888 where the pixels must be converted: the panel converts them
   * with the ESP32-S3's vector unit, 8 at a time, wherever a row's pixels
   * and their place in the panel's buffer are both 16-byte aligned (an
   * aligned buffer drawn at an x that is a multiple of 8). NULL if the
   * display can't do it. (Last in the struct: added later, so older
   * programs' layout of the fields above stays the same.) */
  void (*blit_xrgb8888)(macjr_hal_display_t *d, int x, int y, int w, int h, const uint32_t *px);
};

#endif
