/*
 * DOOM's music: MIDI played on a software FM synthesizer with the WAD's own
 * instruments (the GENMIDI lump), as the game does it on a Sound Blaster.
 *
 * GENMIDI describes each instrument as one or two voices of the OPL2 chip: a
 * modulator and a carrier, each a wave with an envelope. This is not an
 * emulation of the chip, only its arithmetic: the same waves, modulation
 * depth, levels (0.75 dB steps) and envelope rates, with the envelopes and
 * the slow parts worked out once per MUSIC_BLOCK samples. That costs a small
 * part of a core, the chip itself about a whole one.
 *
 * The MIDI events are taken at the block borders too (1.5 ms at 22 kHz).
 */
#include "music.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define VOICES   18
#define TRACKS   32
#define CHANNELS 16
#define DRUMS    9     /* the MIDI channel of the percussion */
#define WAVE     1024  /* samples of a wave: 10 bits of the phase */
#define SILENT   96.0f /* dB: a voice this quiet is off */

/* ---- GENMIDI ---- */

typedef struct {
  uint8_t mult; /* and flags: 0x80 tremolo, 0x40 vibrato, 0x20 sustained, 0x10 key scaling */
  uint8_t ad, sr, wave, scale, level;
} op_def_t;

typedef struct {
  op_def_t mod;
  uint8_t feedback; /* bits 1..3; bit 0: both are heard (no modulation) */
  op_def_t car;
  uint8_t unused;
  uint8_t offset[2]; /* added to the note, signed */
} voice_def_t;

typedef struct {
  uint8_t flags[2]; /* 1: fixed note, 4: two voices */
  uint8_t fine;     /* the second voice's detuning, 128: none */
  uint8_t note;
  voice_def_t v[2];
} inst_t;

_Static_assert(sizeof(inst_t) == 36, "GENMIDI instrument");

static const inst_t *s_inst; /* 128 melodic, 47 drums from key 35 */
static float s_rate;
static int16_t s_wave[4][WAVE];

/* ---- voices ---- */

enum { OFF, ATTACK, DECAY, HOLD, RELEASE };

typedef struct {
  const int16_t *wave;
  uint32_t phase, step;
  float ratio; /* of the note's frequency */
  float base;  /* dB down: level and volume */
  float env;   /* dB down */
  float attack, decay, sustain, release; /* per block: a factor, dB, dB down, dB */
  int gain;    /* now, 0..65536; it glides to the next block's */
  uint8_t stage;
  bool tremolo, vibrato, held;
} op_t;

typedef struct {
  op_t mod, car;
  const voice_def_t *def;
  int ch, key;      /* the MIDI note it plays */
  float note;       /* the one it sounds */
  int vel;
  uint32_t age;
  int feedback;     /* shift; 0: none */
  int fb[2];        /* the modulator's last two samples */
  bool add;
} voice_t;

static voice_t s_voice[VOICES];
static uint32_t s_age;
static uint32_t s_lfo; /* blocks */

static struct {
  int program, volume, expression;
  float bend; /* half tones */
} s_ch[CHANNELS];
static int s_volume = 127;

/* The game's volume curve, 0..1 */
static float curve(int v) {
  float x = 1.0f - (float)v / 127.0f;
  return x <= 0 ? 1.0f : 1.0f - powf(x, 1.7f);
}

static float loudness(const voice_t *v) {
  return curve(v->vel) * curve(s_ch[v->ch].volume * s_ch[v->ch].expression / 127 * s_volume / 127);
}

/* Level 0..63 of an operator in dB down; the louder the note the closer to
 * its own level, as the game's driver works it out */
static float level_db(const op_def_t *d, float loud, bool scaled, float note) {
  float l = (float)(63 - (d->level & 63));
  float db = (63.0f - (scaled ? l * loud : l)) * 0.75f;
  if (scaled && loud <= 0) {
    db = SILENT;
  }
  static const float KSL[4] = {0, 3.0f, 1.5f, 6.0f}; /* dB an octave (scale: bits 6 and 7) */
  float oct = (note - 36.0f) / 12.0f;
  return oct > 0 ? db + KSL[d->scale >> 6] * oct : db;
}

