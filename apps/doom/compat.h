/*
 * Included first into every engine source (apps/Makefile, -include): the C
 * library calls MacJr's firmware doesn't give a program, or gives in a way
 * the engine can't use, become doom/libc.c's dg_* ones.
 *
 *   FILE      the firmware has no FILE streams for programs: dg_fopen() and
 *             the rest are on open()/read()/lseek(), which close with the
 *             program even when it is killed
 *   paths     the engine names its files relative to "." (default.cfg,
 *             .savegame/); there is no current directory, so they are taken
 *             relative to DOOM_DIR
 *   console   printf() and the rest go to the system log (cat
 *             /sdcard/LOG/doom.LOG), not the tty, whose text would be drawn
 *             over the game
 *   memory    malloc() and the rest: PSRAM, on a list, so that all of it goes
 *             back when the game ends (the kernel doesn't track a program's)
 */
#ifndef DOOM_COMPAT_H
#define DOOM_COMPAT_H

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

FILE *dg_fopen(const char *path, const char *mode);
int dg_fclose(FILE *f);
int dg_fflush(FILE *f);
size_t dg_fread(void *buf, size_t size, size_t n, FILE *f);
size_t dg_fwrite(const void *buf, size_t size, size_t n, FILE *f);
int dg_fseek(FILE *f, long off, int whence);
long dg_ftell(FILE *f);
int dg_fprintf(FILE *f, const char *fmt, ...);
int dg_vfprintf(FILE *f, const char *fmt, va_list ap);
int dg_fputc(int c, FILE *f);
int dg_printf(const char *fmt, ...);
int dg_puts(const char *s);
int dg_putchar(int c);
int dg_remove(const char *path);
int dg_rename(const char *from, const char *to);
int dg_mkdir(const char *path, mode_t mode);
int dg_sscanf(const char *str, const char *fmt, ...);
int dg_system(const char *cmd);
void *dg_malloc(size_t n);
void *dg_calloc(size_t n, size_t size);
void *dg_realloc(void *p, size_t n);
void dg_free(void *p);
char *dg_strdup(const char *s);
extern FILE *const dg_stdout;
extern FILE *const dg_stderr;

#undef stdout
#undef stderr
#define stdout   dg_stdout
#define stderr   dg_stderr
#define fopen    dg_fopen
#define fclose   dg_fclose
#define fflush   dg_fflush
#define fread    dg_fread
#define fwrite   dg_fwrite
#define fseek    dg_fseek
#define ftell    dg_ftell
#define fprintf  dg_fprintf
#define vfprintf dg_vfprintf
#define fputc    dg_fputc
#define printf   dg_printf
#define puts     dg_puts
#undef putchar /* stdio.h has it as a macro */
#define putchar  dg_putchar
#define remove   dg_remove
#define rename   dg_rename
#define mkdir    dg_mkdir
#define sscanf   dg_sscanf
#define system   dg_system
#define malloc   dg_malloc
#define calloc   dg_calloc
#define realloc  dg_realloc
#define free     dg_free
#undef strdup
#define strdup   dg_strdup

#ifdef WEAK_LOOKUPS /* r_data.c: r_index.c's win over its own */
#pragma weak R_GenerateLookup
#pragma weak R_InitSpriteLumps
#endif

#endif
