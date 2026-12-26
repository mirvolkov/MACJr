/*
 * The C library the engine needs beyond what the firmware exports (see
 * doom/compat.h): FILE streams on open()/read()/lseek(), paths relative to
 * DOOM_DIR, console output to the system log, and a few small functions
 * (strcasecmp, toupper, the sscanf the engine uses).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "logdev.h"
#include "platform.h"

void *dg_malloc(size_t n);
void dg_free(void *p);

static bool space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* ---- memory ---- */

typedef struct block {
  struct block *next, *prev;
  size_t size;
  size_t pad; /* 16 bytes: what follows is as aligned as the block */
} block_t;

static block_t *s_blocks;

void *dg_malloc_caps(size_t n, uint32_t caps) {
  block_t *b = n > INT32_MAX ? NULL : heap_caps_realloc(NULL, sizeof *b + n, caps);
  if (!b) {
    return NULL;
  }
  b->size = n;
  b->prev = NULL;
  b->next = s_blocks;
  if (s_blocks) {
    s_blocks->prev = b;
  }
  s_blocks = b;
  return b + 1;
}

void *dg_malloc(size_t n) {
  return dg_malloc_caps(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void *dg_calloc(size_t n, size_t size) {
  if (size && n > INT32_MAX / size) {
    return NULL;
  }
  void *p = dg_malloc(n * size);
  return p ? memset(p, 0, n * size) : NULL;
}

void dg_free(void *p) {
  if (!p) {
    return;
  }
  block_t *b = (block_t *)p - 1;
  if (b->prev) {
    b->prev->next = b->next;
  } else {
    s_blocks = b->next;
  }
  if (b->next) {
    b->next->prev = b->prev;
  }
  heap_caps_free(b);
}

void *dg_realloc(void *p, size_t n) {
  void *q = dg_malloc(n);
  if (q && p) {
    size_t old = ((block_t *)p - 1)->size;
    memcpy(q, p, old < n ? old : n);
    dg_free(p);
  }
  return q;
}

char *dg_strdup(const char *s) {
  size_t n = strlen(s) + 1;
  char *p = dg_malloc(n);
  return p ? memcpy(p, s, n) : NULL;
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

/* ---- paths ---- */

/* `path` as the firmware takes it: absolute stays, "./x" and "x" become
 * DOOM_DIR "/x". In `buf` (DG_PATH_MAX bytes) when changed. */
#define DG_PATH_MAX 256

static const char *dg_path(const char *path, char *buf) {
  if (path[0] == '/') {
    return path;
  }
  while (path[0] == '.' && path[1] == '/') {
    path += 2;
  }
  if (path[0] == '.' && path[1] == '\0') {
    path++;
  }
  snprintf(buf, DG_PATH_MAX, "%s%s%s", DOOM_DIR, *path ? "/" : "", path);
  return buf;
}

int dg_remove(const char *path) {
  char buf[DG_PATH_MAX];
  return unlink(dg_path(path, buf));
}

int dg_rename(const char *from, const char *to) {
  char a[DG_PATH_MAX], b[DG_PATH_MAX];
  const char *pa = dg_path(from, a), *pb = dg_path(to, b);
  unlink(pb); /* FAT's rename doesn't replace */
  return rename(pa, pb);
}

int dg_mkdir(const char *path, mode_t mode) {
  char buf[DG_PATH_MAX];
  const char *p = dg_path(path, buf);
  char dir[DG_PATH_MAX];
  snprintf(dir, sizeof dir, "%s", p);
  size_t n = strlen(dir);
  while (n > 1 && dir[n - 1] == '/') {
    dir[--n] = '\0'; /* "x/" -> "x" */
  }
  return mkdir(dir, mode);
}

/* ---- the console: lines to the system log ---- */

static char s_line[LOG_BODY_MAX];
static size_t s_len;

static void con_put(const char *s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '\n' || s_len == sizeof s_line - 1) {
      s_line[s_len] = '\0';
      if (s_len) {
        log_write(LOG_INFO, "doom", "%s", s_line);
      }
      s_len = 0;
      if (s[i] == '\n') {
        continue;
      }
    }
    s_line[s_len++] = s[i];
  }
}

static int con_vprintf(const char *fmt, va_list ap) {
  char buf[256];
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  con_put(buf, n < 0 ? 0 : (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
  return n;
}

int dg_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = con_vprintf(fmt, ap);
  va_end(ap);
  return n;
}

int dg_puts(const char *s) {
  con_put(s, strlen(s));
  con_put("\n", 1);
  return 0;
}

int dg_putchar(int c) {
  char ch = (char)c;
  con_put(&ch, 1);
  return c;
}

/* ---- FILE streams ---- */

typedef struct {
  int fd;       /* -1: the console (stdout, stderr) */
  bool error;
} dg_file_t;

static dg_file_t s_console = {-1, false};
FILE *const dg_stdout = (FILE *)&s_console;
FILE *const dg_stderr = (FILE *)&s_console;

FILE *dg_fopen(const char *path, const char *mode) {
  char buf[DG_PATH_MAX];
  int flags;
  switch (mode[0]) {
  case 'r':
    flags = strchr(mode, '+') ? O_RDWR : O_RDONLY;
    break;
  case 'w':
    flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    break;
  case 'a':
    flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    break;
  default:
    errno = EINVAL;
    return NULL;
  }
  int fd = open(dg_path(path, buf), flags, 0644);
  if (fd < 0) {
    return NULL;
  }
  dg_file_t *f = dg_malloc(sizeof *f);
  if (!f) {
    close(fd);
    errno = ENOMEM;
    return NULL;
  }
  f->fd = fd;
  f->error = false;
  return (FILE *)f;
}

int dg_fclose(FILE *stream) {
  dg_file_t *f = (dg_file_t *)stream;
  if (f == &s_console) {
    return 0;
  }
  int r = close(f->fd);
  dg_free(f);
  return r;
}

int dg_fflush(FILE *stream) {
  (void)stream;
  return 0;
}

size_t dg_fread(void *buf, size_t size, size_t n, FILE *stream) {
  dg_file_t *f = (dg_file_t *)stream;
  size_t want = size * n, got = 0;
  if (f->fd < 0 || want == 0) {
    return 0;
  }
  while (got < want) {
    ssize_t r = read(f->fd, (char *)buf + got, want - got);
    if (r <= 0) {
      f->error = r < 0;
      break;
    }
    got += (size_t)r;
  }
  return got / size;
}

size_t dg_fwrite(const void *buf, size_t size, size_t n, FILE *stream) {
  dg_file_t *f = (dg_file_t *)stream;
  size_t want = size * n, put = 0;
  if (want == 0) {
    return 0;
  }
  if (f->fd < 0) {
    con_put(buf, want);
    return n;
  }
  while (put < want) {
    ssize_t r = write(f->fd, (const char *)buf + put, want - put);
    if (r <= 0) {
      f->error = true;
      break;
    }
    put += (size_t)r;
  }
  return put / size;
}

int dg_fseek(FILE *stream, long off, int whence) {
  dg_file_t *f = (dg_file_t *)stream;
  return f->fd < 0 || lseek(f->fd, off, whence) < 0 ? -1 : 0;
}

long dg_ftell(FILE *stream) {
  dg_file_t *f = (dg_file_t *)stream;
  return f->fd < 0 ? -1 : (long)lseek(f->fd, 0, SEEK_CUR);
}

int dg_vfprintf(FILE *stream, const char *fmt, va_list ap) {
  dg_file_t *f = (dg_file_t *)stream;
  if (f->fd < 0) {
    return con_vprintf(fmt, ap);
  }
  char buf[512];
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  if (n > 0) {
    dg_fwrite(buf, 1, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, stream);
  }
  return n;
}

int dg_fprintf(FILE *stream, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = dg_vfprintf(stream, fmt, ap);
  va_end(ap);
  return n;
}

int dg_fputc(int c, FILE *stream) {
  unsigned char ch = (unsigned char)c;
  return dg_fwrite(&ch, 1, 1, stream) == 1 ? c : EOF;
}

/* ---- the rest ---- */

/* The engine's uses only: one number, %x, %i or %d, after optional
 * literal text ("%x", "%i", " 0x%x"). Spaces in the format skip spaces. */
int dg_sscanf(const char *str, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int done = 0;
  while (*fmt) {
    if (space(*fmt)) {
      while (space(*str)) {
        str++;
      }
      fmt++;
    } else if (fmt[0] == '%' && (fmt[1] == 'x' || fmt[1] == 'i' || fmt[1] == 'd')) {
      char *end;
      long v = strtol(str, &end, fmt[1] == 'x' ? 16 : fmt[1] == 'i' ? 0 : 10);
      if (end == str) {
        break;
      }
      *va_arg(ap, int *) = (int)v;
      done++;
      str = end;
      fmt += 2;
    } else if (*fmt == *str) {
      fmt++;
      str++;
    } else {
      break;
    }
  }
  va_end(ap);
  return done;
}

int dg_system(const char *cmd) {
  (void)cmd;
  return -1;
}

int toupper(int c) {
  return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

int strcasecmp(const char *a, const char *b) {
  for (;; a++, b++) {
    int ca = toupper((unsigned char)*a), cb = toupper((unsigned char)*b);
    if (ca != cb || !ca) {
      return ca - cb;
    }
  }
}

