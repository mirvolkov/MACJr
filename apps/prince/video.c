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
      d->blit_xrgb8888(d, s_ox, s_oy + y, SCREEN_W, rows, s_shot + y * SCREEN_W);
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
  return true;
}

bool video_start(macjr_hal_display_t *d) {
  s_d = d;
  s_ox = ((d->width_px - SCREEN_W) / 2) & ~7; /* x a multiple of 8: the HAL's vector path */
  s_oy = (d->height_px - SCREEN_H) / 2;
  uint8_t *shot = pop_malloc(SCREEN_W * SCREEN_H * 4 + 15);
  s_go = xSemaphoreCreateBinary();
  s_idle = xSemaphoreCreateBinary();
  if (!shot || !s_go || !s_idle) {
    return false;
  }
  s_shot = (uint32_t *)(((uintptr_t)shot + 15) & ~(uintptr_t)15);
  xSemaphoreGive(s_idle);
  if (xTaskCreatePinnedToCore(sender, "prince_send", 4096, NULL, SENDER_PRIO, NULL, SENDER_CORE) != pdPASS) {
    return false;
  }
  s_running = true;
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
  s_bands = bands;
  s_bars = all;
  xSemaphoreGive(s_go);
}
