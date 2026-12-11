#ifndef MACJR_BOOT_H
#define MACJR_BOOT_H

#include <stddef.h>

#include "macjr.h"
#include "tty/tty.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A program built into the firmware (development: no SD card round trip). */
typedef struct {
  const char *name; /* as shown in the navigator */
  macjr_main_t main;
} boot_builtin_t;

/* The arguments picked for a program from its MACJR_PARAMS list
 * (macjr.h): argv[1..argc] as exec_launch_args() takes them, in `buf`. */
#define BOOT_ARGS_MAX 8 /* = EXEC_ARGS_MAX */
typedef struct {
  int argc;
  char *argv[BOOT_ARGS_MAX];
  char buf[256];
} boot_args_t;

/* The boot shell: a file navigator over the SD card in the style of DOS
 * Navigator, on `tty`. It starts in the card's root, where the
 * `n_builtins` built-in programs are listed first, and blocks until В↑
 * picks a program. A built-in one goes to `*builtin`; for a *.ELF file,
 * or a *.PY script to run, `*builtin` is NULL and its full path goes to
 * `path`. A program (*.ELF) that declares parameters (MACJR_PARAMS) gets
 * them asked for first -- a list to pick a line from, an input for each
 * value -- and the ones picked go to `*args` (argc 0: none; Cx there goes
 * back to the navigator). The directory and
 * the selection are kept for the next call, so the navigator comes back
 * where it was when the program ends. Call after keyboard_init(). */
void boot_select(macjr_tty_t *tty, const boot_builtin_t *builtins, int n_builtins, char *path, size_t path_len,
                 const boot_builtin_t **builtin, boot_args_t *args);

#ifdef __cplusplus
}
#endif

#endif
