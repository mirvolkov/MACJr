/*
 * The C library calls of the game (compat.h), the pack file and the heap.
 *
 * The pack (tools/pack.py) is read whole into PSRAM at the start, ~0.7 MB:
 * the game then finds a level's hundreds of images by name in memory, where
 * the card would take a directory search for each.
 *
 * prince.pak, little-endian:
 *   "POPPACK1", u32 count, u32 bytes of names
 *   count x { u32 name (offset in names), u32 offset (in the file), u32 size },
 *   sorted by name
 *   the names, each with its NUL; the data, 4-byte aligned
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "logdev.h"
#include "platform.h"

/* ---- the heap ---- */

/* 16 bytes, so blocks keep the allocator's 8-byte alignment. The links are
 * changed so that the list can be walked by `next` at any moment: the
 * program may be killed in the middle of a call. */
typedef struct block {
  struct block *next, *prev;
  size_t size;
  uint32_t pad;
} block_t;

static block_t *s_blocks;
static size_t s_used;

static void block_link(block_t *b) {
  b->prev = NULL;
  b->next = s_blocks;
  if (s_blocks) {
    s_blocks->prev = b;
  }
  s_blocks = b;
  s_used += b->size;
}

static void block_unlink(block_t *b) {
  if (b->prev) {
    b->prev->next = b->next;
  } else {
    s_blocks = b->next;
  }
  if (b->next) {
    b->next->prev = b->prev;
  }
  s_used -= b->size;
}

void *pop_malloc(size_t n) {
  if (n > INT_MAX) {
    return NULL;
  }
  block_t *b = heap_caps_realloc(NULL, sizeof *b + n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!b) {
    log_printf("out of memory: %u bytes, %u in use\n", (unsigned)n, (unsigned)s_used);
    return NULL;
  }
  b->size = n;
  block_link(b);
  return b + 1;
}

void *pop_calloc(size_t n, size_t size) {
  if (size && n > INT_MAX / size) {
    return NULL;
  }
  void *p = pop_malloc(n * size);
  if (p) {
    memset(p, 0, n * size);
  }
  return p;
}

void pop_free(void *p) {
  if (p) {
    block_t *b = (block_t *)p - 1;
    block_unlink(b);
    heap_caps_free(b);
  }
}

void *pop_realloc(void *p, size_t n) {
  void *q = pop_malloc(n);
  if (q && p) {
    size_t old = ((block_t *)p - 1)->size;
    memcpy(q, p, old < n ? old : n);
    pop_free(p);
  }
  return q;
}

char *pop_strdup(const char *s) {
  size_t n = strlen(s) + 1;
  char *p = pop_malloc(n);
  return p ? memcpy(p, s, n) : NULL;
}

size_t heap_used(void) {
  return s_used;
}

void heap_end(void) {
  block_t *b = s_blocks;
  s_blocks = NULL;
  while (b) {
    block_t *next = b->next;
    heap_caps_free(b);
    b = next;
  }
}

/* ---- the console: lines to the system log ---- */

static char s_line[LOG_BODY_MAX];
static size_t s_len;

static int log_vprintf(const char *fmt, va_list ap) {
  char buf[256];
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  for (const char *s = buf; n > 0 && *s; s++) {
    if (*s == '\n' || s_len == sizeof s_line - 1) {
      s_line[s_len] = '\0';
      if (s_len) {
        log_write(LOG_INFO, "prince", "%s", s_line);
      }
      s_len = 0;
      if (*s == '\n') {
        continue;
      }
    }
    s_line[s_len++] = *s;
  }
  return n;
}

int log_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = log_vprintf(fmt, ap);
  va_end(ap);
  return n;
}

int pop_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = log_vprintf(fmt, ap);
  va_end(ap);
  return n;
}

void pop_perror(const char *s) {
  log_printf("%s: %s\n", s, strerror(errno));
}

/* ---- the pack ---- */

typedef struct {
  uint32_t name, offset, size;
} entry_t;

typedef struct {
  char magic[8];
  uint32_t count, names_size;
} pack_header_t;

static uint8_t *s_pack;
static const entry_t *s_entries;
static const char *s_names;
static int s_count;

static bool pack_check(size_t size) {
  const pack_header_t *h = (const pack_header_t *)s_pack;
  if (size < sizeof *h || memcmp(h->magic, "POPPACK1", 8) != 0 || h->count > 10000 || h->names_size > size ||
      sizeof *h + h->count * sizeof(entry_t) + h->names_size > size || h->names_size == 0) {
    return false;
  }
  s_count = (int)h->count;
  s_entries = (const entry_t *)(h + 1);
  s_names = (const char *)(s_entries + s_count);
  if (s_names[h->names_size - 1] != '\0') {
    return false;
  }
  for (int i = 0; i < s_count; i++) {
    const entry_t *e = &s_entries[i];
    if (e->name >= h->names_size || e->offset > size || e->size > size - e->offset) {
      return false;
    }
  }
  return true;
}

