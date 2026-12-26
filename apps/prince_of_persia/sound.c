/*
 * The game's sound, in place of the part of its seg009.c that wants SDL's
 * audio (apps/Makefile renames that part's functions out of the way).
 *
 * Three kinds, by the resource's type:
 *   digi      8-bit samples at 5-11 kHz: brought to RATE as they are played,
 *             from the 107 KB they are (the game's own way makes 8 MB of them)
 *   speaker   a list of notes for the PC speaker: square waves
 *   music     MIDI for an OPL chip. Playing that chip takes about a whole
 *             core, so the tunes are played beforehand (tools/music.c) into
 *             prince.mus on the card, and streamed from there. Without the
 *             file there is just no music.
 * As in the game: music and one digi sound mix, a speaker sound stops all.
 *
 * Two tasks on core 0: the mixer, which fills small buffers for the speaker
 * and sleeps while nothing plays, and the reader, which keeps 1.5 s of music
 * read ahead. The speaker calls back into this program: sound_stop() waits
 * for the last buffer before the program may go.
 *
 * prince.mus, little-endian:
 *   "POPMUS01", u32 rate, u32 count
 *   count x { u32 sound id, u32 offset (in the file), u32 samples }
 *   IMA ADPCM, 4 bits a sample, low half first, each tune from state 0, 0
 */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform.h"
#include "speaker.h"

#define RATE     22050
#define FRAMES   256 /* a buffer: 12 ms */
#define BUFS     3   /* the speaker's queue takes 4 */
#define RING     16384 /* bytes of music read ahead, a power of 2 */
#define CHUNK    4096  /* a read from the card */
#define PREROLL  4096  /* bytes before a tune starts */
#define SOUNDS   58
#define BEEP_AMP 4000 /* of 32767, the game's */

enum { T_SPEAKER = 0, T_DIGI = 1, T_MIDI = 2 }; /* a resource's first byte, & 7 */

/* The game's */
extern unsigned char is_sound_on, enable_music;
extern uint8_t *sound_pointers[SOUNDS];
void *load_from_opendats_alloc(int id, const char *ext, void *where, int *size);

static SemaphoreHandle_t s_lock; /* all below but the tasks' own */
static SemaphoreHandle_t s_wake; /* the mixer: something to play, or a buffer is free */
static SemaphoreHandle_t s_read; /* the reader: a tune, or room in the ring */
static volatile bool s_quit, s_hold;
static bool s_running;
static volatile bool s_mixing, s_reading; /* the tasks are there */
static uint32_t s_old_rate;

static struct {
  const uint8_t *p; /* NULL: not playing */
  uint32_t n, at, frac, step; /* frac and step: 16 bits after the point */
} s_digi;

static struct {
  const uint8_t *notes; /* NULL: not playing; 3 bytes each: u16 Hz, u8 length */
  uint32_t tempo;       /* the lengths' units in a second */
  uint32_t left;        /* samples of this note; 0: take the next one */
  uint32_t phase, step; /* the whole circle is 2^32; step 0: a rest */
} s_beep;

typedef struct {
  uint32_t id, offset, samples;
} tune_t;

static int s_mus = -1; /* prince.mus */
static tune_t s_tunes[SOUNDS];
static int s_tune_count;

static struct {
  const tune_t *t; /* NULL: not playing */
  uint32_t gen;    /* another one for each start: a read for the last is dropped */
  uint32_t left;   /* samples to play */
  uint32_t got;    /* bytes read from the card */
  uint32_t in, out; /* bytes put into the ring and taken from it, ever */
  bool started;    /* the preroll is there */
  int pred, index; /* the decoder's */
  bool high;       /* the byte's other half is next */
} s_music;
static uint8_t *s_ring;

static struct {
  int buffers, starved;
  volatile int peak;
} s_stats;

/* ---- the mixer ---- */

static int16_t s_buf[BUFS][FRAMES];
static int32_t s_acc[FRAMES];
static volatile uint32_t s_done; /* buffers the speaker is through with */
static uint32_t s_given;

