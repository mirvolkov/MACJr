/*
 * The engine's video for MacJr, in place of doomgeneric's i_video.c (GPL-2,
 * as the engine): the same entry points, with the screen kept and sent the
 * way the board wants.
 *
 *   I_VideoBuffer   the 320x200 8-bit screen the engine draws on, in
 *                   internal SRAM: the renderer writes walls and sprites a
 *                   column at a time, 320 bytes apart, the worst pattern for
 *                   the PSRAM cache.
 *   sending         I_FinishUpdate copies the finished screen and its palette
 *                   to a snapshot in PSRAM and wakes the sender, a task on
 *                   the other core (the program runs on EXEC_CORE, 1), which
 *                   expands it through the palette 16 rows at a time into
 *                   0x00RRGGBB in internal SRAM and sends each band with
 *                   blit_xrgb8888, while the engine goes on with the next
 *                   frame. The engine waits only if the sender is still busy
 *                   with the frame before.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "config.h"
#include "d_event.h"
#include "d_main.h"
#include "doomgeneric.h"
#include "i_system.h"
#include "i_video.h"
#include "m_argv.h"
#include "tables.h"
#include "v_video.h"
#include "z_zone.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "macjr.h"
#include "monitor.h"
#include "platform.h"

#define W    SCREENWIDTH  /* 320 */
#define H    SCREENHEIGHT /* 200 */
#define BAND 16           /* rows expanded and sent at a time: the HAL's transfer height */
#define SENDER_CORE 0
#define SENDER_PRIO 5

void I_GetEvent(void); /* i_input.c */

/* What the rest of the engine reads or sets. */
boolean palette_changed;
struct color colors[256];
byte *I_VideoBuffer = NULL;
boolean screensaver_mode = false;
boolean screenvisible;
float mouse_acceleration = 2.0;
int mouse_threshold = 10;
int usegamma = 0;
int usemouse = 0;
int fb_scaling = 1;

static macjr_hal_display_t *s_d;
static int s_ox, s_oy;          /* the picture's top left on the display */
static uint8_t *s_shot;         /* the frame being sent, PSRAM */
static struct color s_pal[256]; /* and its palette */
static uint32_t *s_band;        /* BAND rows of 0x00RRGGBB, internal SRAM */
static SemaphoreHandle_t s_go;  /* a frame waits in s_shot */
static SemaphoreHandle_t s_idle; /* the sender is done with s_shot */
static volatile bool s_stop;
static bool s_running;
static uint32_t s_frames_seen;  /* the display's frame count after our last frame */
static bool s_full = true;      /* the bars around the picture need drawing */
static volatile int64_t s_send_us; /* the sender's time for the last frame */

/* ---- the sender (the other core) ---- */

static void send_frame(void) {
  macjr_hal_display_t *d = s_d;
  if (monitor_is_open()) {
    s_full = true; /* dropped; the first frame after it redraws the bars too */
    return;
  }
  if (d->frames != s_frames_seen) {
    s_full = true; /* someone else drew on the display */
  }
  uint32_t lut[256];
  for (int i = 0; i < 256; i++) {
    lut[i] = ((uint32_t)s_pal[i].r << 16) | ((uint32_t)s_pal[i].g << 8) | s_pal[i].b;
  }
  if (d->begin_frame) {
    d->begin_frame(d);
  }
  if (s_full && d->fill_rect) {
    d->fill_rect(d, 0, 0, d->width_px, s_oy, 0);
    d->fill_rect(d, 0, s_oy + H, d->width_px, d->height_px - s_oy - H, 0);
    d->fill_rect(d, 0, s_oy, s_ox, H, 0);
    d->fill_rect(d, s_ox + W, s_oy, d->width_px - s_ox - W, H, 0);
  }
  const uint8_t *src = s_shot;
  for (int y = 0; y < H; y += BAND) {
    int rows = H - y < BAND ? H - y : BAND;
    int n = rows * W;
    for (int i = 0; i < n; i++) {
      s_band[i] = lut[src[i]];
    }
    src += n;
    d->blit_xrgb8888(d, s_ox, s_oy + y, W, rows, s_band);
  }
  if (d->end_frame) {
    d->end_frame(d);
  }
  s_frames_seen = d->frames;
  s_full = false;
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
    s_send_us = esp_timer_get_time() - t0;
    xSemaphoreGive(s_idle);
  }
  xSemaphoreGive(s_idle);
  vTaskDelete(NULL);
}

