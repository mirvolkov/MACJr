/*
 * The game's sound: the engine's two sound modules (i_sound.h), effects and
 * music, for the speaker.
 *
 *   effects   the WAD's DS* lumps, 8 bits at 11 to 44 kHz, brought to RATE as
 *             they are played. A sound is read from the card when it is first
 *             heard and stays in memory (all of Freedoom's are 1.4 MB). One
 *             speaker, so no left and right.
 *   music     the D_* lumps, MIDI or DOOM's own MUS (the engine converts it),
 *             through music.c
 *
 * The mixer is a task on core 0: it fills small buffers for the speaker and
 * sleeps while nothing plays. It only reads memory; the card is the game
 * task's. The speaker calls back into this program: sound_stop() waits for
 * the last buffer before the program may go.
 */
#include <string.h>

#include "doomtype.h"
#include "i_sound.h"
#include "m_misc.h"
#include "memio.h"
#include "mus2mid.h"
#include "w_wad.h"
#include "z_zone.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "music.h"
#include "platform.h"
#include "speaker.h"

#define RATE     22050
#define FRAMES   256 /* a buffer: 12 ms */
#define BUFS     3   /* the speaker's queue takes 4 */
#define CHANNELS 16  /* the engine uses 8 (snd_channels) */
#define KEEP_FREE (512 * 1024) /* PSRAM the kept effects leave to others */

/* What the engine's settings file names (m_config.c) */
int use_libsamplerate = 0;
float libsamplerate_scale = 1.0f;

static SemaphoreHandle_t s_lock; /* what plays: s_ch, music.c, s_paused */
static SemaphoreHandle_t s_wake; /* the mixer: something to play, or a buffer is free */
static volatile bool s_quit, s_mixing;
static bool s_running, s_music_ok, s_paused;
static uint32_t s_old_rate;

/* An effect in memory (sfxinfo_t.driver_data) */
typedef struct {
  uint32_t n, step; /* samples; their rate over RATE, 16 bits after the point */
  uint8_t data[];
} sfx_t;

static struct {
  const sfx_t *s; /* NULL: not playing */
  uint32_t at, frac;
  int vol; /* 0..127 */
} s_ch[CHANNELS];

