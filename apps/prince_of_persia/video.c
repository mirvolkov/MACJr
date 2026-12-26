/*
 * The display for the game. SDL_RenderPresent() compares the 320x200 picture
 * with the one sent before, 16 rows at a time, copies the bands that changed
 * to a snapshot in PSRAM and wakes the sender, a task on the other core
 * (the program runs on EXEC_CORE, 1), which sends just those. The game draws
 * on meanwhile, and waits only if the sender is still at the frame before.
 *
 * Some of the game's waits show the same picture over and over without a
 * pause: a frame with nothing new costs a millisecond's sleep, no sending.
 */
#include <string.h>

#include "SDL2/SDL.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "monitor.h"
#include "platform.h"

#define BAND        16 /* rows: the HAL's transfer height */
#define BANDS       ((SCREEN_H + BAND - 1) / BAND)
#define ALL_BANDS   ((1u << BANDS) - 1)
#define SENDER_CORE 0
#define SENDER_PRIO 5

SDL_Surface *surface_of(const void *pixels); /* sdl.c */

static macjr_hal_display_t *s_d;
static int s_ox, s_oy;           /* the picture's top left on the display */
static uint32_t *s_shot;         /* what the display shows, or is being sent */
static uint32_t s_bands;         /* the bands to send, a bit each */
static bool s_bars;              /* and the bars around the picture */
static SemaphoreHandle_t s_go;   /* a frame waits in s_shot */
static SemaphoreHandle_t s_idle; /* the sender is done with s_shot */
static volatile bool s_stop;
static bool s_running;
static uint32_t s_frames_seen;   /* the display's frame count after our last frame */
static bool s_all = true;        /* the display lost our picture: send it all */

static SDL_Surface *s_frame; /* SDL_UpdateTexture()'s */
static SDL_Surface *s_last;  /* the surface of the frame before */

static struct {
  int sent, same;
  int64_t wait_us, prep_us;
  volatile int64_t send_us;
} s_stats;

/* A step of a fade: the game's core makes each band, darker than the game's
 * picture, in one of two buffers in internal RAM, while the sender is at the
 * band before in the other. s_shot is not what the display shows then. */
static bool s_fade;                /* the frame comes in s_band, not in s_shot */
static uint32_t *s_band[2];        /* 16 rows each; NULL: no room, fades go through s_shot */
static SemaphoreHandle_t s_made[2]; /* the buffer has a band to send */
static SemaphoreHandle_t s_sent[2]; /* it may be filled */

static void darken(uint32_t *q, const uint32_t *p, int n, uint32_t by) {
  uint32_t by_rb = by << 16 | by;
  uint32_t last = 0, dark = 0; /* neighbours are mostly alike */
  for (int i = 0; i < n; i++) {
    uint32_t c = p[i] & 0xFFFFFF;
    if (c != last) {
      last = c;
      /* the bit above each colour stays set where the subtraction didn't
       * go below 0; where it did, the colour is 0 */
      uint32_t rb = ((c & 0xFF00FF) | 0x1000100) - by_rb;
      uint32_t g = ((c >> 8 & 0xFF) | 0x100) - by;
      dark = (rb & (rb >> 8 & 0x10001) * 0xFF) | (g & (g >> 8 & 1) * 0xFF) << 8;
    }
    q[i] = dark;
  }
}

