/*
 * CAM_VIEWER.ELF -- the live picture of a USB camera (UVC: any webcam) in the
 * board's USB port, which has to be a host: F + А↑ (the badge in the corner
 * says usb/cam once the camera is found). The camera may be plugged in, and
 * out, at any time.
 *
 * It starts with the camera's picture format nearest to what the screen
 * shows: compressed (MJPEG) if there is one, as USB 1.1 carries only some 5
 * raw (YUY2) pictures of 320x240 a second.
 *
 *   П->x / x->П  the camera's formats and sizes, one after another
 *   В↑           a line with the format, the pictures a second and the
 *                damaged ones, on / off
 *   Cx           quit
 *
 * One of the agreed exceptions to console-only apps: it draws on the display
 * HAL behind the tty, scaled to fit, as IMAGEVIEWER does. What it has to
 * say without a picture goes through the tty.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "keyboard.h"
#include "macjr.h"
#include "monitor.h"
#include "png.h"
#include "usbdev.h"

static const char *TAG = "cam_viewer";

#define MODES_MAX 32
#define BAND_ROWS 16  /* drawn at once: wide blits are what the panel does fast */
#define FRAME_MS  200 /* how long to wait for a picture before looking at the keys */
#define RETRY_MS  300
#define GLYPH_W   8
#define GLYPH_H   16

static macjr_tty_t *s_tty;
static macjr_hal_display_t *s_d;
static int s_fd = -1;
static uint8_t *s_pic; /* the camera's picture, PSRAM */
static uint8_t *s_band; /* BAND_ROWS rows of the screen's width, RGB888 */
static bool s_info;
static bool s_clear = true; /* the screen has something else on it */

/* The picture being drawn: source row sy gives the target rows that map to
 * it (nearest neighbor), gathered into bands. */
typedef struct {
  int w, h;   /* source */
  int tw, th; /* on screen */
  int ox, oy;
  int next;   /* the next target row */
  int rows;   /* in the band */
} view_t;

static int view_height(void) {
  return s_d->height_px - (s_info ? GLYPH_H : 0);
}

static bool view_begin(view_t *v, int w, int h) {
  int sw = s_d->width_px, sh = view_height();
  *v = (view_t){.w = w, .h = h};
  if (w <= 0 || h <= 0 || sh <= 0) {
    return false;
  }
  if ((int64_t)w * sh > (int64_t)h * sw) {
    v->tw = sw;
    v->th = (int)((int64_t)h * sw / w);
  } else {
    v->th = sh;
    v->tw = (int)((int64_t)w * sh / h);
  }
  if (v->tw < 1) v->tw = 1;
  if (v->th < 1) v->th = 1;
  v->ox = (sw - v->tw) / 2;
  v->oy = (sh - v->th) / 2;
  if (s_clear) {
    s_d->fill_rect(s_d, 0, 0, sw, s_d->height_px, 0x000000);
    s_clear = false;
  }
  return true;
}

static void view_flush(view_t *v) {
  if (v->rows) {
    s_d->blit_rgb888(s_d, v->ox, v->oy + v->next - v->rows, v->tw, v->rows, s_band);
    v->rows = 0;
  }
}

/* The source row the next target row shows, -1 when all are drawn. */
static int view_row(const view_t *v) {
  return v->next < v->th ? (int)((int64_t)v->next * v->h / v->th) : -1;
}

static uint8_t *view_line(const view_t *v) {
  return s_band + (size_t)v->rows * v->tw * 3;
}

static void view_next(view_t *v) {
  v->next++;
  if (++v->rows == BAND_ROWS) {
    view_flush(v);
  }
}

/* ---- MJPEG ------------------------------------------------------------------- */

static bool on_header(void *ctx, uint32_t w, uint32_t h) {
  return view_begin(ctx, (int)w, (int)h);
}

