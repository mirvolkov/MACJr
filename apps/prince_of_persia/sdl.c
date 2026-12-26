/*
 * SDL for the game: surfaces, blits and streams (SDL2/SDL.h says what is
 * there). The display side is video.c, the keys and the clock prince_of_persia.c.
 */
#include <stdio.h>
#include <string.h>

#include "SDL2/SDL.h"
#include "platform.h"

char g_sdl_dummy;

static const char *s_error = "";

const char *SDL_GetError(void) {
  return s_error;
}

static int fail(const char *why) {
  s_error = why;
  return -1;
}

/* ---- surfaces ---- */

#define PALETTE_MIN 16 /* the game sets 16 colors, whatever the image has */

/* One block: the surface, its colors, its pixels (16-byte aligned, for the
 * display's vector code) and, just before them, a pointer back to the
 * surface (surface_of()). */
static SDL_Surface *surface_new(int w, int h, bool indexed, bool alpha, int ncolors) {
  if (w < 0 || h < 0 || w > 4096 || h > 4096) {
    fail("bad surface size");
    return NULL;
  }
  int pitch = indexed ? (w + 3) & ~3 : w * 4;
  size_t colors = indexed ? (size_t)ncolors * sizeof(SDL_Color) : 0;
  size_t head = sizeof(SDL_Surface) + colors;
  SDL_Surface *s = pop_calloc(1, head + sizeof(SDL_Surface *) + 15 + (size_t)pitch * h);
  if (!s) {
    fail("out of memory");
    return NULL;
  }
  uintptr_t px = ((uintptr_t)s + head + sizeof(SDL_Surface *) + 15) & ~(uintptr_t)15;
  ((SDL_Surface **)px)[-1] = s;
  s->pixels = (void *)px;
  s->w = w;
  s->h = h;
  s->pitch = pitch;
  s->clip_rect = (SDL_Rect){0, 0, w, h};
  s->dirty_y1 = h;
  s->format = &s->fmt;
  if (indexed) {
    s->pal.ncolors = ncolors;
    s->pal.colors = (SDL_Color *)(s + 1);
    s->fmt = (SDL_PixelFormat){SDL_PIXELFORMAT_INDEX8, &s->pal, 8, 1, 0, 0, 0, 0};
  } else {
    s->fmt = (SDL_PixelFormat){SDL_PIXELFORMAT_ARGB8888, NULL, 32, 4, 0xFF0000, 0xFF00, 0xFF, alpha ? 0xFF000000 : 0};
    s->blend = alpha;
  }
  return s;
}

SDL_Surface *surface_of(const void *pixels) {
  return ((SDL_Surface *const *)pixels)[-1];
}

SDL_Surface *SDL_CreateRGBSurface(Uint32 flags, int w, int h, int depth, Uint32 r, Uint32 g, Uint32 b, Uint32 a) {
  (void)flags, (void)r, (void)g, (void)b;
  /* 8 bits: decode_image()'s, never more than 16 colors */
  return surface_new(w, h, depth == 8, a != 0, PALETTE_MIN);
}

void SDL_FreeSurface(SDL_Surface *s) {
  pop_free(s);
}

static void touch(SDL_Surface *s, int y0, int y1) {
  if (y0 < s->dirty_y0) {
    s->dirty_y0 = y0;
  }
  if (y1 > s->dirty_y1) {
    s->dirty_y1 = y1;
  }
}

int SDL_LockSurface(SDL_Surface *s) {
  touch(s, 0, s->h);
  return 0;
}

int SDL_SetColorKey(SDL_Surface *s, int on, Uint32 key) {
  (void)key;
  if (!s) {
    return fail("no surface");
  }
  s->keyed = on;
  return 0;
}

int SDL_SetSurfaceBlendMode(SDL_Surface *s, int mode) {
  if (!s) {
    return fail("no surface");
  }
  s->blend = mode == SDL_BLENDMODE_BLEND;
  return 0;
}