static void send_frame(void) {
  macjr_hal_display_t *d = s_d;
  if (d->begin_frame) {
    d->begin_frame(d);
  }
  if (s_bars && d->fill_rect) {
    d->fill_rect(d, 0, 0, d->width_px, s_oy, 0);
    d->fill_rect(d, 0, s_oy + SCREEN_H, d->width_px, d->height_px - s_oy - SCREEN_H, 0);
    if (s_ox > 0) {
      d->fill_rect(d, 0, s_oy, s_ox, SCREEN_H, 0);
    }
    if (d->width_px > s_ox + SCREEN_W) {
      d->fill_rect(d, s_ox + SCREEN_W, s_oy, d->width_px - s_ox - SCREEN_W, SCREEN_H, 0);
    }
  }
  for (int b = 0; b < BANDS; b++) {
    if (s_bands & 1u << b) {
      int y = b * BAND, rows = SCREEN_H - y < BAND ? SCREEN_H - y : BAND;
      const uint32_t *px = s_shot + y * SCREEN_W;
      if (s_fade) {
        if (xSemaphoreTake(s_made[b & 1], pdMS_TO_TICKS(500)) != pdTRUE) {
          break; /* the program was killed in the middle */
        }
        px = s_band[b & 1];
      }
      d->blit_xrgb8888(d, s_ox, s_oy + y, SCREEN_W, rows, px);
      if (s_fade) {
        xSemaphoreGive(s_sent[b & 1]);
      }
    }
  }
  if (d->end_frame) {
    d->end_frame(d);
  }
  s_frames_seen = d->frames;
}

static void sender(void *arg) {
  (void)arg;
  for (;;) {
    xSemaphoreTake(s_go, portMAX_DELAY);
    if (s_stop) {
      break;
    }
    int64_t t0 = esp_timer_get_time();
    send_frame();
    s_stats.send_us += esp_timer_get_time() - t0;
    xSemaphoreGive(s_idle);
  }
  xSemaphoreGive(s_idle);
  vTaskDelete(NULL);
}

bool video_stop(void) {
  if (!s_running) {
    return true;
  }
  s_running = false;
  if (xSemaphoreTake(s_idle, pdMS_TO_TICKS(1000)) != pdTRUE) { /* the frame it is on */
    return false;
  }
  s_stop = true;
  xSemaphoreGive(s_go);
  if (xSemaphoreTake(s_idle, pdMS_TO_TICKS(1000)) != pdTRUE) { /* and it is gone */
    return false;
  }
  vTaskDelay(2); /* past its last use of s_idle */
  vSemaphoreDelete(s_go);
  vSemaphoreDelete(s_idle);
  for (int i = 0; i < 2; i++) {
    vSemaphoreDelete(s_made[i]);
    vSemaphoreDelete(s_sent[i]);
    heap_caps_free(s_band[i]);
  }
  return true;
}

