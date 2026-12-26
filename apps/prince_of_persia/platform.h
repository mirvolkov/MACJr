/* What the port's own files share. */
#ifndef PRINCE_PLATFORM_H
#define PRINCE_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "macjr.h"

/* The card's folder of the game: prince.pak (tools/pack.py), the saved
 * games, the settings */
#define PRINCE_DIR "/sdcard/PRINCE"
#define PRINCE_PAK PRINCE_DIR "/prince.pak"

#define PRINCE_MUS PRINCE_DIR "/prince.mus" /* the music (tools/music.c) */

#define SCREEN_W 320
#define SCREEN_H 200

/* libc.c */
void *pop_malloc(size_t n); /* PSRAM; all of it is given back by heap_end() */
void *pop_calloc(size_t n, size_t size);
void pop_free(void *p);
size_t heap_used(void);
void heap_end(void);
bool pack_load(void); /* false: said why on the tty */
int log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* prince_of_persia.c */
void wait_monitor(void); /* until the system monitor closes: the game stands still */

/* sound.c */
bool sound_start(void);
bool sound_stop(void); /* false: a task or the speaker is stuck, the memory must stay */
void sound_hold(bool on);
void sound_stats(void); /* to the log */

/* video.c */
bool video_start(macjr_hal_display_t *d);
bool video_stop(void); /* false: the sender is stuck, its memory must stay */
struct SDL_Surface;
/* Show `s` with each colour less `by`, down to 0. In the levels it is only 192
 * rows high: the rest is `below`'s, as it is. */
void video_fade(struct SDL_Surface *s, int by, struct SDL_Surface *below);
void video_wait(void); /* until the display has it, and `s` may change */
extern bool g_video_stats; /* frame times to the log, every ten seconds */

#endif