int SDL_SetPaletteColors(SDL_Palette *p, const SDL_Color *c, int first, int n) {
  if (!p || first < 0 || n < 0 || first + n > p->ncolors) {
    return fail("bad palette range");
  }
  memcpy(p->colors + first, c, (size_t)n * sizeof *c);
  return 0;
}

int SDL_SetSurfacePalette(SDL_Surface *s, SDL_Palette *p) {
  if (!s || !p || !s->format->palette) {
    return fail("no palette");
  }
  return SDL_SetPaletteColors(s->format->palette, p->colors, 0, p->ncolors);
}

static inline uint32_t argb(SDL_Color c) {
  return (uint32_t)c.a << 24 | (uint32_t)c.r << 16 | (uint32_t)c.g << 8 | c.b;
}

Uint32 SDL_MapRGBA(const SDL_PixelFormat *f, Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
  (void)f;
  return argb((SDL_Color){r, g, b, a});
}

/* The colors of an indexed surface by index; an index past them is black */
static uint32_t s_lut[256];

static const uint32_t *lut(const SDL_Surface *s) {
  int n = s->pal.ncolors < 256 ? s->pal.ncolors : 256;
  for (int i = 0; i < n; i++) {
    s_lut[i] = argb(s->pal.colors[i]);
  }
  memset(s_lut + n, 0, (size_t)(256 - n) * 4);
  return s_lut;
}

static uint32_t *row32(const SDL_Surface *s, int y) {
  return (uint32_t *)((uint8_t *)s->pixels + (size_t)y * s->pitch);
}

static uint8_t *row8(const SDL_Surface *s, int y) {
  return (uint8_t *)s->pixels + (size_t)y * s->pitch;
}

SDL_Surface *SDL_ConvertSurfaceFormat(SDL_Surface *s, Uint32 format, Uint32 flags) {
  (void)flags;
  bool indexed = SDL_ISPIXELFORMAT_INDEXED(format);
  bool from_indexed = s->format->palette != NULL;
  if (indexed && !from_indexed) {
    fail("no conversion to 8 bits");
    return NULL;
  }
  bool alpha = format == SDL_PIXELFORMAT_ARGB8888;
  SDL_Surface *d = surface_new(s->w, s->h, indexed, alpha, indexed ? s->pal.ncolors : 0);
  if (!d) {
    return NULL;
  }
  if (indexed) {
    SDL_SetSurfacePalette(d, &s->pal);
    d->keyed = s->keyed;
  }
  if (indexed || !from_indexed) {
    memcpy(d->pixels, s->pixels, (size_t)s->pitch * s->h);
    return d;
  }
  const uint32_t *c = lut(s);
  for (int y = 0; y < s->h; y++) {
    const uint8_t *from = row8(s, y);
    uint32_t *to = row32(d, y);
    for (int x = 0; x < s->w; x++) { /* the transparent color becomes alpha 0 */
      to[x] = s->keyed && !from[x] ? c[0] & 0xFFFFFF : c[from[x]] | 0xFF000000;
    }
  }
  return d;
}

SDL_Surface *SDL_ConvertSurface(SDL_Surface *s, const SDL_PixelFormat *f, Uint32 flags) {
  return SDL_ConvertSurfaceFormat(s, f->palette ? SDL_PIXELFORMAT_INDEX8
                                    : f->Amask  ? SDL_PIXELFORMAT_ARGB8888
                                                : SDL_PIXELFORMAT_RGB24, flags);
}

/* `r` cut to `in`: false if nothing is left */
static bool rect_cut(SDL_Rect *r, const SDL_Rect *in) {
  int x1 = r->x + r->w, y1 = r->y + r->h;
  int ix1 = in->x + in->w, iy1 = in->y + in->h;
  r->x = r->x > in->x ? r->x : in->x;
  r->y = r->y > in->y ? r->y : in->y;
  r->w = (x1 < ix1 ? x1 : ix1) - r->x;
  r->h = (y1 < iy1 ? y1 : iy1) - r->y;
  if (r->w <= 0 || r->h <= 0) {
    r->w = r->h = 0;
    return false;
  }
  return true;
}

