/*
 * The start-up's reading, done once. The engine reads every wall patch and
 * every sprite of the WAD whole, some 13 MB, for a few numbers of each: the
 * patches' column offsets (R_GenerateLookup) and the sprites' sizes
 * (R_InitSpriteLumps). Here the first start reads only the lumps' headers and
 * keeps what comes of them in one file, DOOM_DIR/doom.idx; the next ones read
 * that. These two functions win over r_data.c's of the same name, which are
 * weak (compat.h, WEAK_LOOKUPS).
 *
 * doom.idx, little-endian: u32 magic, u32 key (of the WADs' directory: other
 * WADs, another index), u32 bytes that follow, u32 their sum, then
 *   each texture: u32 composite size, width x s16 lump, width x u16 offset
 *   each sprite:  s16 width, s16 left offset, s16 top offset
 */
#include <stdbool.h>
#include <stdint.h>

#include "doomdef.h"
#include "i_swap.h"
#include "i_system.h"
#include "r_local.h"
#include "w_wad.h"
#include "z_zone.h"

#include "platform.h"

#define INDEX DOOM_DIR "/doom.idx"
#define MAGIC 0x31584944 /* "DIX1" */

/* r_data.c's own */
typedef struct {
  short originx, originy;
  int patch;
} texpatch_t;
typedef struct texture_s texture_t;
struct texture_s {
  char name[8];
  short width, height;
  int index;
  texture_t *next;
  short patchcount;
  texpatch_t patches[1];
};
extern int numtextures;
extern texture_t **textures;
extern int *texturecompositesize;
extern short **texturecolumnlump;
extern unsigned short **texturecolumnofs;
extern byte **texturecomposite;
extern int firstspritelump, lastspritelump, numspritelumps;
extern fixed_t *spritewidth, *spriteoffset, *spritetopoffset;

static uint8_t *s_data; /* what follows the header; NULL: no memory for it */
static uint32_t s_size, s_at;
static bool s_have; /* read from the file, else to be written */
static uint32_t s_key;

static uint32_t mix(uint32_t h, const void *data, size_t n) {
  const uint8_t *p = data;
  while (n--) {
    h = (h ^ *p++) * 16777619u; /* FNV-1a */
  }
  return h;
}

static void index_open(void) {
  int sprites = W_GetNumForName("S_END") - W_GetNumForName("S_START") - 1;
  s_size = (uint32_t)sprites * 6;
  s_key = mix(2166136261u, &numtextures, sizeof numtextures);
  for (int i = 0; i < numtextures; i++) {
    s_size += 4 + 4 * (uint32_t)textures[i]->width;
    s_key = mix(s_key, textures[i]->name, 8);
    s_key = mix(s_key, textures[i]->patches, sizeof(texpatch_t) * (size_t)textures[i]->patchcount);
  }
  for (unsigned i = 0; i < numlumps; i++) {
    s_key = mix(s_key, lumpinfo[i].name, 8);
    s_key = mix(s_key, &lumpinfo[i].position, 4);
    s_key = mix(s_key, &lumpinfo[i].size, 4);
  }
  s_at = 0;
  s_data = malloc(s_size);
  if (!s_data) {
    return;
  }
  FILE *f = fopen(INDEX, "rb");
  if (f) {
    uint32_t h[4];
    s_have = fread(h, 1, sizeof h, f) == sizeof h && h[0] == MAGIC && h[1] == s_key && h[2] == s_size &&
             fread(s_data, 1, s_size, f) == s_size && mix(2166136261u, s_data, s_size) == h[3];
    fclose(f);
  }
  if (!s_have) {
    printf("first start with this WAD: making %s\n", INDEX);
  }
}

static void index_close(void) {
  if (s_data && !s_have && s_at == s_size) {
    uint32_t h[4] = {MAGIC, s_key, s_size, mix(2166136261u, s_data, s_size)};
    FILE *f = fopen(INDEX, "wb");
    bool ok = f && fwrite(h, 1, sizeof h, f) == sizeof h && fwrite(s_data, 1, s_size, f) == s_size;
    if (f) {
      fclose(f);
    }
    if (!ok) {
      printf("can't write %s\n", INDEX);
      remove(INDEX);
    }
  }
  free(s_data);
  s_data = NULL;
}

