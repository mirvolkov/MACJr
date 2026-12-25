/*
 * PRINCE.ELF -- Prince of Persia: SDLPoP (GPL-3, vendor/SDLPoP, as it is) on
 * the board's display and MK-52 keys. SDL2/SDL.h, sdl.c and video.c stand in
 * for SDL, compat.h and libc.c for what the firmware's C library lacks.
 *
 * The game data is one file on the card, PRINCE_DIR/prince.pak, made from
 * SDLPoP's data/ by tools/pack.py. Arguments go to the game as they are
 * (megahit 3: cheats, from level 3); -stats logs frame times
 * every ten seconds.
 *
 * One of the agreed exceptions to console-only apps: it draws on the display
 * HAL; a display smaller than 320x200 (an EXPLORER window) is refused.
 *
 * The keys (keyboard_key_down(), polled: the game needs to know when a key
 * is let go, so only the board's own keys play):
 *   4 / 6      run left / right          7 / 9   jump left / right
 *   8          up: jump, climb           5 / 2   down: crouch
 *   В↑         Shift: careful step, grab, pick up, strike; Enter in the menu
 *   Cx, ←ШГ    the menu (pause)          0       Space: the time left
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "SDL2/SDL.h"
#include "esp_timer.h"
#include "keyboard.h"
#include "platform.h"

MACJR_STACK(64 * 1024);

MACJR_PARAMS("\tPlay\n"
             "megahit <level=1>\tFrom a level, with cheats\n"
             "-stats\tPlay, frame times to the log");

extern int g_argc; /* the game's (data.h) */
extern char **g_argv;
extern unsigned char is_menu_shown;
extern unsigned char enable_info_screen;
unsigned char g_info_screen_default; /* what options.c sets instead (Makefile) */
void pop_main(void);

/* ---- the clock ---- */

void SDL_Delay(Uint32 ms) {
  sys_delay(ms);
}

Uint64 SDL_GetPerformanceCounter(void) {
  return (Uint64)esp_timer_get_time();
}

/* ---- the keys ---- */

bool g_text_input;

static const struct {
  uint8_t board;
  uint16_t game; /* playing */
  uint16_t menu; /* in the menu and dialogs: the numeric pad doesn't work there */
} KEYMAP[] = {
    {KEY_MK_4, SDL_SCANCODE_KP_4, SDL_SCANCODE_LEFT},
    {KEY_MK_6, SDL_SCANCODE_KP_6, SDL_SCANCODE_RIGHT},
    {KEY_MK_8, SDL_SCANCODE_KP_8, SDL_SCANCODE_UP},
    {KEY_MK_2, SDL_SCANCODE_KP_2, SDL_SCANCODE_DOWN},
    {KEY_MK_5, SDL_SCANCODE_KP_5, SDL_SCANCODE_DOWN},
    {KEY_MK_7, SDL_SCANCODE_KP_7, SDL_SCANCODE_HOME},
    {KEY_MK_9, SDL_SCANCODE_KP_9, SDL_SCANCODE_PAGEUP},
    {KEY_MK_0, SDL_SCANCODE_SPACE, SDL_SCANCODE_SPACE},
    {KEY_MK_ENTER, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RETURN},
    {KEY_ESC, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_ESCAPE},
    {KEY_MK_STEP_BCK, SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_BACKSPACE},
};
#define NKEYS ((int)(sizeof KEYMAP / sizeof KEYMAP[0]))

static uint16_t s_sent[NKEYS]; /* what a held key was sent as, 0: not held */
static Uint8 s_state[SDL_NUM_SCANCODES];

const Uint8 *SDL_GetKeyboardState(int *n) {
  if (n) {
    *n = sizeof s_state;
  }
  return s_state;
}

const char *SDL_GetScancodeName(int code) {
  static char name[8];
  snprintf(name, sizeof name, "%d", code);
  return name;
}

int SDL_PollEvent(SDL_Event *e) {
  static int next; /* where the last call stopped */
  while (next < NKEYS) {
    int i = next++;
    bool down = keyboard_key_down(KEYMAP[i].board);
    if (down == (s_sent[i] != 0)) {
      continue;
    }
    uint16_t code = down ? (is_menu_shown || g_text_input ? KEYMAP[i].menu : KEYMAP[i].game) : s_sent[i];
    s_sent[i] = down ? code : 0;
    s_state[code] = down;
    memset(e, 0, sizeof *e);
    e->type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e->key.keysym.scancode = code;
    return 1;
  }
  next = 0;
  return 0;
}

/* ---- the program ---- */

static void end(void) {
  if (video_stop()) {
    heap_end();
  }
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  macjr_hal_display_t *d = macjr_tty_display(tty);
  if (!d || !d->blit_xrgb8888 || d->width_px < SCREEN_W || d->height_px < SCREEN_H) {
    printf("PRINCE needs the board's display, %dx%d or larger\n", SCREEN_W, SCREEN_H);
    return 1;
  }
  atexit(end);

  /* argv[0] is a path the game would take its folder from: "prince" is "." */
  static char *args[16] = {"prince"};
  int n = 1;
  for (int i = 1; i < argc && n < 15; i++) {
    if (strcmp(argv[i], "-stats") == 0) {
      g_video_stats = true;
    } else {
      args[n++] = argv[i];
    }
  }
  int64_t t0 = esp_timer_get_time();
  if (!pack_load()) {
    return 1;
  }
  log_printf("prince.pak: read in %d ms\n", (int)((esp_timer_get_time() - t0) / 1000));
  if (!video_start(d)) {
    printf("PRINCE: no memory for the screen\n");
    return 1;
  }
  g_argc = n;
  g_argv = args;
  enable_info_screen = 0; /* about SDLPoP.ini and mods: not here */
  pop_main();
  return 0;
}