bool video_start(macjr_hal_display_t *d) {
  s_d = d;
  s_ox = ((d->width_px - SCREEN_W) / 2) & ~7; /* x a multiple of 8: the HAL's vector path */
  s_oy = (d->height_px - SCREEN_H) / 2;
  uint8_t *shot = pop_malloc(SCREEN_W * SCREEN_H * 4 + 15);
  s_go = xSemaphoreCreateBinary();
  s_idle = xSemaphoreCreateBinary();
  for (int i = 0; i < 2; i++) {
    s_made[i] = xSemaphoreCreateBinary();
    s_sent[i] = xSemaphoreCreateBinary();
  }
  if (!shot || !s_go || !s_idle || !s_made[0] || !s_made[1] || !s_sent[0] || !s_sent[1]) {
    return false;
  }
  s_shot = (uint32_t *)(((uintptr_t)shot + 15) & ~(uintptr_t)15);
  xSemaphoreGive(s_idle);
  if (xTaskCreatePinnedToCore(sender, "prince_send", 4096, NULL, SENDER_PRIO, NULL, SENDER_CORE) != pdPASS) {
    return false;
  }
  s_running = true;
  for (int i = 0; i < 2; i++) {
    s_band[i] = heap_caps_realloc(NULL, SCREEN_W * BAND * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    xSemaphoreGive(s_sent[i]);
  }
  return true;
}

bool g_video_stats;

static void stats(void) {
  static int64_t last;
  int64_t now = esp_timer_get_time();
  if (now - last < 10000000) {
    return;
  }
  last = now;
  int n = s_stats.sent ? s_stats.sent : 1;
  log_printf("video: %d frames sent, %d the same; per frame: compare %d us, wait %d us, send %d us; heap %u KB\n",
             s_stats.sent, s_stats.same, (int)(s_stats.prep_us / n), (int)(s_stats.wait_us / n),
             (int)(s_stats.send_us / n), (unsigned)(heap_used() / 1024));
  memset(&s_stats, 0, sizeof s_stats);
  sound_stats();
}

int SDL_UpdateTexture(SDL_Texture *t, const SDL_Rect *r, const void *pixels, int pitch) {
  (void)t, (void)r, (void)pitch;
  s_frame = surface_of(pixels);
  return 0;
}

void SDL_RenderPresent(SDL_Renderer *r) {
  (void)r;
  SDL_Surface *f = s_frame;
  if (!f || f->w != SCREEN_W || f->h != SCREEN_H) {
    return;
  }
  if (monitor_is_open()) {
    s_all = true; /* it has the display; ours comes back when it closes */
    wait_monitor();
  }
  bool all = s_all;
  if (!all && f == s_last && f->dirty_y0 >= f->dirty_y1 && s_d->frames == s_frames_seen) {
    s_stats.same++;
    sys_delay(1);
    return;
  }
  if (g_video_stats) {
    stats();
  }
  int64_t t0 = esp_timer_get_time();
  xSemaphoreTake(s_idle, portMAX_DELAY); /* the frame before is sent */
  int64_t t1 = esp_timer_get_time();
  all = all || s_d->frames != s_frames_seen; /* someone else drew on the display */
  int y0 = f->dirty_y0, y1 = f->dirty_y1;
  if (all || f != s_last) {
    y0 = 0;
    y1 = SCREEN_H;
  }
  uint32_t bands = 0;
  for (int b = y0 / BAND; b * BAND < y1; b++) {
    int y = b * BAND, rows = SCREEN_H - y < BAND ? SCREEN_H - y : BAND;
    size_t n = (size_t)rows * SCREEN_W * 4;
    const uint32_t *from = (const uint32_t *)f->pixels + y * SCREEN_W;
    uint32_t *to = s_shot + y * SCREEN_W;
    if (all || memcmp(from, to, n) != 0) {
      memcpy(to, from, n);
      bands |= 1u << b;
    }
  }
  f->dirty_y0 = f->h;
  f->dirty_y1 = 0;
  s_last = f;
  s_all = false;
  s_stats.wait_us += t1 - t0;
  s_stats.prep_us += esp_timer_get_time() - t1;
  if (!bands) {
    s_stats.same++;
    xSemaphoreGive(s_idle);
    sys_delay(1);
    return;
  }
  s_stats.sent++;
  s_fade = false;
  s_bands = bands;
  s_bars = all;
  xSemaphoreGive(s_go);
}

void video_wait(void) {
  xSemaphoreTake(s_idle, portMAX_DELAY);
  xSemaphoreGive(s_idle);
}

/* Rows y.. of a step of a fade */
static void fade_rows(uint32_t *q, int y, int rows, const SDL_Surface *s, uint32_t by, const SDL_Surface *below) {
  for (int end = y + rows; y < end; y++, q += SCREEN_W) {
    bool in = y < s->h;
    darken(q, (const uint32_t *)(in ? s : below)->pixels + y * SCREEN_W, SCREEN_W, in ? by : 0);
  }
}

void video_fade(SDL_Surface *s, int by, SDL_Surface *below) {
  if (monitor_is_open()) {
    s_all = true;
    wait_monitor();
  }
  xSemaphoreTake(s_idle, portMAX_DELAY);
  uint32_t k = by < 0 ? 0 : by > 255 ? 255 : (uint32_t)by;
  s_fade = s_band[0] && s_band[1];
  if (!s_fade) {
    fade_rows(s_shot, 0, SCREEN_H, s, k, below);
  }
  s_bands = ALL_BANDS;
  s_bars = s_d->frames != s_frames_seen; /* someone else drew on the display */
  s_all = true; /* s_shot isn't what is shown: the next frame goes whole */
  xSemaphoreGive(s_go);
  for (int b = 0; s_fade && b < BANDS; b++) {
    int y = b * BAND, rows = SCREEN_H - y < BAND ? SCREEN_H - y : BAND;
    xSemaphoreTake(s_sent[b & 1], portMAX_DELAY);
    fade_rows(s_band[b & 1], y, rows, s, k, below);
    xSemaphoreGive(s_made[b & 1]);
  }
}