/* Copy n bytes between the index and the engine's own, whichever way */
static void field(void *p, size_t n) {
  if (s_data) {
    if (s_have) {
      memcpy(p, s_data + s_at, n);
    } else {
      memcpy(s_data + s_at, p, n);
    }
    s_at += n;
  }
}

/* The first n bytes of a lump (or all of it, if shorter) */
static void read_head(int lump, void *to, int n) {
  lumpinfo_t *l = &lumpinfo[lump];
  n = l->size < n ? l->size : n;
  if (l->cache) {
    memcpy(to, l->cache, (size_t)n);
  } else if ((int)W_Read(l->wad_file, (unsigned)l->position, to, (size_t)n) < n) {
    I_Error("can't read lump %.8s", l->name);
  }
}

/* As r_data.c's, from the patches' headers */
static void make_lookup(int texnum) {
  static uint32_t head[2 + 1024]; /* u16 width, height, left, top; the columns' offsets */
  static byte count[4096];
  texture_t *t = textures[texnum];
  short *lump = texturecolumnlump[texnum];
  unsigned short *ofs = texturecolumnofs[texnum];

  if (t->width > (int)sizeof count) {
    I_Error("texture %.8s is too wide", t->name);
  }
  memset(count, 0, (size_t)t->width);
  memset(lump, 0, (size_t)t->width * sizeof *lump);
  memset(ofs, 0, (size_t)t->width * sizeof *ofs);
  for (int i = 0; i < t->patchcount; i++) {
    const texpatch_t *p = &t->patches[i];
    read_head(p->patch, head, sizeof head);
    int width = (short)(head[0] & 0xFFFF);
    if (width > 1024) {
      I_Error("patch %.8s is too wide", lumpinfo[p->patch].name);
    }
    int x1 = p->originx, x2 = x1 + width;
    x2 = x2 > t->width ? t->width : x2;
    for (int x = x1 < 0 ? 0 : x1; x < x2; x++) {
      count[x]++;
      lump[x] = (short)p->patch;
      ofs[x] = (unsigned short)(head[2 + x - x1] + 3);
    }
  }
  for (int x = 0; x < t->width; x++) {
    if (!count[x]) {
      printf("texture %.8s: column without a patch\n", t->name);
      return;
    }
    if (count[x] > 1) { /* more than one patch: from the composed texture */
      lump[x] = -1;
      ofs[x] = (unsigned short)texturecompositesize[texnum];
      if (texturecompositesize[texnum] > 0x10000 - t->height) {
        I_Error("texture %.8s is over 64 KB", t->name);
      }
      texturecompositesize[texnum] += t->height;
    }
  }
}

void R_GenerateLookup(int texnum) {
  size_t w = (size_t)textures[texnum]->width;
  if (texnum == 0) {
    index_open();
  }
  texturecomposite[texnum] = 0;
  texturecompositesize[texnum] = 0;
  if (!s_have) {
    make_lookup(texnum);
  }
  field(&texturecompositesize[texnum], 4);
  field(texturecolumnlump[texnum], w * sizeof(short));
  field(texturecolumnofs[texnum], w * sizeof(short));
}

void R_InitSpriteLumps(void) {
  firstspritelump = W_GetNumForName("S_START") + 1;
  lastspritelump = W_GetNumForName("S_END") - 1;
  numspritelumps = lastspritelump - firstspritelump + 1;
  spritewidth = Z_Malloc(numspritelumps * sizeof(*spritewidth), PU_STATIC, 0);
  spriteoffset = Z_Malloc(numspritelumps * sizeof(*spriteoffset), PU_STATIC, 0);
  spritetopoffset = Z_Malloc(numspritelumps * sizeof(*spritetopoffset), PU_STATIC, 0);
  for (int i = 0; i < numspritelumps; i++) {
    short h[4] = {0}, v[3];
    if (!s_have) {
      read_head(firstspritelump + i, h, sizeof h);
    }
    v[0] = h[0];
    v[1] = h[2];
    v[2] = h[3];
    field(v, sizeof v);
    spritewidth[i] = v[0] << FRACBITS;
    spriteoffset[i] = v[1] << FRACBITS;
    spritetopoffset[i] = v[2] << FRACBITS;
  }
  index_close();
}
