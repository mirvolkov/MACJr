/*
 * The game's two fade steps. Its own darken the whole picture in PSRAM, byte
 * by byte, to be compared, copied and sent from there: twice as long as the
 * two ticks (33 ms) of a step. Here the display gets it darkened on the
 * way (video_fade()). seg009.c's are weak (compat.h), so these take their place.
 */
#include "common.h"

#include "esp_timer.h"
#include "platform.h"

/* The two ticks of a step: the picture goes to the display, less `by` of each
 * colour, and the keys are read. As do_simple_wait(), but the game's screen
 * surface stays as it is: what ends a fade draws all of it anyway. */
static void show(int by) {
  video_fade(offscreen_surface, by, onscreen_surface_);
  while (!has_timer_stopped(timer_1)) {
    SDL_Delay(1);
    process_events();
  }
  video_wait(); /* the game may draw in the picture again */
}

/* Steps the 16-colour rows of the palette the fade is for. True if any colour
 * still changed. */
static bool step_palette(palette_fade_type *f, bool in) {
  bool changed = false;
  for (int row = 0; row < 16; row++) {
    if (!(f->which_rows & 1 << row)) {
      continue;
    }
    const byte *full = (const byte *)(f->original_pal + row * 16);
    byte *now = (byte *)(f->faded_pal + row * 16);
    for (int i = 0; i < 16 * (int)sizeof(rgb_type); i++) {
      if (in ? full[i] > f->fade_pos : now[i] != 0) {
        now[i] += in ? 1 : -1;
        changed = true;
      }
    }
    set_pal_arr(row * 16, 16, f->faded_pal + row * 16);
  }
  return changed;
}

/* With -stats: how long the steps of a fade took */
static void fade_stats(bool first, bool over) {
  static int64_t t0;
  static int n;
  if (first) {
    t0 = esp_timer_get_time();
    n = 0;
  }
  n++;
  if (over && g_video_stats) {
    log_printf("fade: %d steps of %d us\n", n, (int)((esp_timer_get_time() - t0) / n));
  }
}

int fade_in_frame(palette_fade_type *f) {
  start_timer(timer_1, f->wait_time);
  bool first = f->fade_pos == 0x40;
  --f->fade_pos;
  step_palette(f, true);
  show(f->fade_pos * 4);
  fade_stats(first, f->fade_pos == 0);
  return f->fade_pos == 0;
}

int fade_out_frame(palette_fade_type *f) {
  bool first = f->fade_pos == 0;
  ++f->fade_pos;
  start_timer(timer_1, f->wait_time);
  bool over = !step_palette(f, false);
  show(f->fade_pos * 4);
  fade_stats(first, over);
  return over;
}
