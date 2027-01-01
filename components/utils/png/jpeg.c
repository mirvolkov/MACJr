/*
 * Baseline JPEG decoder, presenting the same streaming header/row callbacks as
 * png.c so the image viewer can share one drawing path. It wraps the TJpgDec
 * decompressor that lives in the ESP32-S3 ROM (jd_prepare / jd_decomp, built
 * with JD_FORMAT 0 = RGB888), so it costs no extra code or dependency, the way
 * png.c uses the ROM's zlib inflater.
 *
 * TJpgDec hands back pixels in MCU rectangles, left to right then top to
 * bottom. We gather one MCU-row-tall band (full width) and, once the band is
 * complete, emit its scanlines through on_row -- so the caller still sees rows
 * top to bottom. Oversized images are down-scaled by a power of two during
 * decode (TJpgDec's own feature) so the result lands near the 320x240 screen.
 *
 * A JPEG in memory is read the same way. A camera's (MJPEG) usually leaves
 * the Huffman tables out, everybody being supposed to know the standard
 * ones: they are put in front of its picture data as it is read.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "png.h" /* png_header_cb_t / png_row_cb_t */
#include "rom/tjpgd.h"

/* The board's panel. Decoding below this wastes nothing the viewer can show;
 * the viewer does the final (small) nearest-neighbor fit. */
#define SCREEN_W 320
#define SCREEN_H 240

#define FILE_BUF 16384  /* one large SD read per refill, as in png.c */
#define POOL_SIZE 8192  /* TJpgDec work pool: tables + IDCT + MCU buffers */
#define MCU_MAX_H 16    /* tallest MCU output row (2 blocks, no descale) */

/* The standard Huffman tables (ITU-T T.81, K.3) as a DHT segment */
static const uint8_t s_std_dht[] = {
  0xFF, 0xC4, 0x01, 0xA2, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
  0x0B, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00,
  0x01, 0x7D, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51,
  0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52,
  0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26,
  0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47,
  0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67,
  0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87,
  0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5,
  0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3,
  0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA,
  0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6,
  0xF7, 0xF8, 0xF9, 0xFA, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
  0x0B, 0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01,
  0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07,
  0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33,
  0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19,
  0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46,
  0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66,
  0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85,
  0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3,
  0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA,
  0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8,
  0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6,
  0xF7, 0xF8, 0xF9, 0xFA,
};

typedef struct {
  const uint8_t *data;
  size_t len;
} piece_t;

typedef struct {
  FILE *f;          /* the file, or NULL: */
  piece_t piece[3]; /* the JPEG in memory, in order */
  int at;           /* the piece being read */
  png_row_cb_t on_row;
  void *ctx;
  uint32_t out_w, out_h; /* reported (possibly down-scaled) size */
  uint8_t *band;         /* out_w * MCU_MAX_H * 3 */
  int band_top;          /* output y of the band's top row, -1 = none */
  int band_h;
} jctx_t;

/* TJpgDec input: fill `buff` with up to `n` bytes, or skip `n` when buff==NULL. */
static UINT in_func(JDEC *jd, BYTE *buff, UINT n) {
  jctx_t *j = jd->device;
  if (!j->f) {
    UINT done = 0;
    while (done < n && j->at < 3) {
      piece_t *p = &j->piece[j->at];
      size_t k = p->len < n - done ? p->len : n - done;
      if (buff && k) {
        memcpy(buff + done, p->data, k);
      }
      p->data += k;
      p->len -= k;
      done += (UINT)k;
      if (p->len == 0) {
        j->at++;
      }
    }
    return done;
  }
  if (buff) {
    return (UINT)fread(buff, 1, n, j->f);
  }
  return fseek(j->f, (long)n, SEEK_CUR) == 0 ? n : 0;
}

static void emit_band(jctx_t *j) {
  if (j->band_top < 0) {
    return;
  }
  for (int r = 0; r < j->band_h; r++) {
    uint32_t y = (uint32_t)(j->band_top + r);
    if (y >= j->out_h) {
      break;
    }
    j->on_row(j->ctx, y, j->band + (size_t)r * j->out_w * 3);
  }
  j->band_top = -1;
}