bool pack_load(void) {
  int fd = open(PRINCE_PAK, O_RDONLY);
  if (fd < 0) {
    printf("No %s on the card: make it with apps/prince/tools/pack.py\n", PRINCE_PAK);
    return false;
  }
  off_t size = lseek(fd, 0, SEEK_END);
  lseek(fd, 0, SEEK_SET);
  s_pack = size > 0 ? pop_malloc((size_t)size) : NULL;
  off_t got = 0;
  while (s_pack && got < size) {
    size_t want = size - got < 32768 ? (size_t)(size - got) : 32768;
    ssize_t r = read(fd, s_pack + got, want);
    if (r <= 0) {
      break;
    }
    got += r;
  }
  close(fd);
  if (!s_pack) {
    printf("No memory for %s\n", PRINCE_PAK);
    return false;
  }
  if (got < size || !pack_check((size_t)size)) {
    printf("%s is damaged\n", PRINCE_PAK);
    return false;
  }
  return true;
}

/* The first entry whose name isn't before `name` (n bytes of it) */
static int pack_find(const char *name, size_t n) {
  int lo = 0, hi = s_count;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (strncmp(s_names + s_entries[mid].name, name, n) < 0) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

/* ---- files ---- */

typedef enum { AT_NONE, AT_PACK, AT_PACK_DIR, AT_CARD } where_t;

static bool ends(const char *s, const char *tail) {
  size_t n = strlen(s), t = strlen(tail);
  return n >= t && strcasecmp(s + n - t, tail) == 0;
}

/* Where the game's `path` is: an entry of the pack (*entry), one of its
 * folders, or a file on the card (*card, its path). Everything else (the
 * mods, a .DAT in the game's own folder, /usr/share) is known not to be
 * there without asking the card. */
#define CARD_PATH_MAX 96
static where_t locate(const char *path, const entry_t **entry, char *card) {
  while (path[0] == '.' && path[1] == '/') {
    path += 2;
  }
  if (path[0] == '/') {
    return AT_NONE;
  }
  if (strcmp(path, ".") == 0) {
    snprintf(card, CARD_PATH_MAX, "%s", PRINCE_DIR);
    return AT_CARD;
  }
  if (strncmp(path, "data/", 5) == 0) {
    size_t n = strlen(path);
    int i = pack_find(path, n + 1); /* with the NUL: the whole name */
    if (i < s_count) {
      const char *name = s_names + s_entries[i].name;
      if (strcmp(name, path) == 0) {
        *entry = &s_entries[i];
        return AT_PACK;
      }
    }
    i = pack_find(path, n);
    for (; i < s_count && strncmp(s_names + s_entries[i].name, path, n) == 0; i++) {
      if (s_names[s_entries[i].name + n] == '/') {
        return AT_PACK_DIR;
      }
    }
    return AT_NONE;
  }
  if (!strchr(path, '/') && strlen(path) < 32 && (ends(path, ".sav") || ends(path, ".hof") || ends(path, ".cfg"))) {
    snprintf(card, CARD_PATH_MAX, "%s/%.31s", PRINCE_DIR, path);
    return AT_CARD;
  }
  return AT_NONE;
}

typedef struct {
  int fd;             /* -1: in the pack, or the console */
  const uint8_t *mem; /* in the pack; NULL: the console */
  size_t size, pos;
  bool eof;
} file_t;

static file_t s_console = {-1, NULL, 0, 0, true};
FILE *const pop_stderr = (FILE *)&s_console;

FILE *pop_fopen(const char *path, const char *mode) {
  const entry_t *e = NULL;
  char card[CARD_PATH_MAX];
  file_t f = {-1, NULL, 0, 0, false};
  where_t at = locate(path, &e, card);
  if (at == AT_PACK && mode[0] == 'r') {
    f.mem = s_pack + e->offset;
    f.size = e->size;
  } else if (at == AT_CARD) {
    f.fd = open(card, mode[0] == 'r' ? O_RDONLY : O_WRONLY | O_CREAT | (mode[0] == 'a' ? O_APPEND : O_TRUNC), 0644);
    if (f.fd < 0) {
      return NULL;
    }
  } else {
    errno = ENOENT;
    return NULL;
  }
  file_t *p = pop_malloc(sizeof *p);
  if (!p) {
    if (f.fd >= 0) {
      close(f.fd);
    }
    return NULL;
  }
  *p = f;
  return (FILE *)p;
}

int pop_fclose(FILE *stream) {
  file_t *f = (file_t *)stream;
  if (f == &s_console) {
    return 0;
  }
  int r = f->fd >= 0 ? close(f->fd) : 0;
  pop_free(f);
  return r;
}

size_t pop_fread(void *buf, size_t size, size_t n, FILE *stream) {
  file_t *f = (file_t *)stream;
  size_t want = size * n, got = 0;
  if (want == 0) {
    return 0;
  }
  if (f->mem) {
    got = f->size - f->pos < want ? f->size - f->pos : want;
    memcpy(buf, f->mem + f->pos, got);
    f->pos += got;
  }
  while (f->fd >= 0 && got < want) {
    ssize_t r = read(f->fd, (char *)buf + got, want - got);
    if (r <= 0) {
      break;
    }
    got += (size_t)r;
  }
  f->eof = got < want;
  return got / size;
}

size_t pop_fwrite(const void *buf, size_t size, size_t n, FILE *stream) {
  file_t *f = (file_t *)stream;
  size_t want = size * n, put = 0;
  while (f->fd >= 0 && put < want) {
    ssize_t r = write(f->fd, (const char *)buf + put, want - put);
    if (r <= 0) {
      break;
    }
    put += (size_t)r;
  }
  return want ? put / size : 0;
}

int pop_fseek(FILE *stream, long off, int whence) {
  file_t *f = (file_t *)stream;
  if (f->mem) {
    long pos = off + (whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (long)f->pos : (long)f->size);
    if (pos < 0 || (size_t)pos > f->size) {
      return -1;
    }
    f->pos = (size_t)pos;
  } else if (f->fd < 0 || lseek(f->fd, off, whence) < 0) {
    return -1;
  }
  f->eof = false;
  return 0;
}

long pop_ftell(FILE *stream) {
  file_t *f = (file_t *)stream;
  return f->mem ? (long)f->pos : f->fd >= 0 ? (long)lseek(f->fd, 0, SEEK_CUR) : -1;
}

int pop_feof(FILE *stream) {
  return ((file_t *)stream)->eof;
}

/* Only SDLPoP.ini and names.txt are read with it, and neither is opened */
int pop_fscanf(FILE *stream, const char *fmt, ...) {
  (void)fmt;
  ((file_t *)stream)->eof = true;
  return EOF;
}

static int entry_stat(size_t size, mode_t mode, struct stat *st) {
  memset(st, 0, sizeof *st);
  st->st_mode = mode | 0644;
  st->st_size = (off_t)size;
  return 0;
}

int pop_fstat(FILE *stream, struct stat *st) {
  file_t *f = (file_t *)stream;
  return f->fd >= 0 ? fstat(f->fd, st) : entry_stat(f->size, S_IFREG, st);
}

int pop_stat(const char *path, struct stat *st) {
  const entry_t *e = NULL;
  char card[CARD_PATH_MAX];
  /* The game takes its saved settings (SDLPoP.cfg) only if they are newer
   * than SDLPoP.ini. There is no .ini here, the defaults serve: say it is
   * there, and old. */
  if (ends(path, "SDLPoP.ini")) {
    return entry_stat(0, S_IFREG, st);
  }
  switch (locate(path, &e, card)) {
  case AT_PACK:
    return entry_stat(e->size, S_IFREG, st);
  case AT_PACK_DIR:
    return entry_stat(0, S_IFDIR, st);
  case AT_CARD:
    return stat(card, st);
  default:
    memset(st, 0, sizeof *st); /* the game doesn't always look at the result */
    errno = ENOENT;
    return -1;
  }
}

int pop_access(const char *path, int mode) {
  struct stat st;
  (void)mode;
  return pop_stat(path, &st);
}

int pop_mkdir(const char *path, mode_t mode) {
  (void)path; /* PRINCE_DIR is there: the pack is in it */
  (void)mode;
  return 0;
}

int pop_remove(const char *path) {
  const entry_t *e = NULL;
  char card[CARD_PATH_MAX];
  return locate(path, &e, card) == AT_CARD ? unlink(card) : -1;
}

int pop_fprintf(FILE *stream, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n;
  if (((file_t *)stream)->fd < 0) {
    n = log_vprintf(fmt, ap);
  } else {
    char buf[256];
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n > 0) {
      pop_fwrite(buf, 1, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, stream);
    }
  }
  va_end(ap);
  return n;
}

