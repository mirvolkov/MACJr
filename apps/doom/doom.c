/*
 * DOOM.ELF -- id Software's DOOM (GPL-2, through doomgeneric in
 * vendor/doomgeneric) on the board's display and MK-52 keys. This file is
 * the platform layer doomgeneric asks for: the screen, the clock, the keys.
 *
 * The game data is Freedoom (freedoom.github.io, BSD): its freedoom1.wad on
 * the card in DOOM_DIR, where the game also keeps its configuration and
 * saved games. Other arguments go to the engine as they are (-warp 1 1,
 * -skill 3, ...); -fps logs the frame rate and where the time goes.
 *
 * The screen is i_video.c's (in place of doomgeneric's): the engine draws
 * in internal SRAM and a task on the other core sends the frames. One of
 * the agreed exceptions to console-only apps: it draws on the display HAL;
 * a display smaller than 320x200 (an EXPLORER window) is refused.
 *
 * The sound, effects and music, is sound.c's and music.c's; r_index.c makes
 * the start short.
 *
 * The keys (keyboard_key_down(), polled: the engine needs to know when a
 * key is let go):
 *   5 / 2   forward / back (menu: up / down)
 *   1 / 3   strafe left / right
 *   x / ÷   turn left / right
 *   В↑      fire and use (doors, switches); in the menu Enter, and yes
 *           to "quit?"
 *   Cx      the menu (Esc)
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "doomgeneric.h"
#include "doomkeys.h"
#include "keyboard.h"
#include "logdev.h"
#include "macjr.h"
#include "monitor.h"
#include "platform.h"
#include "speaker.h"

#define DOOM_IWAD DOOM_DIR "/freedoom1.wad"

MACJR_STACK(64 * 1024);

extern int key_menu_confirm; /* m_controls.c */
extern int myargc;           /* m_argv.c */
extern char **myargv;
void M_FindResponseFile(void);
void D_DoomMain(void);
bool dg_video_init(macjr_hal_display_t *d); /* i_video.c */

/* doomgeneric's entry points that its own i_video.c used and ours doesn't */
pixel_t *DG_ScreenBuffer = NULL;

void DG_Init(void) {
}

void DG_DrawFrame(void) {
}

void DG_SetWindowTitle(const char *title) {
  (void)title;
}

/* ---- the clock ---- */

void DG_SleepMs(uint32_t ms) {
  sys_delay(ms);
}

uint32_t DG_GetTicksMs(void) {
  return sys_millis();
}

/* ---- the key beep ---- */

/* The system's beep on every key press: volume 0 while the game runs, as it
 * was once it ends (however it ends) or while the monitor covers it. */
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

/* The game runs on under the monitor: follow it from the key polling. */
static void beep_update(void) {
  bool ours = s_beep_volume >= 0;
  if (monitor_is_open() == ours) {
    ours ? beep_back() : beep_off();
  }
}

/* ---- the keys ---- */

/* Each board key and the engine keys it stands for, in the order they are
 * sent (В↑: Enter first, so a "quit?" prompt takes it before the rest). */
static const struct {
  uint8_t board;
  uint8_t keys[3];
} KEYMAP[] = {
    {KEY_MK_5, {KEY_UPARROW}},
    {KEY_MK_2, {KEY_DOWNARROW}},
    {KEY_MK_1, {KEY_STRAFE_L}},
    {KEY_MK_3, {KEY_STRAFE_R}},
    {KEY_MK_MUL, {KEY_LEFTARROW}},
    {KEY_MK_DIV, {KEY_RIGHTARROW}},
    {KEY_MK_ENTER, {KEY_ENTER, KEY_FIRE, KEY_USE}},
    {KEY_ESC, {KEY_ESCAPE}},
};
#define NKEYS ((int)(sizeof(KEYMAP) / sizeof(KEYMAP[0])))

static bool s_down[NKEYS];

/* Events waiting for the engine: (pressed << 8) | key. */
static uint16_t s_queue[32];
static int s_qhead, s_qtail;

static void post(int pressed, uint8_t key) {
  int next = (s_qtail + 1) % 32;
  if (next != s_qhead) {
    s_queue[s_qtail] = (uint16_t)((pressed << 8) | key);
    s_qtail = next;
  }
}

int DG_GetKey(int *pressed, unsigned char *key) {
  /* В↑ answers "quit?": Enter is the confirm key (set here, after the
   * engine has read its configuration, which could name another) */
  key_menu_confirm = KEY_ENTER;
  beep_update();
  if (s_qhead == s_qtail) {
    for (int i = 0; i < NKEYS; i++) {
      bool down = keyboard_key_down(KEYMAP[i].board);
      if (down != s_down[i]) {
        s_down[i] = down;
        for (int k = 0; k < 3 && KEYMAP[i].keys[k]; k++) {
          post(down, KEYMAP[i].keys[k]);
        }
      }
    }
  }
  if (s_qhead == s_qtail) {
    return 0;
  }
  uint16_t e = s_queue[s_qhead];
  s_qhead = (s_qhead + 1) % 32;
  *pressed = e >> 8;
  *key = (unsigned char)e;
  return 1;
}

/* ---- the program ---- */

/* However the game ends: its tasks first, then what they used */
static void end(void) {
  beep_back();
  bool quiet = sound_stop();
  if (video_stop() && quiet) {
    heap_end();
  }
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  macjr_hal_display_t *d = macjr_tty_display(tty);
  if (!d || !d->blit_xrgb8888) {
    printf("DOOM needs the board's display\n");
    return 1;
  }
  if (d->width_px < DOOMGENERIC_RESX || d->height_px < DOOMGENERIC_RESY) {
    printf("DOOM needs %dx%d pixels, the display has %dx%d\n", DOOMGENERIC_RESX, DOOMGENERIC_RESY,
           d->width_px, d->height_px);
    return 1;
  }
  atexit(end);
  beep_off();
  if (!dg_video_init(d)) {
    printf("DOOM: no memory for the screen\n");
    return 1;
  }

  mkdir(DOOM_DIR "/.savegame", 0755); /* where the engine saves (libc.c: relative to DOOM_DIR) */

  /* the engine's arguments: the IWAD, then ours */
  static char *args[32];
  int n = 0;
  args[n++] = "doom";
  args[n++] = "-iwad";
  args[n++] = DOOM_IWAD;
  bool mb = false;
  for (int i = 1; i < argc; i++) {
    mb |= strcmp(argv[i], "-mb") == 0;
  }
  if (!mb) { /* the engine's heap: 5 MiB in one block of PSRAM (its default 6 may not fit) */
    args[n++] = "-mb";
    args[n++] = "5";
  }
  for (int i = 1; i < argc && n < 31; i++) {
    args[n++] = argv[i];
  }
  args[n] = NULL;

  /* doomgeneric_Create, without its 256 KB RGB screen ours doesn't use */
  myargc = n;
  myargv = args;
  M_FindResponseFile();
  uint32_t t0 = sys_millis();
  D_DoomMain(); /* the setup and the first tic */
  log_write(LOG_INFO, "doom", "started in %u ms", (unsigned)(sys_millis() - t0));
  for (;;) {
    doomgeneric_Tick(); /* the game ends through exit() */
  }
  return 0;
}