SDL_bool SDL_SetClipRect(SDL_Surface *s, const SDL_Rect *r) {
  SDL_Rect all = {0, 0, s->w, s->h};
  s->clip_rect = r ? *r : all;
  return rect_cut(&s->clip_rect, &all);
}

int SDL_FillRect(SDL_Surface *s, const SDL_Rect *r, Uint32 color) {
  if (!s || s->format->palette) {
    return fail("fill: not a 32-bit surface");
  }
  SDL_Rect a = r ? *r : s->clip_rect;
  if (!rect_cut(&a, &s->clip_rect)) {
    return 0;
  }
  for (int y = a.y; y < a.y + a.h; y++) {
    uint32_t *p = row32(s, y) + a.x;
    for (int x = 0; x < a.w; x++) {
      p[x] = color;
    }
  }
  touch(s, a.y, a.y + a.h);
  return 0;
}

static inline uint32_t mix(uint32_t s, uint32_t d) {
  uint32_t a = s >> 24;
  if (a == 255) {
    return s;
  }
  if (a == 0) {
    return d;
  }
  uint32_t na = 255 - a;
  uint32_t r = ((s >> 16 & 255) * a + (d >> 16 & 255) * na) / 255;
  uint32_t g = ((s >> 8 & 255) * a + (d >> 8 & 255) * na) / 255;
  uint32_t b = ((s & 255) * a + (d & 255) * na) / 255;
  return (a + (d >> 24) * na / 255) << 24 | r << 16 | g << 8 | b;
}

int SDL_BlitSurface(SDL_Surface *s, const SDL_Rect *sr, SDL_Surface *d, SDL_Rect *dr) {
  if (!s || !d) {
    return fail("blit: no surface");
  }
  /* What is taken of `s`, cut to it, and where that lands, cut to the clip */
  SDL_Rect all = {0, 0, s->w, s->h}, from = sr ? *sr : all;
  int ox = (dr ? dr->x : 0) - from.x, oy = (dr ? dr->y : 0) - from.y;
  bool some = rect_cut(&from, &all);
  SDL_Rect to = {from.x + ox, from.y + oy, from.w, from.h};
  some = some && rect_cut(&to, &d->clip_rect);
  if (dr) {
    *dr = to;
    if (!some) {
      dr->w = dr->h = 0;
    }
  }
  if (!some) {
    return 0;
  }
  int sx = to.x - ox, sy = to.y - oy;
  bool s8 = s->format->palette != NULL, d8 = d->format->palette != NULL;
  if (d8 && !s8) {
    return fail("blit: 32 bits to 8");
  }
  const uint32_t *c = s8 && !d8 ? lut(s) : NULL;
  for (int y = 0; y < to.h; y++) {
    if (d8) { /* the same palette: hflip()'s copy */
      const uint8_t *p = row8(s, sy + y) + sx;
      uint8_t *q = row8(d, to.y + y) + to.x;
      for (int x = 0; x < to.w; x++) {
        if (p[x] || !s->keyed) {
          q[x] = p[x];
        }
      }
      continue;
    }
    uint32_t *q = row32(d, to.y + y) + to.x;
    if (s8) {
      const uint8_t *p = row8(s, sy + y) + sx;
      if (s->keyed) {
        for (int x = 0; x < to.w; x++) {
          if (p[x]) {
            q[x] = c[p[x]];
          }
        }
      } else {
        for (int x = 0; x < to.w; x++) {
          q[x] = c[p[x]];
        }
      }
      continue;
    }
    const uint32_t *p = row32(s, sy + y) + sx;
    if (s->format->Amask && s->blend) {
      for (int x = 0; x < to.w; x++) {
        q[x] = mix(p[x], q[x]);
      }
    } else if (s->keyed) {
      for (int x = 0; x < to.w; x++) {
        if (p[x] & 0xFFFFFF) {
          q[x] = p[x] | 0xFF000000;
        }
      }
    } else if (s->format->Amask || !d->format->Amask) {
      memmove(q, p, (size_t)to.w * 4);
    } else {
      for (int x = 0; x < to.w; x++) {
        q[x] = p[x] | 0xFF000000;
      }
    }
  }
  touch(d, to.y, to.y + to.h);
  return 0;
}