static void set_levels(voice_t *v) {
  float loud = loudness(v);
  v->car.base = level_db(&v->def->car, loud, true, v->note);
  v->mod.base = level_db(&v->def->mod, loud, v->add, v->note);
}

static void set_pitch(voice_t *v) {
  float hz = 440.0f * powf(2.0f, (v->note + s_ch[v->ch].bend - 57.0f) / 12.0f); /* GENMIDI notes: an octave over MIDI's */
  float step = hz / s_rate;
  op_t *ops[2] = {&v->mod, &v->car};
  for (int i = 0; i < 2; i++) {
    float s = step * ops[i]->ratio;
    ops[i]->step = s < 0.5f ? (uint32_t)(s * 4294967296.0f) : 0; /* above hearing: still */
  }
}

/* Seconds the chip's envelope takes for its whole way at rate r (1..15) */
static float env_time(float slowest, int r, int key_scale) {
  float rate = (float)(r * 4 + key_scale) / 4.0f;
  return slowest * powf(2.0f, 1.0f - (rate > 15.0f ? 15.0f : rate));
}

static void op_start(op_t *o, const op_def_t *d, float note) {
  static const float RATIO[16] = {0.5f, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15};
  float block = MUSIC_BLOCK / s_rate;
  int oct = (int)note * 2 / 12; /* 0..15 up the keyboard */
  int ks = d->mult & 0x10 ? oct : oct / 4;
  int a = d->ad >> 4, dec = d->ad & 15, sus = d->sr >> 4, rel = d->sr & 15;
  o->wave = s_wave[d->wave & 3];
  o->phase = 0;
  o->ratio = RATIO[d->mult & 15];
  o->tremolo = d->mult & 0x80;
  o->vibrato = d->mult & 0x40;
  o->held = d->mult & 0x20;
  o->attack = a == 0 ? 1.0f : a == 15 ? 0.0f : expf(-7.0f * block / env_time(2.8f, a, ks));
  o->decay = dec ? SILENT * block / env_time(39.3f, dec, ks) : 0;
  o->release = rel ? SILENT * block / env_time(39.3f, rel, ks) : 0;
  o->sustain = sus == 15 ? 93.0f : (float)sus * 3.0f;
  o->env = SILENT;
  o->gain = 0;
  o->stage = ATTACK;
}

static void op_release(op_t *o) {
  if (o->stage != OFF) {
    o->stage = RELEASE;
  }
}

static float s_tremolo, s_vibrato; /* this block's: dB, a factor */

/* The envelope one block on; the gain to reach at its end */
static int op_env(op_t *o) {
  switch (o->stage) {
  case OFF:
    return 0;
  case ATTACK:
    o->env *= o->attack;
    if (o->env < 0.4f) {
      o->env = 0;
      o->stage = DECAY;
    }
    break;
  case DECAY:
    o->env += o->decay;
    if (o->env >= o->sustain) {
      o->env = o->sustain;
      o->stage = o->held ? HOLD : RELEASE;
    }
    break;
  case RELEASE:
    o->env += o->release;
    break;
  }
  if (o->env >= SILENT && o->stage != ATTACK) {
    o->stage = OFF;
    return 0;
  }
  float db = o->env + o->base + (o->tremolo ? s_tremolo : 0);
  return db >= SILENT ? 0 : (int)(65536.0f * expf(db * -0.115129f)); /* 10^(-db/20) */
}

