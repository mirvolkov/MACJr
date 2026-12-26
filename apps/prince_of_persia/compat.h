/*
 * Included first into every source of the game (apps/Makefile, -include):
 * its feature switches, and the C library calls MacJr's firmware doesn't
 * give a program, or gives in a way the game can't use, as libc.c's pop_*.
 *
 *   memory   from PSRAM, on a list, given back when the program ends (the
 *            firmware doesn't do that, and the game leaves it to exit())
 *   files    "data/..." comes out of the pack file, in memory; saved games
 *            and settings are files in PRINCE_DIR; nothing else exists
 *   console  printf() and the rest go to the system log, not over the game
 */
#ifndef PRINCE_COMPAT_H
#define PRINCE_COMPAT_H

/* The game's own switches (its config.h has a guard, so this is the only
 * time it is read), less what has no use here. Replays alone take 345 KB. */
#include "config.h"
#undef USE_REPLAY
#undef USE_SCREENSHOT
#undef USE_LIGHTING
#undef USE_COLORED_TORCHES
#undef USE_FAST_FORWARD
#undef USE_AUTO_INPUT_MODE

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void *pop_malloc(size_t n);
void *pop_calloc(size_t n, size_t size);
void *pop_realloc(void *p, size_t n);
void pop_free(void *p);
char *pop_strdup(const char *s);
FILE *pop_fopen(const char *path, const char *mode);
int pop_fclose(FILE *f);
size_t pop_fread(void *buf, size_t size, size_t n, FILE *f);
size_t pop_fwrite(const void *buf, size_t size, size_t n, FILE *f);
int pop_fseek(FILE *f, long off, int whence);
long pop_ftell(FILE *f);
int pop_feof(FILE *f);
int pop_fscanf(FILE *f, const char *fmt, ...);
int pop_fstat(FILE *f, struct stat *st);
int pop_stat(const char *path, struct stat *st);
int pop_access(const char *path, int mode);
int pop_mkdir(const char *path, mode_t mode);
int pop_remove(const char *path);
int pop_printf(const char *fmt, ...);
int pop_fprintf(FILE *f, const char *fmt, ...);
void pop_perror(const char *s);
int pop_sscanf(const char *s, const char *fmt, ...);
int pop_isspace(int c);
_Noreturn void pop_exit(int code);
extern FILE *const pop_stderr;

#undef isspace
#undef stderr
#define stderr       pop_stderr
#define malloc(n)    pop_malloc(n)
#define calloc(n, s) pop_calloc(n, s)
#define realloc(p, n) pop_realloc(p, n)
#define free(p)      pop_free(p)
#define strdup(s)    pop_strdup(s)
#define fopen        pop_fopen
#define fclose       pop_fclose
#define fread        pop_fread
#define fwrite       pop_fwrite
#define fseek        pop_fseek
#define ftell        pop_ftell
#define feof         pop_feof
#define fscanf       pop_fscanf
#define fileno(f)    (f) /* only for fstat() */
#define fstat(f, st) pop_fstat(f, st)
#define stat(p, st)  pop_stat(p, st)
#define access(p, m) pop_access(p, m)
#define mkdir(p, m)  pop_mkdir(p, m)
#define remove(p)    pop_remove(p)
#define printf       pop_printf
#define fprintf      pop_fprintf
#define perror       pop_perror
#define sscanf       pop_sscanf
#define isspace      pop_isspace
#define strtoimax(s, e, b) strtoll(s, e, b)
#define exit(code)   pop_exit(code)
/* $SDLPOP_SAVE_PATH: the saved games go to "./...", PRINCE_DIR; $HOME: no such folder */
#define getenv(n)    ((char *)(strcmp(n, "SDLPOP_SAVE_PATH") == 0 ? "." : "/none"))

#ifdef WEAK_FADES /* seg009.c: fade.c has its own */
#pragma weak fade_in_frame
#pragma weak fade_out_frame
#endif

#endif