/* ---- the rest ---- */

/* The decoder of .ogg music: never called, none of its files are in the pack */
void *stb_vorbis_open_memory(const unsigned char *mem, int len, int *error, const void *buf) {
  (void)mem, (void)len, (void)error, (void)buf;
  return NULL;
}

unsigned stb_vorbis_stream_length_in_samples(void *v) {
  (void)v;
  return 0;
}

int stb_vorbis_get_samples_short_interleaved(void *v, int channels, short *buf, int n) {
  (void)v, (void)channels, (void)buf, (void)n;
  return 0;
}

int stb_vorbis_seek_start(void *v) {
  (void)v;
  return 0;
}

void stb_vorbis_close(void *v) {
  (void)v;
}

/* The game's one use: "%d" */
int pop_sscanf(const char *s, const char *fmt, ...) {
  char *end;
  long v = strtol(s, &end, 10);
  if (strcmp(fmt, "%d") != 0 || end == s) {
    return 0;
  }
  va_list ap;
  va_start(ap, fmt);
  *va_arg(ap, int *) = (int)v;
  va_end(ap);
  return 1;
}

int pop_isspace(int c) {
  return c == ' ' || (c >= '\t' && c <= '\r');
}

static int lower(int c) {
  return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

int strcasecmp(const char *a, const char *b) {
  while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) {
    a++;
    b++;
  }
  return lower((unsigned char)*a) - lower((unsigned char)*b);
}

size_t strnlen(const char *s, size_t max) {
  size_t n = 0;
  while (n < max && s[n]) {
    n++;
  }
  return n;
}