/* One block of a voice, added to acc */
static void voice_render(voice_t *v, int32_t *acc) {
  op_t *m = &v->mod, *c = &v->car;
  int mg = m->gain, cg = c->gain;
  int mt = op_env(m), ct = op_env(c);
  int md = (mt - mg) / MUSIC_BLOCK, cd = (ct - cg) / MUSIC_BLOCK;
  m->gain = mt;
  c->gain = ct;
  if (!(cg | ct) && (!v->add || !(mg | mt))) { /* not heard now */
    if (c->stage == OFF) {
      m->stage = OFF;
    }
    m->phase += m->step * MUSIC_BLOCK;
    c->phase += c->step * MUSIC_BLOCK;
    return;
  }
  uint32_t mp = m->phase, cp = c->phase;
  uint32_t ms = m->vibrato ? (uint32_t)((float)m->step * s_vibrato) : m->step;
  uint32_t cs = c->vibrato ? (uint32_t)((float)c->step * s_vibrato) : c->step;
  const int16_t *mw = m->wave, *cw = c->wave;
  int f0 = v->fb[0], f1 = v->fb[1], fs = v->feedback;
  bool add = v->add;
  for (int i = 0; i < MUSIC_BLOCK; i++) {
    /* a wave at full level is +-4084 of the phase's 1024 steps, as on the chip */
    int back = fs ? (f0 + f1) >> fs : 0;
    int mo = (mw[((mp >> 22) + (uint32_t)back) & (WAVE - 1)] * (mg >> 4)) >> 12;
    int co = (cw[((cp >> 22) + (uint32_t)(add ? 0 : mo)) & (WAVE - 1)] * (cg >> 4)) >> 12;
    f1 = f0;
    f0 = mo;
    acc[i] += (add ? co + mo : co) * 4; /* as loud as the effects */
    mp += ms;
    cp += cs;
    mg += md;
    cg += cd;
  }
  m->phase = mp;
  c->phase = cp;
  v->fb[0] = f0;
  v->fb[1] = f1;
}

static bool voice_busy(const voice_t *v) {
  return v->car.stage != OFF || (v->add && v->mod.stage != OFF);
}

/* A free voice, or the one missed least: let go, then the oldest */
static voice_t *voice_take(void) {
  voice_t *best = NULL;
  for (int i = 0; i < VOICES; i++) {
    voice_t *v = &s_voice[i];
    if (!voice_busy(v)) {
      return v;
    }
    bool rel = v->key < 0;
    if (!best || (rel && best->key >= 0) || (rel == (best->key < 0) && v->age < best->age)) {
      best = v;
    }
  }
  return best;
}

static void note_off(int ch, int key) {
  for (int i = 0; i < VOICES; i++) {
    voice_t *v = &s_voice[i];
    if (v->ch == ch && v->key == key) {
      op_release(&v->mod);
      op_release(&v->car);
      v->key = -1;
    }
  }
}

static void note_on(int ch, int key, int vel) {
  const inst_t *in;
  if (ch == DRUMS) {
    if (key < 35 || key > 81) {
      return;
    }
    in = &s_inst[128 + key - 35];
  } else {
    in = &s_inst[s_ch[ch].program];
  }
  note_off(ch, key);
  int note = in->flags[0] & 1 ? in->note : ch == DRUMS ? 60 : key;
  int count = in->flags[0] & 4 ? 2 : 1;
  for (int i = 0; i < count; i++) {
    const voice_def_t *d = &in->v[i];
    voice_t *v = voice_take();
    v->def = d;
    v->ch = ch;
    v->key = key;
    v->vel = vel;
    v->age = ++s_age;
    v->note = (float)note;
    if (!(in->flags[0] & 1)) {
      v->note += (float)(int16_t)(d->offset[0] | d->offset[1] << 8);
    }
    while (v->note < 0) {
      v->note += 12;
    }
    while (v->note > 95) {
      v->note -= 12;
    }
    if (i == 1) {
      v->note += (float)(in->fine / 2 - 64) / 32.0f;
    }
    int fb = d->feedback >> 1 & 7;
    v->feedback = fb ? 9 - fb : 0;
    v->fb[0] = v->fb[1] = 0;
    v->add = d->feedback & 1;
    op_start(&v->mod, &d->mod, v->note);
    op_start(&v->car, &d->car, v->note);
    set_pitch(v);
    set_levels(v);
  }
}