static void on_done(void *ctx, esp_err_t r) {
  (void)ctx, (void)r;
  s_done++;
  xSemaphoreGive(s_wake);
}

static void mix_digi(void) {
  bool loud = is_sound_on;
  for (int i = 0; i < FRAMES; i++) {
    if (s_digi.at >= s_digi.n) {
      s_digi.p = NULL;
      return;
    }
    int a = s_digi.p[s_digi.at] - 128;
    int b = s_digi.at + 1 < s_digi.n ? s_digi.p[s_digi.at + 1] - 128 : a;
    if (loud) {
      s_acc[i] += a * 256 + (((b - a) * (int)s_digi.frac) >> 8);
    }
    s_digi.frac += s_digi.step;
    s_digi.at += s_digi.frac >> 16;
    s_digi.frac &= 0xFFFF;
  }
}

static void mix_beep(void) {
  bool loud = is_sound_on;
  for (int i = 0; i < FRAMES;) {
    if (!s_beep.left) {
      uint32_t hz = s_beep.notes[0] | s_beep.notes[1] << 8;
      if (hz == 0x12) { /* the end */
        s_beep.notes = NULL;
        return;
      }
      s_beep.left = s_beep.notes[2] * RATE / s_beep.tempo;
      s_beep.step = hz > 1 ? (uint32_t)(((uint64_t)hz << 32) / RATE) : 0;
      s_beep.notes += 3;
      continue;
    }
    if (s_beep.step && loud) {
      s_acc[i] += s_beep.phase >> 31 ? -BEEP_AMP : BEEP_AMP;
    }
    s_beep.phase += s_beep.step;
    s_beep.left--;
    i++;
  }
}

