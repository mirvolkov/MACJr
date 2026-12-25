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

/* video.c */
bool video_start(macjr_hal_display_t *d);
bool video_stop(void); /* false: the sender is stuck, its memory must stay */
extern bool g_video_stats; /* frame times to the log, every ten seconds */

#endif