static void channel_changed(int ch, bool pitch) {
  for (int i = 0; i < VOICES; i++) {
    voice_t *v = &s_voice[i];
    if (v->def && (ch < 0 || v->ch == ch)) {
      pitch ? set_pitch(v) : set_levels(v);
    }
  }
}

/* ---- the MIDI file ---- */

typedef struct {
  const uint8_t *start, *end, *p; /* p NULL: at its end */
  uint32_t wait;                  /* ticks to its next event */
  uint8_t status;
} track_t;

static track_t s_track[TRACKS];
static int s_tracks;
static bool s_on, s_loop;
static uint32_t s_division, s_tempo; /* ticks a quarter; microseconds a quarter */
static float s_ticks;                /* due and not yet played */

static uint32_t be(const uint8_t *p, int n) {
  uint32_t v = 0;
  while (n--) {
    v = v << 8 | *p++;
  }
  return v;
}

static uint32_t varlen(track_t *t) {
  uint32_t v = 0;
  for (int i = 0; i < 4 && t->p < t->end; i++) {
    uint8_t b = *t->p++;
    v = v << 7 | (b & 0x7F);
    if (!(b & 0x80)) {
      break;
    }
  }
  return v;
}

static void rewind_tracks(void) {
  s_tempo = 500000;
  s_ticks = 0;
  for (int c = 0; c < CHANNELS; c++) {
    s_ch[c].program = 0;
    s_ch[c].volume = 100;
    s_ch[c].expression = 127;
    s_ch[c].bend = 0;
  }
  for (int i = 0; i < s_tracks; i++) {
    track_t *t = &s_track[i];
    t->p = t->start;
    t->status = 0;
    t->wait = varlen(t);
  }
}

static void control(int ch, int c, int v) {
  switch (c) {
  case 7:
    s_ch[ch].volume = v;
    channel_changed(ch, false);
    break;
  case 11:
    s_ch[ch].expression = v;
    channel_changed(ch, false);
    break;
  case 121:
    s_ch[ch].expression = 127;
    s_ch[ch].bend = 0;
    channel_changed(ch, false);
    channel_changed(ch, true);
    break;
  case 120:
  case 123:
    for (int k = 0; k < 128; k++) {
      note_off(ch, k);
    }
    break;
  }
}

/* The track's next event; at its end p is NULL */
static void event(track_t *t) {
  if (t->p >= t->end) {
    t->p = NULL;
    return;
  }
  uint8_t s = *t->p;
  if (s & 0x80) {
    t->p++;
  } else {
    s = t->status;
  }
  if (s >= 0xF0) {
    uint8_t type = 0;
    if (s == 0xFF && t->p < t->end) {
      type = *t->p++;
    }
    uint32_t n = varlen(t);
    if (type == 0x2F || n > (uint32_t)(t->end - t->p)) {
      t->p = NULL;
      return;
    }
    if (type == 0x51 && n == 3) {
      s_tempo = be(t->p, 3);
    }
    t->p += n;
    return;
  }
  int n = (s & 0xE0) == 0xC0 ? 1 : 2;
  if (!(s & 0x80) || t->end - t->p < n) {
    t->p = NULL; /* damaged */
    return;
  }
  t->status = s;
  int ch = s & 15, a = t->p[0] & 127, b = n == 2 ? t->p[1] & 127 : 0;
  t->p += n;
  switch (s >> 4) {
  case 8:
    note_off(ch, a);
    break;
  case 9:
    b ? note_on(ch, a, b) : note_off(ch, a);
    break;
  case 11:
    control(ch, a, b);
    break;
  case 12:
    s_ch[ch].program = a;
    break;
  case 14:
    s_ch[ch].bend = (float)((a | b << 7) - 8192) / 4096.0f; /* +-2 half tones */
    channel_changed(ch, true);
    break;
  }
}

