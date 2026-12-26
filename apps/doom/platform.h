/* What the port's files share. */
#ifndef DOOM_PLATFORM_H
#define DOOM_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The card's folder of the game: freedoom1.wad, default.cfg, doom.idx
 * (r_index.c), .savegame/ */
#define DOOM_DIR "/sdcard/DOOM"

/* libc.c: the program's memory, all given back by heap_end() */
void *dg_malloc_caps(size_t n, uint32_t caps);
void heap_end(void);

/* i_video.c: false: its task is still there and may use the memory */
bool video_stop(void);

/* sound.c: likewise */
bool sound_stop(void);
void sound_stats(void);

#endif