static const int16_t STEPS[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t INDEX[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

static int adpcm(int code) {
  int step = STEPS[s_music.index];
  int d = step >> 3;
  d += code & 4 ? step : 0;
  d += code & 2 ? step >> 1 : 0;
  d += code & 1 ? step >> 2 : 0;
  int v = s_music.pred + (code & 8 ? -d : d);
  s_music.pred = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
  int x = s_music.index + INDEX[code & 7];
  s_music.index = x < 0 ? 0 : x > 88 ? 88 : x;
  return s_music.pred;
}

static void mix_music(void) {
  bool loud = is_sound_on && enable_music;
  uint32_t have = s_music.in - s_music.out;
  if (!s_music.started) {
    if (have < PREROLL && s_music.got < (s_music.t->samples + 1) / 2) {
      return;
    }
    s_music.started = true;
  }
  for (int i = 0; i < FRAMES; i++) {
    if (!s_music.left) {
      s_music.t = NULL;
      return;
    }
    if (s_music.in == s_music.out) {
      s_stats.starved++;
      s_music.started = false; /* the card is slow: gather some first */
      return;
    }
    uint8_t b = s_ring[s_music.out % RING];
    int v = adpcm(s_music.high ? b >> 4 : b & 15);
    s_music.out += s_music.high;
    s_music.high = !s_music.high;
    s_music.left--;
    if (loud) {
      s_acc[i] += v;
    }
  }
}

static bool lock(void) {
  /* The game's task may have been killed holding it: don't wait forever */
  return xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE;
}

static bool sounding(void) {
  return s_digi.p || s_beep.notes || s_music.t;
}

/* Mix the next buffer; false: nothing plays */
static bool mix(int16_t *out) {
  if (s_hold || !lock()) {
    return false;
  }
  bool on = sounding();
  if (on) {
    memset(s_acc, 0, sizeof s_acc);
    if (s_digi.p) {
      mix_digi();
    } else if (s_beep.notes) {
      mix_beep();
    }
    if (s_music.t) {
      mix_music();
    }
  }
  bool more = s_music.t && s_music.in - s_music.out <= RING - CHUNK;
  xSemaphoreGive(s_lock);
  if (more) {
    xSemaphoreGive(s_read);
  }
  if (!on) {
    return false;
  }
  int peak = s_stats.peak;
  for (int i = 0; i < FRAMES; i++) {
    int32_t v = s_acc[i];
    v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
    peak = v > peak ? v : -v > peak ? -v : peak;
    out[i] = (int16_t)v;
  }
  s_stats.peak = peak;
  s_stats.buffers++;
  return true;
}

static void mixer(void *arg) {
  (void)arg;
  while (!s_quit) {
    if (s_given - s_done >= BUFS) {
      xSemaphoreTake(s_wake, portMAX_DELAY);
      continue;
    }
    int16_t *out = s_buf[s_given % BUFS];
    if (!mix(out)) {
      xSemaphoreTake(s_wake, pdMS_TO_TICKS(100));
      continue;
    }
    s_given++;
    while (speaker_write(out, FRAMES, on_done, NULL) != ESP_OK) { /* its queue is full: a beep */
      if (s_quit) {
        s_given--;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  s_mixing = false;
  vTaskDelete(NULL);
}

/* ---- the reader ---- */

static void reader(void *arg) {
  uint8_t *chunk = arg;
  while (!s_quit) {
    xSemaphoreTake(s_read, portMAX_DELAY);
    while (!s_quit && lock()) {
      const tune_t *t = s_music.t;
      uint32_t gen = s_music.gen, got = s_music.got;
      uint32_t want = t ? (t->samples + 1) / 2 - got : 0;
      bool room = s_music.in - s_music.out <= RING - CHUNK;
      xSemaphoreGive(s_lock);
      if (!want || !room) {
        break;
      }
      want = want < CHUNK ? want : CHUNK;
      lseek(s_mus, (off_t)(t->offset + got), SEEK_SET);
      ssize_t n = read(s_mus, chunk, want);
      if (!lock()) {
        break;
      }
      if (s_music.t && s_music.gen == gen) {
        if (n <= 0) {
          s_music.t = NULL; /* the card is gone: the tune is over */
        } else {
          for (ssize_t i = 0; i < n; i++) {
            s_ring[(s_music.in + (uint32_t)i) % RING] = chunk[i];
          }
          s_music.in += (uint32_t)n;
          s_music.got += (uint32_t)n;
        }
      }
      xSemaphoreGive(s_lock);
    }
  }
  s_reading = false;
  vTaskDelete(NULL);
}

/* ---- the game's functions ---- */

/* The resource as it is; the types' own formats are read when they play. */
void *load_sound(int id) {
  return load_from_opendats_alloc(id + 10000, "bin", NULL, NULL);
}

void free_sound(void *sound) {
  pop_free(sound);
}

void stop_sounds(void) {
  if (s_running && lock()) {
    s_digi.p = NULL;
    s_beep.notes = NULL;
    s_music.t = NULL;
    xSemaphoreGive(s_lock);
  }
}

int check_sound_playing(void) {
  return s_running && sounding();
}

static uint32_t le16(const uint8_t *p) {
  return p[0] | (uint32_t)p[1] << 8;
}

/* d: u16 rate, then either u16 samples, u16 ?, u8 bits (the game's 1.0 and
 * 1.1), or u8 bits, u16 samples, u16 ?, u16 ? (1.3, 1.4) */
static void play_digi(const uint8_t *d) {
  bool old = d[6] == 8;
  uint32_t rate = le16(d);
  s_digi.p = d + (old ? 7 : 9);
  s_digi.n = le16(d + (old ? 2 : 3));
  s_digi.at = s_digi.frac = 0;
  s_digi.step = (rate << 16) / RATE;
}

static void play_speaker(const uint8_t *d) {
  uint32_t tempo = le16(d);
  s_digi.p = NULL;
  s_music.t = NULL;
  s_beep.tempo = tempo ? tempo : 1;
  s_beep.left = 0;
  s_beep.notes = d + 2;
}

static void play_music(const uint8_t *sound) {
  s_music.t = NULL;
  for (int i = 0; i < s_tune_count; i++) {
    if (sound_pointers[s_tunes[i].id] == sound) {
      s_music.gen++;
      s_music.left = s_tunes[i].samples;
      s_music.got = s_music.in = s_music.out = 0;
      s_music.started = s_music.high = false;
      s_music.pred = s_music.index = 0;
      s_music.t = &s_tunes[i];
    }
  }
}

void play_sound_from_buffer(const uint8_t *sound) {
  if (!s_running || !sound || !lock()) {
    return;
  }
  int type = sound[0] & 7;
  if (type == T_SPEAKER) {
    play_speaker(sound + 1);
  } else if (type == T_DIGI) {
    play_digi(sound + 1);
  } else if (type == T_MIDI) {
    play_music(sound);
  }
  xSemaphoreGive(s_lock);
  xSemaphoreGive(s_read);
  xSemaphoreGive(s_wake);
}

/* ---- start and stop ---- */

void sound_hold(bool on) {
  s_hold = on;
  if (!on && s_running) {
    xSemaphoreGive(s_wake);
  }
}

void sound_stats(void) {
  log_printf("sound: %d buffers, peak %d, music starved %d times\n", s_stats.buffers, s_stats.peak, s_stats.starved);
  memset(&s_stats, 0, sizeof s_stats);
}

static void music_open(void) {
  struct {
    char magic[8];
    uint32_t rate, count;
  } h;
  s_mus = open(PRINCE_MUS, O_RDONLY);
  if (s_mus < 0) {
    log_printf("no %s: no music\n", PRINCE_MUS);
    return;
  }
  off_t size = lseek(s_mus, 0, SEEK_END);
  lseek(s_mus, 0, SEEK_SET);
  bool ok = read(s_mus, &h, sizeof h) == sizeof h && memcmp(h.magic, "POPMUS01", 8) == 0 && h.rate == RATE &&
            h.count <= SOUNDS && read(s_mus, s_tunes, h.count * sizeof(tune_t)) == (ssize_t)(h.count * sizeof(tune_t));
  for (uint32_t i = 0; ok && i < h.count; i++) {
    const tune_t *t = &s_tunes[i];
    ok = t->id < SOUNDS && t->offset <= size && (t->samples + 1) / 2 <= size - t->offset;
  }
  if (!ok) {
    log_printf("%s is damaged: no music\n", PRINCE_MUS);
    return;
  }
  s_tune_count = (int)h.count;
}

static bool task(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, int prio, volatile bool *there) {
  *there = true;
  if (xTaskCreatePinnedToCore(fn, name, stack, arg, prio, NULL, 0) != pdPASS) {
    *there = false;
    return false;
  }
  return true;
}

bool sound_start(void) {
  s_lock = xSemaphoreCreateMutex();
  s_wake = xSemaphoreCreateBinary();
  s_read = xSemaphoreCreateBinary();
  s_ring = pop_malloc(RING);
  uint8_t *chunk = pop_malloc(CHUNK);
  if (!s_lock || !s_wake || !s_read || !s_ring || !chunk) {
    return false;
  }
  s_old_rate = speaker_sample_rate();
  if (speaker_set_sample_rate(RATE) != ESP_OK) {
    return false;
  }
  music_open();
  s_running = true;
  /* The mixer goes before the display's sender (5): it is short, and late
   * is heard */
  return task(mixer, "prince_mix", 3072, NULL, 6, &s_mixing) && task(reader, "prince_mus", 4096, chunk, 4, &s_reading);
}

bool sound_stop(void) {
  if (s_running) {
    s_running = false;
    s_quit = true;
    /* The tasks, and the buffers of ours the speaker still has */
    for (int i = 0; s_mixing || s_reading || s_done != s_given; i++) {
      if (i == 400) {
        return false;
      }
      xSemaphoreGive(s_wake);
      xSemaphoreGive(s_read);
      vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(5)); /* past the tasks' last lines, and the callback's */
    speaker_set_sample_rate(s_old_rate);
  }
  if (s_mus >= 0) {
    close(s_mus);
    s_mus = -1;
  }
  SemaphoreHandle_t all[] = {s_lock, s_wake, s_read};
  for (int i = 0; i < 3; i++) {
    if (all[i]) {
      vSemaphoreDelete(all[i]);
    }
  }
  return true;
}