/* The events of the ticks due */
static void sequence(void) {
  s_ticks += (float)MUSIC_BLOCK * 1e6f / s_rate * (float)s_division / (float)s_tempo;
  uint32_t due = (uint32_t)s_ticks;
  s_ticks -= (float)due;
  for (;;) {
    /* the tracks' next events in the order of their time: a tempo change in
     * one is for all */
    track_t *next = NULL;
    for (int i = 0; i < s_tracks; i++) {
      track_t *t = &s_track[i];
      if (t->p && (!next || t->wait < next->wait)) {
        next = t;
      }
    }
    if (!next) {
      for (int c = 0; c < CHANNELS; c++) {
        control(c, 123, 0);
      }
      if (s_loop) {
        rewind_tracks();
      } else {
        s_on = false;
      }
      return;
    }
    uint32_t step = next->wait < due ? next->wait : due;
    for (int i = 0; i < s_tracks; i++) {
      s_track[i].wait -= s_track[i].p ? step : 0;
    }
    due -= step;
    if (next->wait) {
      return; /* nothing more is due */
    }
    event(next);
    if (next->p) {
      next->wait = varlen(next);
    }
  }
}

/* ---- the interface ---- */

bool music_init(const uint8_t *genmidi, uint32_t rate) {
  if (memcmp(genmidi, "#OPL_II#", 8) != 0) {
    return false;
  }
  s_inst = (const inst_t *)(genmidi + 8);
  s_rate = (float)rate;
  for (int i = 0; i < WAVE; i++) {
    int v = (int)(4084.0f * sinf(((float)i + 0.5f) * 6.2831853f / WAVE));
    bool second = i & WAVE / 2, falling = i & WAVE / 4;
    s_wave[0][i] = (int16_t)v;
    s_wave[1][i] = second ? 0 : (int16_t)v;
    s_wave[2][i] = (int16_t)(v < 0 ? -v : v);
    s_wave[3][i] = falling ? 0 : (int16_t)(v < 0 ? -v : v);
  }
  return true;
}

void music_quiet(void) {
  memset(s_voice, 0, sizeof s_voice);
  for (int i = 0; i < VOICES; i++) {
    s_voice[i].key = -1;
  }
}

bool music_play(const uint8_t *data, uint32_t len, bool loop) {
  s_on = false;
  music_quiet();
  if (!data || !s_inst || len < 14 || memcmp(data, "MThd", 4) != 0) {
    return false;
  }
  const uint8_t *p = data + 8 + be(data + 4, 4), *end = data + len;
  s_division = be(data + 12, 2);
  if (!s_division || s_division & 0x8000) {
    return false;
  }
  for (s_tracks = 0; s_tracks < TRACKS && p < end && end - p >= 8;) {
    uint32_t n = be(p + 4, 4);
    if (n > (uint32_t)(end - p) - 8) {
      n = (uint32_t)(end - p) - 8;
    }
    if (memcmp(p, "MTrk", 4) == 0) {
      s_track[s_tracks].start = p + 8;
      s_track[s_tracks++].end = p + 8 + n;
    }
    p += 8 + n;
  }
  s_loop = loop;
  rewind_tracks();
  s_on = s_tracks > 0;
  return s_on;
}

bool music_playing(void) {
  return s_on;
}

void music_volume(int volume) {
  s_volume = volume;
  channel_changed(-1, false);
}

void music_render(int32_t *acc, int n) {
  for (int at = 0; at < n; at += MUSIC_BLOCK) {
    if (s_on) {
      sequence();
    }
    /* the chip's: 1 dB at 3.7 Hz, 7 cents at 6.1 Hz */
    float t = (float)s_lfo++ * MUSIC_BLOCK / s_rate;
    if (t > 1000.0f) {
      s_lfo = 0;
    }
    s_tremolo = 0.5f + 0.5f * sinf(t * 23.2f);
    s_vibrato = 1.0f + 0.004f * sinf(t * 38.3f);
    for (int i = 0; i < VOICES; i++) {
      if (voice_busy(&s_voice[i])) {
        voice_render(&s_voice[i], acc + at);
      }
    }
  }
}