/* TJpgDec output: one MCU block of RGB888 at `rect` (coords inclusive). */
static UINT out_func(JDEC *jd, void *bitmap, JRECT *rect) {
  jctx_t *j = jd->device;
  int top = rect->top, left = rect->left;
  int bw = rect->right - rect->left + 1;
  int rh = rect->bottom - rect->top + 1;

  if (top != j->band_top) {
    emit_band(j); /* the previous MCU-row is complete */
    j->band_top = top;
    j->band_h = rh;
  }
  if (left < (int)j->out_w) {
    int w = left + bw > (int)j->out_w ? (int)j->out_w - left : bw;
    const uint8_t *src = bitmap;
    for (int r = 0; r < rh && r < MCU_MAX_H; r++) {
      memcpy(j->band + ((size_t)r * j->out_w + left) * 3, src + (size_t)r * bw * 3, (size_t)w * 3);
    }
  }
  return 1; /* keep going */
}

/* Decode what `j` (its input set) gives. */
static esp_err_t decode(jctx_t *j, png_header_cb_t on_header, png_row_cb_t on_row, void *ctx) {
  void *pool = malloc(POOL_SIZE);
  if (!pool) {
    return ESP_ERR_NO_MEM;
  }
  j->on_row = on_row;
  j->ctx = ctx;
  j->band_top = -1;

  esp_err_t ret;
  JDEC jd;
  JRESULT r = jd_prepare(&jd, in_func, pool, POOL_SIZE, j);
  if (r != JDR_OK) {
    ret = r == JDR_FMT3 ? ESP_ERR_NOT_SUPPORTED : (r == JDR_MEM1 || r == JDR_MEM2) ? ESP_ERR_NO_MEM
                                                                                   : ESP_ERR_INVALID_RESPONSE;
    goto done;
  }

  /* Down-scale by a power of two while the result still covers the screen. */
  BYTE scale = 0;
  while (scale < 3 && (jd.width >> (scale + 1)) >= SCREEN_W && (jd.height >> (scale + 1)) >= SCREEN_H) {
    scale++;
  }
  j->out_w = jd.width >> scale;
  j->out_h = jd.height >> scale;
  if (j->out_w == 0 || j->out_h == 0) {
    ret = ESP_ERR_INVALID_RESPONSE;
    goto done;
  }

  if (!on_header(ctx, j->out_w, j->out_h)) {
    ret = ESP_OK; /* caller declined (e.g. out of memory for its own buffer) */
    goto done;
  }

  j->band = malloc((size_t)j->out_w * MCU_MAX_H * 3);
  if (!j->band) {
    ret = ESP_ERR_NO_MEM;
    goto done;
  }

  r = jd_decomp(&jd, out_func, scale);
  emit_band(j); /* flush the last band */
  ret = r == JDR_OK ? ESP_OK : ESP_ERR_INVALID_RESPONSE;

done:
  free(j->band);
  free(pool);
  return ret;
}

esp_err_t jpeg_decode_file(const char *path, png_header_cb_t on_header, png_row_cb_t on_row, void *ctx) {
  jctx_t j = {.f = fopen(path, "rb")};
  if (!j.f) {
    return ESP_ERR_NOT_FOUND;
  }
  setvbuf(j.f, NULL, _IOFBF, FILE_BUF);
  esp_err_t ret = decode(&j, on_header, on_row, ctx);
  fclose(j.f);
  return ret;
}

esp_err_t jpeg_decode_mem(const uint8_t *data, size_t len, png_header_cb_t on_header, png_row_cb_t on_row, void *ctx) {
  /* the segments up to the picture data (SOS): is there a DHT? */
  size_t sos = 2;
  bool dht = false;
  if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) {
    return ESP_ERR_INVALID_RESPONSE;
  }
  for (;;) {
    if (sos + 4 > len || data[sos] != 0xFF) {
      return ESP_ERR_INVALID_RESPONSE;
    }
    uint8_t marker = data[sos + 1];
    if (marker == 0xFF) { /* fill */
      sos++;
      continue;
    }
    if (marker == 0xDA) {
      break;
    }
    dht = dht || marker == 0xC4;
    sos += 2 + (size_t)(data[sos + 2] << 8 | data[sos + 3]);
  }
  jctx_t j = {
    .piece = {{data, sos}, {s_std_dht, dht ? 0 : sizeof(s_std_dht)}, {data + sos, len - sos}},
  };
  return decode(&j, on_header, on_row, ctx);
}