static struct {
  int buffers, peak, us, worst;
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

static void mix_effect(int c) {
  const sfx_t *s = s_ch[c].s;
  uint32_t at = s_ch[c].at, frac = s_ch[c].frac;
  int vol = s_ch[c].vol;
  for (int i = 0; i < FRAMES; i++) {
    if (at + 1 >= s->n) {
      s_ch[c].s = NULL;
      return;
    }
    int a = s->data[at] - 128, b = s->data[at + 1] - 128;
    s_acc[i] += ((a * 256 + (((b - a) * (int)(frac >> 8)))) * vol) >> 7;
    frac += s->step;
    at += frac >> 16;
    frac &= 0xFFFF;
  }
  s_ch[c].at = at;
  s_ch[c].frac = frac;
}

/* Mix the next buffer; false: nothing plays */
static bool mix(int16_t *out) {
  /* The game's task may have been killed holding it: don't wait forever */
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  int64_t t0 = esp_timer_get_time();
  bool on = false;
  memset(s_acc, 0, sizeof s_acc);
  if (music_playing() && !s_paused) {
    on = true;
    music_render(s_acc, FRAMES);
  }
  for (int c = 0; c < CHANNELS; c++) {
    if (s_ch[c].s) {
      on = true;
      mix_effect(c);
    }
  }
  xSemaphoreGive(s_lock);
  if (!on) {
    return false;
  }
  for (int i = 0; i < FRAMES; i++) {
    int32_t v = s_acc[i];
    int32_t a = v < 0 ? -v : v;
    s_stats.peak = a > s_stats.peak ? a : s_stats.peak;
    if (a > 20000) { /* bend the loudest instead of cutting them off */
      a = 20000 + (a - 20000) / 3;
      a = a > 32767 ? 32767 : a;
      v = v < 0 ? -a : a;
    }
    out[i] = (int16_t)v;
  }
  int us = (int)(esp_timer_get_time() - t0);
  s_stats.us += us;
  s_stats.worst = us > s_stats.worst ? us : s_stats.worst;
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
    while (speaker_write(out, FRAMES, on_done, NULL) != ESP_OK) { /* its queue is full */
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

static void lock(void) {
  xSemaphoreTake(s_lock, portMAX_DELAY); /* the mixer has it for a few ms at most */
}

static void unlock(void) {
  xSemaphoreGive(s_lock);
  xSemaphoreGive(s_wake);
}

/* ---- start and stop ---- */

static bool sound_start(void) {
  if (s_running) {
    return true;
  }
  s_lock = xSemaphoreCreateMutex();
  s_wake = xSemaphoreCreateBinary();
  if (!s_lock || !s_wake) {
    return false;
  }
  s_old_rate = speaker_sample_rate();
  if (speaker_set_sample_rate(RATE) != ESP_OK) {
    return false;
  }
  s_running = s_mixing = true;
  /* Before the display's sender (5): it is short, and late is heard */
  if (xTaskCreatePinnedToCore(mixer, "doom_mix", 4096, NULL, 6, NULL, 0) != pdPASS) {
    s_mixing = false;
    return false;
  }
  return true;
}

bool sound_stop(void) {
  if (s_running) {
    s_running = false;
    s_quit = true;
    /* The task, and the buffers of ours the speaker still has */
    for (int i = 0; s_mixing || s_done != s_given; i++) {
      if (i == 400) {
        return false;
      }
      xSemaphoreGive(s_wake);
      vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(5)); /* past the task's last lines, and the callback's */
    speaker_set_sample_rate(s_old_rate);
  }
  if (s_lock) {
    vSemaphoreDelete(s_lock);
    s_lock = NULL;
  }
  if (s_wake) {
    vSemaphoreDelete(s_wake);
    s_wake = NULL;
  }
  return true;
}

void sound_stats(void) {
  int n = s_stats.buffers ? s_stats.buffers : 1;
  printf("sound: %d buffers of %d us, mixed in %d us, at worst %d, peak %d\n", s_stats.buffers,
         FRAMES * 1000000 / RATE, s_stats.us / n, s_stats.worst, s_stats.peak);
  memset(&s_stats, 0, sizeof s_stats);
}

/* ---- the effects ---- */

static boolean fx_init(boolean use_sfx_prefix) {
  (void)use_sfx_prefix;
  return sound_start();
}

static void shutdown(void) {
  if (s_running) {
    lock();
    memset(s_ch, 0, sizeof s_ch);
    music_play(NULL, 0, false);
    unlock();
  }
}

static int fx_lump(sfxinfo_t *sfx) {
  char name[9];
  M_snprintf(name, sizeof name, "ds%s", (sfx->link ? sfx->link : sfx)->name);
  return W_CheckNumForName(name);
}

/* The effect's samples, read the first time; NULL: none, or no memory */
static const sfx_t *fx_load(sfxinfo_t *sfx) {
  if (sfx->link) {
    sfx = sfx->link;
  }
  if (sfx->driver_data) {
    return sfx->driver_data;
  }
  int lump = fx_lump(sfx);
  if (lump < 0) {
    return NULL;
  }
  int size = W_LumpLength(lump);
  if (size < 8 + 32 + 2 || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < (size_t)size + KEEP_FREE) {
    return NULL;
  }
  sfx_t *s = malloc(sizeof *s + (size_t)size);
  if (!s) {
    return NULL;
  }
  /* u16 3, u16 rate, u32 samples, of them 16 of padding at both ends */
  W_ReadLump(lump, s->data);
  uint32_t rate = s->data[2] | s->data[3] << 8;
  uint32_t n = s->data[4] | s->data[5] << 8 | s->data[6] << 16 | (uint32_t)s->data[7] << 24;
  if (s->data[0] != 3 || s->data[1] != 0 || n > (uint32_t)size - 8 || n <= 32 + 2) {
    free(s);
    return NULL;
  }
  s->n = n - 32;
  s->step = (rate << 16) / RATE;
  memmove(s->data, s->data + 8 + 16, s->n);
  sfx->driver_data = s;
  return s;
}

static void fx_params(int channel, int vol, int sep) {
  (void)sep;
  if (channel >= 0 && channel < CHANNELS) {
    s_ch[channel].vol = vol;
  }
}

static int fx_play(sfxinfo_t *sfx, int channel, int vol, int sep) {
  (void)sep;
  if (channel < 0 || channel >= CHANNELS) {
    return -1;
  }
  const sfx_t *s = fx_load(sfx);
  lock();
  s_ch[channel].s = s;
  s_ch[channel].at = s_ch[channel].frac = 0;
  s_ch[channel].vol = vol;
  unlock();
  return s ? channel : -1;
}

static void fx_stop(int channel) {
  if (channel >= 0 && channel < CHANNELS) {
    lock();
    s_ch[channel].s = NULL;
    unlock();
  }
}

static boolean fx_playing(int channel) {
  return channel >= 0 && channel < CHANNELS && s_ch[channel].s != NULL;
}

static void fx_update(void) {
}

static snddevice_t s_devices[] = {SNDDEVICE_SB, SNDDEVICE_PCSPEAKER, SNDDEVICE_ADLIB, SNDDEVICE_PAS, SNDDEVICE_GUS,
                                  SNDDEVICE_WAVEBLASTER, SNDDEVICE_SOUNDCANVAS, SNDDEVICE_GENMIDI, SNDDEVICE_AWE32};
#define NDEVICES ((int)(sizeof s_devices / sizeof s_devices[0]))

sound_module_t DG_sound_module = {
    s_devices, NDEVICES, fx_init, shutdown, fx_lump, fx_update, fx_params, fx_play, fx_stop, fx_playing, NULL,
};

/* ---- the music ---- */

typedef struct {
  MEMFILE *converted; /* from MUS; NULL: the lump was MIDI */
  const uint8_t *data;
  uint32_t len;
} song_t;

static boolean mus_init(void) {
  int lump = W_CheckNumForName("GENMIDI");
  if (!sound_start() || lump < 0 || W_LumpLength(lump) < 8 + 175 * 36) {
    printf("no GENMIDI in the WAD: no music\n");
    return false;
  }
  uint8_t *g = malloc((size_t)W_LumpLength(lump));
  if (g) {
    W_ReadLump(lump, g);
    lock();
    s_music_ok = music_init(g, RATE);
    unlock();
  }
  return s_music_ok;
}

static void mus_volume(int volume) {
  if (s_music_ok) {
    lock();
    music_volume(volume);
    unlock();
  }
}

static void mus_pause(void) {
  if (s_music_ok) {
    lock();
    s_paused = true;
    unlock();
  }
}

static void mus_resume(void) {
  if (s_music_ok) {
    lock();
    s_paused = false;
    unlock();
  }
}

static void *mus_register(void *data, int len) {
  song_t *s = malloc(sizeof *s);
  if (!s) {
    return NULL;
  }
  s->converted = NULL;
  s->data = data;
  s->len = (uint32_t)len;
  if (len > 4 && memcmp(data, "MUS\x1a", 4) == 0) {
    MEMFILE *in = mem_fopen_read(data, (size_t)len);
    s->converted = mem_fopen_write();
    bool bad = mus2mid(in, s->converted);
    mem_fclose(in);
    void *buf;
    size_t n;
    mem_get_buf(s->converted, &buf, &n);
    s->data = buf;
    s->len = bad ? 0 : (uint32_t)n;
  }
  return s;
}

static void mus_stop(void) {
  if (s_music_ok) {
    lock();
    music_play(NULL, 0, false);
    unlock();
  }
}

static void mus_unregister(void *handle) {
  song_t *s = handle;
  if (s) {
    mus_stop();
    if (s->converted) {
      mem_fclose(s->converted);
    }
    free(s);
  }
}

static void mus_play(void *handle, boolean looping) {
  song_t *s = handle;
  if (s && s_music_ok) {
    lock();
    s_paused = false;
    bool ok = music_play(s->data, s->len, looping);
    unlock();
    if (!ok) {
      printf("music: not MIDI or MUS\n");
    }
  }
}

static boolean mus_playing(void) {
  return music_playing();
}

music_module_t DG_music_module = {
    s_devices, NDEVICES, mus_init, shutdown, mus_volume, mus_pause, mus_resume,
    mus_register, mus_unregister, mus_play, mus_stop, mus_playing, NULL,
};
