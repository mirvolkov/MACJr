/* The music player (music.c): MIDI data in, samples out. Not locked: sound.c
 * does that. */
#ifndef DOOM_MUSIC_H
#define DOOM_MUSIC_H

#include <stdbool.h>
#include <stdint.h>

#define MUSIC_GENMIDI_SIZE 11908 /* the WAD's GENMIDI lump, at least */

/* `genmidi` is the lump, kept as it is; false: not one */
bool music_init(const uint8_t *genmidi, uint32_t rate);
/* Start a MIDI file (format 0 or 1), read from `data` as it plays; false:
 * not one. NULL stops. */
bool music_play(const uint8_t *data, uint32_t len, bool loop);
bool music_playing(void);
void music_volume(int volume); /* 0..127 */
void music_quiet(void);        /* all notes off at once (pause) */
/* Add the next n samples to acc; n a multiple of MUSIC_BLOCK */
#define MUSIC_BLOCK 32
void music_render(int32_t *acc, int n);

#endif
