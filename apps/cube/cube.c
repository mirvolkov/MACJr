/*
 * CUBE.ELF -- a flat-shaded 3D cube turning on the display, with no library
 * but the firmware's: the ESP32-S3's own hardware does the heavy parts.
 *
 *   FPU        rotation, perspective, back-face culling and Lambert light
 *              are single-precision float, which the LX7 core has in hardware.
 *   PIE SIMD   the S3's 128-bit vector unit fills every scanline span (and
 *              the background behind the cube): a q register holds 4 pixels of
 *              0x00RRGGBB and ee.vst.128.ip writes them a store at a time. В↑
 *              switches to a plain C loop to compare. The display HAL uses
 *              the unit too, converting the pixels to the panel's RGB565 8 at
 *              a time (blit_xrgb8888).
 *   DMA        the picture is drawn in bands of 16 whole rows, in internal
 *              SRAM, only the rows the cube covers (this frame's and the
 *              last); the HAL's SPI DMA sends each band to the panel while the
 *              next one is drawn.
 *
 * One of the agreed exceptions to console-only apps: it draws on the display
 * HAL (macjr_tty_display()), as LIFE and IMAGEVIEWER do, and fits whatever
 * size that display is (the panel, or a window of EXPLORER).
 *
 * The top line shows frames per second, the milliseconds a frame takes to
 * draw into the buffer and to send to the panel (the last second's average),
 * and the fill in use.
 *
 * Controls (MK-52 keys):
 *   Cx   exit             С/П  pause / run
 *   В↑   SIMD / C fill    + -  faster / slower turning
 */
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "keyboard.h"
#include "macjr.h"
#include "monitor.h"

#define BG_RGB   0x101830u /* the background: dark blue */
#define TEXT_RGB 0xc0c0c0u
#define TEXT_H   16        /* the status line on top: one row of 8x16 glyphs */
#define BAND     16        /* rows drawn at a time: the HAL's transfer height */
#define CAM_DIST 4.0f      /* the cube's centre from the eye, in half-edges */
#define FIT      0.92f     /* the cube's widest reach: this much of the half-size */
#define SPEED_DEF 6        /* turning speed, in steps of SPEED_STEP */
#define SPEED_MAX 20
#define SPEED_STEP 0.1f    /* radians per second */
#define PAUSED_MS 30

typedef struct {
  float x, y, z;
} vec3;

/* The cube's corners, and its faces: four corners each, in order around the
 * face (the scanline fill wants them so), and the face's outward normal --
 * for a cube of half-edge 1 also the face's centre. */
