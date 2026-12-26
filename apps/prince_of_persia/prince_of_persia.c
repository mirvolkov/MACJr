/*
 * PRINCE_OF_PERSIA.ELF -- Prince of Persia: SDLPoP (GPL-3, vendor/SDLPoP, as it is) on
 * the board's display and MK-52 keys. SDL2/SDL.h, sdl.c and video.c stand in
 * for SDL, sound.c for its audio, compat.h and libc.c for what the firmware's C library lacks.
 *
 * The game data is one file on the card, PRINCE_DIR/prince.pak, made from
 * SDLPoP's data/ by tools/pack.py; the music another, prince.mus, made by
 * tools/music.c (without it the game plays without music). Arguments go to
 * the game as they are (megahit 3: cheats, from level 3); -stats logs frame
 * times and the sound's state every ten seconds.
 *
 * One of the agreed exceptions to console-only apps: it draws on the display
 * HAL; a display smaller than 320x200 (an EXPLORER window) is refused.
 *
 * The keys. The game needs to know when a key is let go, so the board's own
 * are polled (keyboard_key_down()); any other keyboard (USB, REMOTE.ELF)
 * only sends characters to /dev/kbrd, and each counts as a short press.
 *   4 / 6      run left / right (also ←ШГ / ШГ→)     7 / 9   jump left / right
 *   8          up: jump, climb (also П→x)            5 / 2   down: crouch (also x→П)
 *   В↑         Shift: careful step, grab, pick up, strike; Enter in the menu
 *   Cx         the menu (pause); back                0       Space: the time left
 *   С/П        quick save (F6)                       В/О     quick load (F9)
 *   БП         the menu, also when the settings have it off for Cx
 * A name for the hall of fame: K + key for letters, ←ШГ deletes, В↑ ends.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "SDL2/SDL.h"
#include "esp_timer.h"
#include "keyboard.h"
#include "monitor.h"
#include "platform.h"
#include "speaker.h"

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

static int64_t s_frozen_us; /* how long the game stood still in all */

Uint64 SDL_GetPerformanceCounter(void) {
  return (Uint64)(esp_timer_get_time() - s_frozen_us);
}

/* The system's beep on every key press: volume 0 while the game runs, as it
 * was once it ends (however it ends) or stands still under the monitor. */
static int s_beep_volume = -1; /* what to go back to, -1: not ours now */

static void beep_off(void) {
  s_beep_volume = speaker_volume(SPEAKER_CH_BEEP);
  speaker_set_volume(SPEAKER_CH_BEEP, 0);
}

static void beep_back(void) {
  if (s_beep_volume >= 0 && speaker_volume(SPEAKER_CH_BEEP) == 0) { /* else someone set it meanwhile */
    speaker_set_volume(SPEAKER_CH_BEEP, s_beep_volume);
  }
  s_beep_volume = -1;
}

void wait_monitor(void) {
  int64_t t0 = esp_timer_get_time();
  sound_hold(true);
  beep_back();
  while (monitor_is_open()) {
    sys_delay(30);
  }
  beep_off();
  sound_hold(false);
  s_frozen_us += esp_timer_get_time() - t0;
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
    {KEY_MK_BP, SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_BACKSPACE},
    {KEY_MK_SP, SDL_SCANCODE_F6, SDL_SCANCODE_F6},
    {KEY_MK_VO, SDL_SCANCODE_F9, SDL_SCANCODE_F9},
    /* the system's arrows, and a USB keyboard's */
    {KEY_MK_STEP_BCK, SDL_SCANCODE_KP_4, SDL_SCANCODE_LEFT},
    {KEY_MK_STEP_FWD, SDL_SCANCODE_KP_6, SDL_SCANCODE_RIGHT},
    {KEY_MK_P_TO_X, SDL_SCANCODE_KP_8, SDL_SCANCODE_UP},
    {KEY_MK_X_TO_P, SDL_SCANCODE_KP_2, SDL_SCANCODE_DOWN},
};
#define NKEYS ((int)(sizeof KEYMAP / sizeof KEYMAP[0]))

#define SWALLOWED 0xFFFF /* in s_sent: held, but not the game's to know */
#define TAP_US    150000 /* how long a key from /dev/kbrd counts as held */
#define ECHO_US   250000 /* a board key's own code in /dev/kbrd comes this close */
#define REPEAT_US 280000 /* one that comes later is its auto-repeat: for the menu's lists */

static uint16_t s_sent[NKEYS];   /* what a held key was sent as, 0: not held */
static int64_t s_seen[NKEYS];    /* when the board's key was last down */
static int64_t s_since[NKEYS];   /* when it was sent */
static int64_t s_tap_end[NKEYS]; /* until when a tap holds it */
static int s_kbd = -1;           /* /dev/kbrd */
static Uint8 s_state[SDL_NUM_SCANCODES];

/* Events ready for the game. A batch adds at most 2 for each key and 4. */
static SDL_Event s_q[2 * NKEYS + 4];
static int s_q_n, s_q_at;

static void put(Uint32 type, uint16_t code) {
  SDL_Event *e = &s_q[s_q_n++];
  memset(e, 0, sizeof *e);
  e->type = type;
  e->key.keysym.scancode = code;
  s_state[code] = type == SDL_KEYDOWN;
}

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