/* Stop the sender after the frame it is on; false if it won't. */
bool video_stop(void) {
  if (!s_running) {
    return true;
  }
  xSemaphoreTake(s_idle, pdMS_TO_TICKS(1000)); /* the frame it is on */
  s_stop = true;
  xSemaphoreGive(s_go);
  if (xSemaphoreTake(s_idle, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return false;
  }
  s_running = false;
  vTaskDelay(pdMS_TO_TICKS(5)); /* past its last line */
  vSemaphoreDelete(s_idle);
  vSemaphoreDelete(s_go);
  return true;
}

/* ---- set up (doom.c, before the engine starts) ---- */

bool dg_video_init(macjr_hal_display_t *d) {
  s_d = d;
  s_ox = (d->width_px - W) / 2 & ~7; /* x a multiple of 8: the HAL's vector path */
  s_oy = (d->height_px - H) / 2;
  /* 16-byte aligned by hand: heap_caps_aligned_alloc isn't exported */
  void *band = dg_malloc_caps((size_t)W * BAND * 4 + 16, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  s_shot = dg_malloc_caps((size_t)W * H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_go = xSemaphoreCreateBinary();
  s_idle = xSemaphoreCreateBinary();
  if (!band || !s_shot || !s_go || !s_idle) {
    return false;
  }
  s_band = (uint32_t *)(((uintptr_t)band + 15) & ~(uintptr_t)15);
  xSemaphoreGive(s_idle);
  if (xTaskCreatePinnedToCore(sender, "doom_send", 4096, NULL, SENDER_PRIO, NULL, SENDER_CORE) != pdPASS) {
    return false;
  }
  s_running = true;
  return true;
}

/* ---- the engine's entry points ---- */

void I_InitGraphics(void) {
  /* the screen in internal SRAM if there is room, else the zone */
  I_VideoBuffer = dg_malloc_caps((size_t)W * H, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!I_VideoBuffer) {
    printf("I_InitGraphics: no internal RAM for the screen, using PSRAM\n");
    I_VideoBuffer = (byte *)Z_Malloc(W * H, PU_STATIC, NULL);
  }
  screenvisible = true;
  extern void I_InitInput(void);
  I_InitInput();
}

void I_ShutdownGraphics(void) {
  /* the program's end does it (doom.c) */
}

void I_FinishUpdate(void) {
  static int64_t t_last, t_wait, t_all, t_send;
  static int n;
  int64_t t0 = esp_timer_get_time();
  xSemaphoreTake(s_idle, portMAX_DELAY); /* the frame before is sent */
  int64_t t1 = esp_timer_get_time();
  memcpy(s_shot, I_VideoBuffer, (size_t)W * H);
  memcpy(s_pal, colors, sizeof s_pal);
  xSemaphoreGive(s_go);

  /* -fps: frame times to the log, every 70 frames */
  static int fps = -1;
  if (fps < 0) {
    fps = M_CheckParm("-fps") > 0;
  }
  if (!fps) {
    return;
  }
  t_wait += t1 - t0;
  t_send += s_send_us;
  if (t_last) {
    t_all += t0 - t_last;
  }
  t_last = t0;
  if (++n == 70) {
    printf("video: %d fps: engine %d ms/frame, waiting for the sender %d, sending %d\n",
              (int)(70LL * 1000000 / (t_all ? t_all : 1)), (int)((t_all - t_wait) / 70000),
              (int)(t_wait / 70000), (int)(t_send / 70000));
    sound_stats();
    n = 0;
    t_all = t_wait = t_send = 0;
  }
}

void I_StartFrame(void) {
}

void I_StartTic(void) {
  I_GetEvent();
}

void I_UpdateNoBlit(void) {
}

void I_ReadScreen(byte *scr) {
  memcpy(scr, I_VideoBuffer, (size_t)W * H);
}

void I_SetPalette(byte *palette) {
  for (int i = 0; i < 256; ++i) {
    colors[i].a = 0;
    colors[i].r = gammatable[usegamma][*palette++];
    colors[i].g = gammatable[usegamma][*palette++];
    colors[i].b = gammatable[usegamma][*palette++];
  }
  palette_changed = true;
}

/* The palette index closest to (r, g, b). */
int I_GetPaletteIndex(int r, int g, int b) {
  int best = 0, best_diff = 0x7fffffff;
  for (int i = 0; i < 256; ++i) {
    int dr = r - colors[i].r, dg = g - colors[i].g, db = b - colors[i].b;
    int diff = dr * dr + dg * dg + db * db;
    if (diff < best_diff) {
      best = i;
      best_diff = diff;
      if (diff == 0) {
        break;
      }
    }
  }
  return best;
}

void I_BeginRead(void) {
}

void I_EndRead(void) {
}

void I_SetWindowTitle(char *title) {
  DG_SetWindowTitle(title);
}

void I_GraphicsCheckCommandLine(void) {
}

void I_SetGrabMouseCallback(grabmouse_callback_t func) {
  (void)func;
}

void I_EnableLoadingDisk(void) {
}

void I_BindVideoVariables(void) {
}

void I_DisplayFPSDots(boolean dots_on) {
  (void)dots_on;
}

void I_CheckIsScreensaver(void) {
}