static void on_row(void *ctx, uint32_t y, const uint8_t *rgb) {
  view_t *v = ctx;
  while (view_row(v) == (int)y) {
    uint8_t *out = view_line(v);
    if (v->tw == v->w) {
      memcpy(out, rgb, (size_t)v->tw * 3);
    } else {
      uint32_t step = ((uint32_t)v->w << 16) / (uint32_t)v->tw, x = 0;
      for (int i = 0; i < v->tw; i++, x += step, out += 3) {
        const uint8_t *p = rgb + (x >> 16) * 3;
        out[0] = p[0];
        out[1] = p[1];
        out[2] = p[2];
      }
    }
    view_next(v);
  }
}

/* ---- YUY2 -------------------------------------------------------------------- */

static uint8_t clamp(int v) {
  return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* Two pixels in 4 bytes, Y0 U Y1 V; BT.601, 16..235 */
static void draw_yuy2(view_t *v) {
  int sy;
  uint32_t step = ((uint32_t)v->w << 16) / (uint32_t)v->tw;
  while ((sy = view_row(v)) >= 0) {
    const uint8_t *src = s_pic + (size_t)sy * v->w * 2;
    uint8_t *out = view_line(v);
    uint32_t x = 0;
    for (int i = 0; i < v->tw; i++, x += step, out += 3) {
      uint32_t sx = x >> 16;
      const uint8_t *pair = src + (sx & ~1u) * 2;
      int y = 298 * (src[sx * 2] - 16) + 128, cb = pair[1] - 128, cr = pair[3] - 128;
      out[0] = clamp((y + 409 * cr) >> 8);
      out[1] = clamp((y - 100 * cb - 208 * cr) >> 8);
      out[2] = clamp((y + 516 * cb) >> 8);
    }
    view_next(v);
  }
}

/* ---- the screen ---------------------------------------------------------------- */

/* The bottom line, padded to the screen's width. */
static void draw_info(const char *text) {
  int cols = s_d->width_px / GLYPH_W, n = (int)strlen(text), y = s_d->height_px - GLYPH_H;
  for (int i = 0; i < cols; i++) {
    uint8_t c = i < n ? (uint8_t)text[i] : ' ';
    s_d->blit_1bpp_mask(s_d, i * GLYPH_W, y, GLYPH_W, GLYPH_H, 1, macjr_font_builtin_8x16[c], 0xFFFFFF, 0x000000);
  }
}

/* One picture on the screen. False if it was damaged. */
static bool draw(const usb_cam_mode_t *m, int len, const char *info) {
  view_t v = {0};
  bool ok;
  if (s_d->begin_frame) s_d->begin_frame(s_d);
  if (m->format == USB_CAM_MJPEG) {
    ok = jpeg_decode_mem(s_pic, (size_t)len, on_header, on_row, &v) == ESP_OK;
  } else {
    ok = view_begin(&v, m->width, m->height);
    if (ok) {
      draw_yuy2(&v);
    }
  }
  view_flush(&v);
  if (s_info) {
    draw_info(info);
  }
  if (s_d->end_frame) s_d->end_frame(s_d);
  return ok;
}

/* Words instead of a picture, on the tty. */
static void say(const char *title, const char *text) {
  char buf[320];
  int n = snprintf(buf, sizeof(buf), "\x1b[0m\x1b[2J\x1b[?25l\x1b[2;2H\x1b[97m%s\x1b[4;1H\x1b[37m%s\r\n\r\n \x1b[90mCx: quit", title,
                   text);
  macjr_tty_write(s_tty, buf, n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
  macjr_display_flush(s_tty);
  s_clear = true;
}

/* ---- keys ------------------------------------------------------------------------ */

/* A key pressed within `ms`, 0 if none. The monitor's aren't ours. */
static int get_key(int ms) {
  if (s_fd < 0) {
    sys_delay((unsigned)ms);
    return 0;
  }
  fd_set keys;
  FD_ZERO(&keys);
  FD_SET(s_fd, &keys);
  struct timeval tv = {.tv_sec = ms / 1000, .tv_usec = ms % 1000 * 1000};
  uint8_t key;
  if (select(s_fd + 1, &keys, NULL, NULL, &tv) <= 0 || read(s_fd, &key, 1) != 1 || monitor_is_open()) {
    return 0;
  }
  return key;
}

/* ---- the camera -------------------------------------------------------------------- */

static void mode_name(const usb_cam_mode_t *m, char *buf, size_t len) {
  snprintf(buf, len, "%s %ux%u", m->format == USB_CAM_MJPEG ? "MJPEG" : "YUY2", m->width, m->height);
}

/* Where to start: MJPEG before YUY2; then the largest that the screen shows
 * whole, or the smallest if all are larger. */
static int best_mode(const usb_cam_mode_t *m, int n) {
  int best = 0;
  for (int i = 1; i < n; i++) {
    const usb_cam_mode_t *a = &m[i], *b = &m[best];
    if (a->format != b->format) {
      if (a->format == USB_CAM_MJPEG) {
        best = i;
      }
      continue;
    }
    bool fa = a->width <= s_d->width_px && a->height <= s_d->height_px;
    bool fb = b->width <= s_d->width_px && b->height <= s_d->height_px;
    int pa = a->width * a->height, pb = b->width * b->height;
    if (fa != fb ? fa : fa ? pa > pb : pa < pb) {
      best = i;
    }
  }
  return best;
}

static void cleanup(void) {
  usb_cam_stop();
  heap_caps_free(s_pic);
  s_pic = NULL;
  heap_caps_free(s_band);
  s_band = NULL;
  if (s_fd >= 0) {
    close(s_fd);
    s_fd = -1;
  }
}

/* What ended a mode */
typedef enum { END_QUIT, END_PREV, END_NEXT, END_GONE } end_t;

static end_t key_end(int key) {
  return key == KEY_ESC ? END_QUIT : key == KEY_MK_P_TO_X ? END_PREV : key == KEY_MK_X_TO_P ? END_NEXT : END_GONE;
}

/* Words until a key for us, or the camera is gone. */
static end_t wait_told(void) {
  for (;;) {
    end_t e = key_end(get_key(RETRY_MS));
    usb_cam_mode_t m;
    if (e != END_GONE || usb_cam_modes(&m, 1) == 0) {
      return e;
    }
  }
}

/* The pictures of one mode, until a key or the camera ends it. */
static end_t show(const usb_cam_mode_t *m) {
  char name[32], text[120];
  mode_name(m, name, sizeof(name));
  snprintf(text, sizeof(text), " Starting %s...", name);
  say("USB camera", text);

  esp_err_t err = usb_cam_start(m);
  if (err == ESP_ERR_NOT_FOUND) {
    return END_GONE;
  }
  size_t size = usb_cam_frame_max();
  if (err == ESP_OK) {
    heap_caps_free(s_pic);
    s_pic = heap_caps_realloc(NULL, size, MALLOC_CAP_SPIRAM);
    if (!s_pic) {
      usb_cam_stop();
      err = ESP_ERR_NO_MEM;
    }
  }
  if (err != ESP_OK) {
    snprintf(text, sizeof(text), " %s:\r\n %s\r\n\r\n Another format: \x8F->x, x->\x8F", name,
             err == ESP_ERR_INVALID_STATE   ? "another program has the camera"
             : err == ESP_ERR_NOT_SUPPORTED ? "needs more than USB 1.1 gives"
             : err == ESP_ERR_NO_MEM        ? "not enough memory"
                                            : "the camera refuses it");
    say("USB camera", text);
    return wait_told();
  }

  char info[64] = "";
  unsigned t0 = sys_millis(), last = t0;
  int shown = 0, broken = 0;
  bool was_open = false, told = false;
  end_t end;
  for (;;) {
    int len = usb_cam_frame(s_pic, size, FRAME_MS);
    if (len < 0) {
      end = END_GONE;
      break;
    }
    unsigned now = sys_millis();
    bool open_now = monitor_is_open();
    if (was_open && !open_now) {
      s_clear = true;
    }
    was_open = open_now;
    if (len > 0 && !open_now) {
      last = now;
      told = false;
      if (draw(m, len, info)) {
        shown++;
      } else {
        broken++;
      }
    } else if (!told && now - last > 3000 && !open_now) {
      usb_cam_stats_t st;
      usb_cam_stats(&st);
      snprintf(text, sizeof(text), " %s: no picture comes\r\n packets %lu, lost %lu\r\n damaged pictures %lu", name,
               (unsigned long)st.packets, (unsigned long)st.lost, (unsigned long)st.dropped);
      say("USB camera", text);
      told = true;
    }
    if (now - t0 >= 1000) {
      usb_cam_stats_t st;
      usb_cam_stats(&st);
      unsigned tenths = (unsigned)shown * 10000u / (now - t0);
      snprintf(info, sizeof(info), "%s %u.%u fps bad %lu", name, tenths / 10, tenths % 10,
               (unsigned long)st.dropped + (unsigned long)broken);
      shown = 0;
      t0 = now;
    }
    int key = get_key(0);
    if (key == SYS_KEY_ENTER) {
      s_info = !s_info;
      s_clear = true;
    } else if ((end = key_end(key)) != END_GONE) {
      break;
    }
  }
  usb_cam_stats_t st;
  usb_cam_stats(&st);
  ESP_LOGI(TAG, "%s: %lu pictures, %lu damaged, %d not decoded; packets of %u: %lu, %lu lost", name,
           (unsigned long)st.frames, (unsigned long)st.dropped, broken, st.packet_size, (unsigned long)st.packets,
           (unsigned long)st.lost);
  usb_cam_stop();
  return end;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void)argc;
  (void)argv;
  s_tty = tty;
  s_d = macjr_tty_display(tty);
  if (!s_d || !s_d->blit_rgb888) { /* a remote session's tty: no panel to draw on */
    printf("CAM_VIEWER needs the board's display\n");
    return 1;
  }
  atexit(cleanup);
  s_fd = open(KBD_DEV_PATH, O_RDONLY);
  s_band = heap_caps_realloc(NULL, (size_t)s_d->width_px * BAND_ROWS * 3, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_band) {
    s_band = heap_caps_realloc(NULL, (size_t)s_d->width_px * BAND_ROWS * 3, MALLOC_CAP_SPIRAM);
  }
  if (!s_band) {
    printf("CAM_VIEWER: no memory\n");
    return 1;
  }

  static usb_cam_mode_t modes[MODES_MAX];
  int at = -1, said = -1;
  for (;;) {
    int n = usb_cam_modes(modes, MODES_MAX);
    if (n == 0) {
      at = -1;
      int why = !usb_host_active() ? 0 : usb_host_device() == USB_HOST_CAM ? 1 : 2;
      if (why != said) {
        said = why;
        say("USB camera", why == 0   ? " The USB port is not a host:\r\n press F + \x80^, then plug the\r\n camera in."
                          : why == 1 ? " This camera can't be used: it has\r\n no MJPEG or YUY2 picture, or none\r\n over USB 1.1."
                                     : " Plug a camera in.");
      }
      if (get_key(RETRY_MS) == KEY_ESC) {
        return 0;
      }
      continue;
    }
    said = -1;
    if (at < 0 || at >= n) {
      at = best_mode(modes, n);
    }
    switch (show(&modes[at])) {
    case END_QUIT:
      return 0;
    case END_PREV:
      at = (at + n - 1) % n;
      break;
    case END_NEXT:
      at = (at + 1) % n;
      break;
    case END_GONE:
      at = -1;
      break;
    }
  }
}
