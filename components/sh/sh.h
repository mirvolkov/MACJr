#ifndef MACJR_SH_H
#define MACJR_SH_H

#include "tty/tty.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * sh: a minimal command shell, the program an SSH session runs (sshd) and a
 * built-in of the navigator. It reads a line, splits it into words and
 * runs the program it names from /bin as a child process on the same tty
 * (sys_spawn(), then sys_wait(): the child has the keys until it ends);
 * a trailing & runs it in the background. Built-in commands: help, exit,
 * cd, pwd, ls, cat, echo, ps, kill, clear.
 *
 *   sh             interactive, until exit (or Cx / ^D on an empty line)
 *   sh -c "line"   runs one line and ends with its exit code
 *
 * A firmware built-in for now (development); its entry is a program's.
 */
int sh_main(int argc, char **argv, macjr_tty_t *tty);

#ifdef __cplusplus
}
#endif

#endif