static bool playing(void) {
  return !is_menu_shown && !g_text_input;
}

/* В↑ while playing: Enter besides Shift, for the messages that wait for a
 * key (Shift alone isn't one) */
static void put_key(Uint32 type, uint16_t code) {
  put(type, code);
  if (code == SDL_SCANCODE_LSHIFT) {
    put(type, SDL_SCANCODE_RETURN);
  }
}

/* A character while a name is typed: the game wants a key press (which one
 * doesn't matter) and the text */
static void type_char(uint8_t c) {
  static const uint8_t digits[10] = {KEY_MK_0, KEY_MK_1, KEY_MK_2, KEY_MK_3, KEY_MK_4,
                                     KEY_MK_5, KEY_MK_6, KEY_MK_7, KEY_MK_8, KEY_MK_9};
  uint16_t code = c == KEY_ESC           ? SDL_SCANCODE_ESCAPE
                  : c == KEY_MK_ENTER    ? SDL_SCANCODE_RETURN
                  : c == KEY_MK_STEP_BCK ? SDL_SCANCODE_BACKSPACE
                                         : 0;
  for (int i = 0; i < 10; i++) {
    if (c == digits[i]) {
      c = (uint8_t)('0' + i);
    }
  }
  if (!code && (c < ' ' || c > '~')) {
    return;
  }
  put(SDL_KEYDOWN, code ? code : SDL_SCANCODE_A);
  put(SDL_KEYUP, code ? code : SDL_SCANCODE_A);
  if (!code) {
    put(SDL_TEXTINPUT, 0);
    s_q[s_q_n - 1].text.text[0] = (char)c;
  }
}

/* One key from /dev/kbrd at a time: the game remembers only the last one
 * of a batch. */
static void read_kbd(int64_t now) {
  uint8_t c;
  while (s_kbd >= 0 && read(s_kbd, &c, 1) == 1) {
    if (KBD_IS_CHORD(c)) {
      continue; /* the system's */
    }
    if (g_text_input) {
      type_char(c);
      return;
    }
    for (int i = 0; i < NKEYS; i++) {
      if (KEYMAP[i].board != c) {
        continue;
      }
      bool repeat = !playing() && s_sent[i] == KEYMAP[i].menu && now - s_since[i] > REPEAT_US;
      if (!repeat && (s_sent[i] || now - s_seen[i] < ECHO_US || keyboard_key_down(c))) {
        continue;
      }
      if (playing()) {
        s_tap_end[i] = now + TAP_US;
      } else {
        put(SDL_KEYDOWN, KEYMAP[i].menu);
        put(SDL_KEYUP, KEYMAP[i].menu);
        return;
      }
    }
  }
}

static void poll_keys(void) {
  int64_t now = esp_timer_get_time();
  read_kbd(now);
  bool ours = !g_text_input && !keyboard_key_down(KEY_MK_F); /* F + key: the system's */
  for (int i = 0; i < NKEYS; i++) {
    bool held = keyboard_key_down(KEYMAP[i].board);
    if (held) {
      s_seen[i] = now;
    }
    bool down = held || now < s_tap_end[i];
    if (down == (s_sent[i] != 0)) {
      continue;
    }
    if (!down) {
      if (s_sent[i] != SWALLOWED) {
        put_key(SDL_KEYUP, s_sent[i]);
      }
      s_sent[i] = 0;
    } else if (!ours) {
      s_sent[i] = SWALLOWED;
    } else {
      s_since[i] = now;
      s_sent[i] = playing() ? KEYMAP[i].game : KEYMAP[i].menu;
      put_key(SDL_KEYDOWN, s_sent[i]);
    }
  }
}

int SDL_PollEvent(SDL_Event *e) {
  static bool more; /* a batch is being handed out: end it before the next */
  if (!more) {
    s_q_n = s_q_at = 0;
    poll_keys();
  }
  more = s_q_at < s_q_n;
  if (more) {
    *e = s_q[s_q_at++];
  }
  return more;
}

/* ---- the program ---- */

static void end(void) {
  beep_back();
  bool quiet = sound_stop();
  if (video_stop() && quiet) {
    heap_end();
  }
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  macjr_hal_display_t *d = macjr_tty_display(tty);
  if (!d || !d->blit_xrgb8888 || d->width_px < SCREEN_W || d->height_px < SCREEN_H) {
    printf("PRINCE_OF_PERSIA needs the board's display, %dx%d or larger\n", SCREEN_W, SCREEN_H);
    return 1;
  }
  atexit(end);
  beep_off();

  /* argv[0]: the game takes its folder from it, "." (PRINCE_DIR, compat.h) */
  static char *args[16] = {"./prince_of_persia"};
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
    printf("PRINCE_OF_PERSIA: no memory for the screen\n");
    return 1;
  }
  if (!sound_start()) {
    log_printf("no sound\n");
  }
  s_kbd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  g_argc = n;
  g_argv = args;
  enable_info_screen = 0; /* about SDLPoP.ini and mods: not here */
  pop_main();
  return 0;
}