/* ---- streams ---- */

struct SDL_RWops {
  FILE *file;         /* or: */
  const uint8_t *mem;
  size_t size, pos;
};

FILE *pop_fopen(const char *path, const char *mode);
int pop_fclose(FILE *f);
size_t pop_fread(void *buf, size_t size, size_t n, FILE *f);
size_t pop_fwrite(const void *buf, size_t size, size_t n, FILE *f);

SDL_RWops *SDL_RWFromFile(const char *path, const char *mode) {
  FILE *f = pop_fopen(path, mode);
  SDL_RWops *rw = f ? pop_calloc(1, sizeof *rw) : NULL;
  if (rw) {
    rw->file = f;
  } else {
    fail("can't open the file");
    if (f) {
      pop_fclose(f);
    }
  }
  return rw;
}

SDL_RWops *SDL_RWFromConstMem(const void *mem, int size) {
  SDL_RWops *rw = mem && size > 0 ? pop_calloc(1, sizeof *rw) : NULL;
  if (rw) {
    rw->mem = mem;
    rw->size = (size_t)size;
  }
  return rw;
}

size_t SDL_RWread(SDL_RWops *rw, void *buf, size_t size, size_t n) {
  return rw->file ? pop_fread(buf, size, n, rw->file) : 0; /* memory is IMG_Load_RW()'s */
}

size_t SDL_RWwrite(SDL_RWops *rw, const void *buf, size_t size, size_t n) {
  return rw->file ? pop_fwrite(buf, size, n, rw->file) : 0;
}

int SDL_RWclose(SDL_RWops *rw) {
  int r = rw->file ? pop_fclose(rw->file) : 0;
  pop_free(rw);
  return r;
}

/* An image of the pack: "PI", u8 bits (4 or 8), u8 colors - 1, u16 w, u16 h,
 * the colors (r g b), the rows (4 bits: the left pixel in the high half,
 * each row from a new byte). */
SDL_Surface *IMG_Load_RW(SDL_RWops *rw, int close) {
  (void)close;
  const uint8_t *p = rw->mem;
  if (!p || rw->size < 8 || p[0] != 'P' || p[1] != 'I' || (p[2] != 4 && p[2] != 8)) {
    fail("not an image of the pack");
    return NULL;
  }
  int bits = p[2], n = p[3] + 1, w = p[4] | p[5] << 8, h = p[6] | p[7] << 8;
  int stride = bits == 4 ? (w + 1) / 2 : w;
  if (rw->size < 8 + (size_t)n * 3 + (size_t)stride * h) {
    fail("the image is cut short");
    return NULL;
  }
  SDL_Surface *s = surface_new(w, h, true, false, n < PALETTE_MIN ? PALETTE_MIN : n);
  if (!s) {
    return NULL;
  }
  p += 8;
  for (int i = 0; i < n; i++, p += 3) {
    s->pal.colors[i] = (SDL_Color){p[0], p[1], p[2], 255};
  }
  for (int y = 0; y < h; y++, p += stride) {
    uint8_t *q = row8(s, y);
    if (bits == 8) {
      memcpy(q, p, (size_t)w);
      continue;
    }
    for (int x = 0; x < w; x++) {
      q[x] = x & 1 ? p[x / 2] & 15 : p[x / 2] >> 4;
    }
  }
  return s;
}
