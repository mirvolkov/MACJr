/*
 * The game's music for the board (runs on the PC): every MIDI tune of
 * SDLPoP's data, played by the game's own midi.c and OPL chip (opl3.c),
 * to one file of 4-bit samples. See ../sound.c for its layout.
 *
 *   popmusic DATA_DIR OUT [WAV_DIR]     (apps/Makefile: build/prince.mus)
 *
 * WAV_DIR: also a .wav of each tune, decoded back from the file's samples.
 * The tunes are the original game's (copyrighted): keep the file out of the
 * repository.
 */
#include "common.h"
#include <math.h>

#define RATE 22050

/* What midi.c takes from the rest of the game */
short midi_playing;
word current_sound;
byte is_sound_on, enable_music;
SDL_AudioSpec *digi_audiospec;
int digi_unavailable;
void midi_callback(void *arg, Uint8 *stream, int len);
void init_digi(void) {}
void quit(int code) { exit(code); }
dat_type *open_dat(const char *name, int drive) { return NULL; }
void close_dat(dat_type *d) {}

static const char *s_data;

static byte *slurp(const char *name, int *size) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", s_data, name);
  FILE *f = fopen(path, "rb");
  if (!f) {
    perror(path);
    exit(1);
  }
  fseek(f, 0, SEEK_END);
  *size = (int)ftell(f);
  rewind(f);
  byte *p = malloc(*size + 1);
  if (fread(p, 1, *size, f) != *size) {
    exit(1);
  }
  fclose(f);
  return p;
}

/* Only the instruments (resource 1) are asked for */
void *load_from_opendats_alloc(int id, const char *ext, data_location *where, int *size) {
  return slurp("PRINCE/res1.bin", size);
}

static const int STEPS[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int INDEX[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

/* One sample's code; pred and index go on as the board's decoder has them */
static int encode(int v, int *pred, int *index) {
  int step = STEPS[*index], d = v - *pred, code = 0;
  if (d < 0) {
    code = 8;
    d = -d;
  }
  int got = step >> 3;
  if (d >= step) {
    code |= 4, d -= step, got += step;
  }
  if (d >= step >> 1) {
    code |= 2, d -= step >> 1, got += step >> 1;
  }
  if (d >= step >> 2) {
    code |= 1, got += step >> 2;
  }
  int p = *pred + (code & 8 ? -got : got);
  *pred = p > 32767 ? 32767 : p < -32768 ? -32768 : p;
  int i = *index + INDEX[code & 7];
  *index = i < 0 ? 0 : i > 88 ? 88 : i;
  return code;
}

static void wav(const char *dir, int id, const short *s, dword n) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%d.wav", dir, id);
  FILE *f = fopen(path, "wb");
  if (!f) {
    perror(path);
    exit(1);
  }
  struct {
    char riff[4]; dword size; char wave[8]; dword sixteen; word pcm, channels; dword rate, bps; word align, bits;
    char data[4]; dword bytes;
  } h = {"RIFF", n * 2 + 36, "WAVEfmt ", 16, 1, 1, RATE, RATE * 2, 2, 16, "data", n * 2};
  memcpy(h.riff, "RIFF", 4);
  fwrite(&h, sizeof h, 1, f);
  fwrite(s, 2, n, f);
  fclose(f);
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: popmusic DATA_DIR OUT [WAV_DIR]\n");
    return 1;
  }
  s_data = argv[1];
  static SDL_AudioSpec spec = {.freq = RATE, .channels = 2, .format = AUDIO_S16SYS};
  digi_audiospec = &spec;
  is_sound_on = enable_music = 1;

  struct { dword id, offset, samples; } tunes[58];
  dword count = 0, body = 0;
  static byte *data[58];
  double seconds = 0, err = 0, sig = 0;
  int top = 0;
  const char *dats[] = {"MIDISND1.DAT", "MIDISND2.DAT"};
  for (int d = 0; d < 2; d++) {
    int size;
    byte *dat = slurp(dats[d], &size);
    dword table;
    memcpy(&table, dat, 4);
    word n;
    memcpy(&n, dat + table, 2);
    for (int i = 0; i < n; i++) {
      word res, len;
      dword at;
      byte *e = dat + table + 2 + i * 8;
      memcpy(&res, e, 2), memcpy(&at, e + 2, 4), memcpy(&len, e + 6, 2);
      int id = res - 10000;
      sound_buffer_type *s = calloc(1, len + 16);
      memcpy(s, dat + at + 1, len); /* after the checksum */
      if (id < 0 || id >= 58 || (s->type & 7) != sound_midi) {
        continue;
      }
      /* The tempo of some tunes is corrected by id; the intro's story (55)
       * plays while the title's (54) is still the "current" one. */
      current_sound = id == sound_55_story_1_absence ? sound_54_intro_music : id;
      play_midi_sound(s);
      dword cap = 0, k = 0;
      short *pcm = NULL;
      while (midi_playing) {
        short block[2 * 256] = {0};
        midi_callback(NULL, (Uint8 *)block, sizeof block);
        if (k + 256 > cap) {
          pcm = realloc(pcm, (cap = cap * 2 + 4096) * 2);
        }
        for (int j = 0; j < 256; j++) {
          pcm[k++] = (short)((block[2 * j] + block[2 * j + 1]) / 2);
        }
      }
      byte *out = data[count] = calloc(1, k / 2 + 1);
      int pred = 0, index = 0;
      for (dword j = 0; j < k; j++) {
        top = abs(pcm[j]) > top ? abs(pcm[j]) : top;
        out[j / 2] |= encode(pcm[j], &pred, &index) << (j & 1 ? 4 : 0);
        sig += (double)pcm[j] * pcm[j];
        err += (double)(pcm[j] - pred) * (pcm[j] - pred);
        pcm[j] = (short)pred;
      }
      if (argc > 3) {
        wav(argv[3], id, pcm, k);
      }
      tunes[count].id = id, tunes[count].samples = k, tunes[count].offset = body;
      body += (k + 1) / 2;
      seconds += (double)k / RATE;
      count++;
    }
  }
  FILE *f = fopen(argv[2], "wb");
  if (!f) {
    perror(argv[2]);
    return 1;
  }
  dword head[2] = {RATE, count};
  fwrite("POPMUS01", 8, 1, f);
  fwrite(head, 8, 1, f);
  for (dword i = 0; i < count; i++) {
    tunes[i].offset += 16 + count * 12;
  }
  fwrite(tunes, 12, count, f);
  for (dword i = 0; i < count; i++) {
    fwrite(data[i], (tunes[i].samples + 1) / 2, 1, f);
  }
  if (fclose(f) != 0) {
    perror(argv[2]);
    return 1;
  }
  printf("%s: %u tunes, %.0f s, %u bytes; peak %d, coding noise %.0f dB below the music\n", argv[2], count, seconds,
         body + 16 + count * 12, top, 10 * log10(sig / err));
  return 0;
}