static const vec3 CORNERS[8] = {
    {-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
    {-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1},
};
static const struct {
  uint8_t v[4];
  vec3 n;
  uint32_t rgb;
} FACES[6] = {
    {{0, 3, 2, 1}, {0, 0, -1}, 0xe04040u}, /* red */
    {{4, 5, 6, 7}, {0, 0, 1}, 0x40c060u},  /* green */
    {{0, 4, 7, 3}, {-1, 0, 0}, 0x4070e0u}, /* blue */
    {{1, 2, 6, 5}, {1, 0, 0}, 0xe0c040u},  /* yellow */
    {{0, 1, 5, 4}, {0, -1, 0}, 0xc050d0u}, /* magenta */
    {{3, 7, 6, 2}, {0, 1, 0}, 0x40c8d0u},  /* cyan */
};

/* A fill colour: the 0x00RRGGBB pixel, and four of them in a row for the
 * vector unit (16 bytes, one q register). */
typedef struct {
  uint32_t pat[4] __attribute__((aligned(16)));
  uint32_t c;
} paint_t;

static bool s_simd = true;

static inline float minf(float a, float b) { return a < b ? a : b; }
static inline float maxf(float a, float b) { return a > b ? a : b; }

static void paint_make(paint_t *p, uint32_t rgb) {
  p->c = rgb;
  for (int i = 0; i < 4; i++) {
    p->pat[i] = rgb;
  }
}

/* `blocks` times 16 pixels (64 bytes) of `pat` to `dst`, 16-byte aligned:
 * one load, then four 128-bit stores a pass. One asm statement: the compiler
 * knows nothing of the q registers, so nothing of its own can come between. */
static inline void pie_fill16(uint32_t *dst, const uint32_t *pat, uint32_t blocks) {
  __asm__ volatile("ee.vld.128.ip q0, %[pat], 0\n"
                   "1:\n"
                   "ee.vst.128.ip q0, %[dst], 16\n"
                   "ee.vst.128.ip q0, %[dst], 16\n"
                   "ee.vst.128.ip q0, %[dst], 16\n"
                   "ee.vst.128.ip q0, %[dst], 16\n"
                   "addi %[n], %[n], -1\n"
                   "bnez %[n], 1b\n"
                   : [dst] "+r"(dst), [pat] "+r"(pat), [n] "+r"(blocks)
                   :
                   : "memory");
}

/* n pixels of colour `p` from `dst` on. */
static void span(uint32_t *dst, int n, const paint_t *p) {
  if (!s_simd) {
    for (; n > 0; n--) {
      *dst++ = p->c;
    }
    return;
  }
  for (; n > 0 && ((uintptr_t)dst & 15); n--) {
    *dst++ = p->c;
  }
  if (n >= 16) {
    uint32_t blocks = (uint32_t)n / 16;
    pie_fill16(dst, p->pat, blocks);
    dst += blocks * 16;
    n -= (int)blocks * 16;
  }
  for (; n > 0; n--) {
    *dst++ = p->c;
  }
}

/* The frame being drawn: a packed rw x rh buffer of 0x00RRGGBB pixels for
 * the rectangle at (rx, ry) of the display. */
typedef struct {
  uint32_t *buf;
  int rx, ry, rw, rh;
} frame_t;

/* Fill the convex polygon pts[0..n) (display coordinates), clipped to the
 * frame. A pixel is in if its centre is: on an edge two faces share, each
 * pixel goes to exactly one of them, so there are no gaps or overlaps. */
static void fill_poly(const frame_t *f, const float (*pts)[2], int n, const paint_t *p) {
  float ymin = pts[0][1], ymax = pts[0][1];
  for (int i = 1; i < n; i++) {
    ymin = minf(ymin, pts[i][1]);
    ymax = maxf(ymax, pts[i][1]);
  }
  int y0 = (int)ceilf(ymin - 0.5f), y1 = (int)ceilf(ymax - 0.5f);
  if (y0 < f->ry) {
    y0 = f->ry;
  }
  if (y1 > f->ry + f->rh) {
    y1 = f->ry + f->rh;
  }
  for (int y = y0; y < y1; y++) {
    float yc = (float)y + 0.5f, xl = 1e9f, xr = -1e9f;
    for (int i = 0; i < n; i++) {
      const float *a = pts[i], *b = pts[(i + 1) % n];
      if ((a[1] <= yc) == (b[1] <= yc)) {
        continue; /* the edge doesn't cross this row */
      }
      float x = a[0] + (yc - a[1]) * (b[0] - a[0]) / (b[1] - a[1]);
      xl = minf(xl, x);
      xr = maxf(xr, x);
    }
    if (xl > xr) {
      continue;
    }
    int x0 = (int)ceilf(xl - 0.5f), x1 = (int)ceilf(xr - 0.5f);
    if (x0 < f->rx) {
      x0 = f->rx;
    }
    if (x1 > f->rx + f->rw) {
      x1 = f->rx + f->rw;
    }
    span(f->buf + (size_t)(y - f->ry) * f->rw + (x0 - f->rx), x1 - x0, p);
  }
}

static vec3 rotate(vec3 v, float sa, float ca, float sb, float cb, float sc, float cc) {
  vec3 r;
  /* about x by a */
  r.y = v.y * ca - v.z * sa;
  r.z = v.y * sa + v.z * ca;
  v.y = r.y;
  v.z = r.z;
  /* about y by b */
  r.x = v.x * cb + v.z * sb;
  r.z = -v.x * sb + v.z * cb;
  v.x = r.x;
  v.z = r.z;
  /* about z by c */
  r.x = v.x * cc - v.y * sc;
  r.y = v.x * sc + v.y * cc;
  r.z = v.z;
  return r;
}

/* The scene at angles (a, b, c): the faces that face the eye, as polygons
 * on the display with their lit colours, and the rows the cube covers,
 * [y0, y1). Made once a frame, drawn band by band. */
typedef struct {
  int nfaces;
  float pts[3][4][2]; /* a cube shows at most three faces */
  paint_t paint[3];
  int y0, y1;
} scene_t;

/* The cube is centred in the area (ax, ay, aw, ah) of a display h tall. */
static void scene_make(scene_t *s, float a, float b, float c, int ax, int ay, int aw, int ah, int h) {
  float sa = sinf(a), ca = cosf(a), sb = sinf(b), cb = cosf(b), sc = sinf(c), cc = cosf(c);
  /* the farthest a corner reaches on the display is sqrt(3) half-edges at
   * a depth of CAM_DIST - sqrt(3): scale so that fits the smaller side */
  float half = (float)(aw < ah ? aw : ah) * 0.5f;
  float focal = FIT * half * (CAM_DIST - 1.7320508f) / 1.7320508f;
  float cx = (float)ax + (float)aw * 0.5f, cy = (float)ay + (float)ah * 0.5f;
  /* the light comes from over the viewer's left shoulder */
  static const vec3 L = {-0.42f, 0.56f, -0.71f};
  float pts[8][2];
  float ymin = 1e9f, ymax = -1e9f;
  for (int i = 0; i < 8; i++) {
    vec3 v = rotate(CORNERS[i], sa, ca, sb, cb, sc, cc);
    float k = focal / (v.z + CAM_DIST);
    pts[i][0] = cx + v.x * k;
    pts[i][1] = cy - v.y * k;
    ymin = minf(ymin, pts[i][1]);
    ymax = maxf(ymax, pts[i][1]);
  }
  s->nfaces = 0;
  for (int i = 0; i < 6 && s->nfaces < 3; i++) {
    vec3 n = rotate(FACES[i].n, sa, ca, sb, cb, sc, cc);
    /* the face's centre is n itself, moved CAM_DIST away: it faces the eye
     * when the normal points back against the line of sight */
    if (n.x * n.x + n.y * n.y + n.z * (n.z + CAM_DIST) >= 0.0f) {
      continue;
    }
    float lit = n.x * L.x + n.y * L.y + n.z * L.z;
    float k = 0.22f + 0.78f * (lit > 0.0f ? lit : 0.0f);
    uint32_t rgb = FACES[i].rgb;
    uint32_t r = (uint32_t)((float)((rgb >> 16) & 0xff) * k);
    uint32_t g = (uint32_t)((float)((rgb >> 8) & 0xff) * k);
    uint32_t b = (uint32_t)((float)(rgb & 0xff) * k);
    paint_make(&s->paint[s->nfaces], (r << 16) | (g << 8) | b);
    for (int j = 0; j < 4; j++) {
      s->pts[s->nfaces][j][0] = pts[FACES[i].v[j]][0];
      s->pts[s->nfaces][j][1] = pts[FACES[i].v[j]][1];
    }
    s->nfaces++;
  }
  s->y0 = (int)floorf(ymin) - 1;
  s->y1 = (int)ceilf(ymax) + 2;
  s->y0 = s->y0 < ay ? ay : s->y0;
  s->y1 = s->y1 > h ? h : s->y1;
}

/* The part of the scene in frame `f`: the background, then the faces. */
static void scene_draw(const scene_t *s, const frame_t *f, const paint_t *bg) {
  span(f->buf, f->rw * f->rh, bg); /* the frame is one packed run */
  for (int i = 0; i < s->nfaces; i++) {
    fill_poly(f, (const float (*)[2])s->pts[i], 4, &s->paint[i]);
  }
}

/* Text into a packed line of pixels `w` wide and TEXT_H tall. */
static void text_line(uint32_t *line, int w, const char *str, const paint_t *bg) {
  span(line, w * TEXT_H, bg);
  for (int x = 0; *str && x + 8 <= w; str++, x += 8) {
    const uint8_t *g = macjr_font_builtin_8x16[(uint8_t)*str];
    for (int y = 0; y < TEXT_H; y++) {
      uint32_t *px = line + (size_t)y * w + x;
      for (int k = 0; k < 8; k++) {
        if (g[y] & (0x80u >> k)) {
          px[k] = TEXT_RGB;
        }
      }
    }
  }
}

/* Send rows [y, y + rows) from `px`: as they are where the display takes
 * 0x00RRGGBB pixels, else packed to RGB888 in place (each pixel moves down
 * to a lower address, so nothing is overwritten before it is read). */
static void send(macjr_hal_display_t *d, int y, int w, int rows, uint32_t *px) {
  if (d->blit_xrgb8888) {
    d->blit_xrgb8888(d, 0, y, w, rows, px);
    return;
  }
  uint8_t *out = (uint8_t *)px;
  for (int i = 0; i < w * rows; i++, out += 3) {
    uint32_t v = px[i];
    out[0] = (uint8_t)(v >> 16);
    out[1] = (uint8_t)(v >> 8);
    out[2] = (uint8_t)v;
  }
  d->blit_rgb888(d, 0, y, w, rows, (uint8_t *)px);
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  macjr_hal_display_t *d = macjr_tty_display(tty);
  if (!d || (!d->blit_xrgb8888 && !d->blit_rgb888)) {
    printf("CUBE needs the board's display\n");
    return 1;
  }
  int w = d->width_px, h = d->height_px;
  if (w < 32 || h < TEXT_H + 32) {
    printf("CUBE: display too small\n");
    return 1;
  }
  /* One band of BAND rows, in internal SRAM where the vector unit stores at
   * full speed (PSRAM would make the stores wait on the cache): the status
   * line and the cube are drawn a band at a time, and each band handed to
   * the display HAL, whose DMA sends it while the next one is drawn. */
  size_t band_size = (size_t)w * BAND * 4 + 16;
  void *raw = heap_caps_realloc(NULL, band_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!raw) {
    raw = malloc(band_size); /* PSRAM: slower, still right */
  }
  if (!raw) {
    printf("CUBE: no memory for the frame\n");
    return 1;
  }
  uint32_t *band = (uint32_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);

  int fd = open(KBD_DEV_PATH, O_RDONLY);
  if (fd >= 0) {
    fcntl(fd, F_SETFL, O_NONBLOCK);
  }

  paint_t bg;
  paint_make(&bg, BG_RGB);
  float a = 0.4f, b = 0.0f, c = 0.2f;
  int speed = SPEED_DEF;
  bool paused = false, full = true, changed = true;
  int py0 = 0, py1 = 0; /* the rows the last frame's cube covered */
  uint32_t frames_seen = 0;
  int64_t last_us = esp_timer_get_time(), fps_t0 = last_us;
  int fps = 0, fps_count = 0, draw_us = 0, send_us = 0;
  char text[64];

  for (;;) {
    uint8_t key;
    while (fd >= 0 && read(fd, &key, 1) == 1) {
      if (KBD_IS_CHORD(key)) {
        continue;
      }
      switch (key) {
      case KEY_ESC:
        goto done;
      case KEY_MK_SP:
        paused = !paused;
        changed = true;
        break;
      case KEY_MK_ENTER:
        s_simd = !s_simd;
        changed = true;
        break;
      case KEY_MK_PLUS:
        speed += speed < SPEED_MAX;
        break;
      case KEY_MK_MINUS:
        speed -= speed > 0;
        break;
      default:
        break;
      }
    }
    if (monitor_is_open()) { /* the monitor has the panel: wait, then redraw it all */
      full = true;
      sys_delay(50);
      last_us = esp_timer_get_time();
      continue;
    }
    if (d->frames != frames_seen) {
      full = true; /* someone else drew on the display since our last frame */
    }

    int64_t now = esp_timer_get_time();
    float dt = (float)(now - last_us) * 1e-6f;
    last_us = now;
    if (paused && !full && !changed) {
      sys_delay(PAUSED_MS);
      continue;
    }
    if (!paused) {
      float v = (float)speed * SPEED_STEP;
      a += v * dt * 1.0f;
      b += v * dt * 1.7f;
      c += v * dt * 0.6f;
    }

    scene_t s;
    scene_make(&s, a, b, c, 0, TEXT_H, w, h - TEXT_H, h);
    /* Whole rows, this frame's cube and the last one's, which it must clear:
     * the display HAL sends full-width rows as one DMA transfer per band,
     * a narrower rectangle as a transfer per row -- many times slower. */
    int y0 = s.y0, y1 = s.y1;
    if (full) {
      y0 = TEXT_H;
      y1 = h;
    } else {
      y0 = y0 < py0 ? y0 : py0;
      y1 = y1 > py1 ? y1 : py1;
    }
    py0 = s.y0;
    py1 = s.y1;

    int64_t drawing = 0, t0 = esp_timer_get_time();
    if (d->begin_frame) {
      d->begin_frame(d);
    }
    if (full || changed || fps_count == 0) { /* the numbers change once a second */
      snprintf(text, sizeof text, "%3d fps  draw %2d.%d  send %2d.%d  %s%s", fps, draw_us / 1000,
               draw_us / 100 % 10, send_us / 1000, send_us / 100 % 10, s_simd ? "SIMD" : "C",
               paused ? "  pause" : "");
      text_line(band, w, text, &bg);
      send(d, 0, w, TEXT_H, band);
    }
    for (int y = y0; y < y1; y += BAND) {
      frame_t f = {band, 0, y, w, y1 - y < BAND ? y1 - y : BAND};
      int64_t b0 = esp_timer_get_time();
      scene_draw(&s, &f, &bg);
      drawing += esp_timer_get_time() - b0;
      send(d, f.ry, w, f.rh, band);
    }
    if (d->end_frame) {
      d->end_frame(d);
    }
    frames_seen = d->frames;
    int64_t t1 = esp_timer_get_time();
    full = changed = false;

    /* the numbers shown are the last second's averages */
    static int64_t draw_sum, send_sum;
    draw_sum += drawing;
    send_sum += t1 - t0 - drawing; /* converting, and waiting for the bus */
    fps_count++;
    if (now - fps_t0 >= 1000000) {
      fps = (int)((int64_t)fps_count * 1000000 / (now - fps_t0));
      draw_us = (int)(draw_sum / fps_count);
      send_us = (int)(send_sum / fps_count);
      draw_sum = send_sum = 0;
      fps_count = 0;
      fps_t0 = now;
    }
    sys_delay(1); /* let the rest of the system run */
  }

done:
  if (fd >= 0) {
    close(fd);
  }
  heap_caps_free(raw);
  return 0;
}
