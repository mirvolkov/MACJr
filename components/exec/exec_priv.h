#ifndef MACJR_EXEC_PRIV_H
#define MACJR_EXEC_PRIV_H

#include <stdbool.h>

/* The next key for a read() of /dev/tty (ttydev.c): a code as
 * sys_getkey() gives it, waiting for one if `block`; -EAGAIN if none is
 * waiting and not `block`, -EPERM outside the program's task. */
int exec_tty_key(bool block);

/* The calling process's tty: what its /dev/tty descriptors reach. NULL in
 * the kernel. */
#include "tty/tty.h"
macjr_tty_t *exec_tty(void);

/* A blocking driver call (pipedev.c) waits in slices this long and calls
 * exec_sig_point() in between. */
#define EXEC_SIG_POLL_MS 50

/* Signals: bits of a process's pending set, raised by the kernel (or
 * another process) and delivered to the process in its own task at its
 * next safe point. Kill: end it (exit code EXEC_KILLED). */
#define EXEC_SIG_KILL (1u << 0)
/* Background: tell the process (SYS_STATE_BG) and suspend it. */
#define EXEC_SIG_BG (1u << 1)
/* Active again: tell it (SYS_STATE_ACTIVE). */
#define EXEC_SIG_FG (1u << 2)

/* exec_kill_pending(): exec.h */
#include "exec.h"

/* A safe point: deliver the signals pending for the calling process. A
 * kill ends it here (sys_exit() with EXEC_KILLED: nothing after it runs).
 * Call it holding no lock, no turn. Does nothing in the kernel. */
void exec_sig_point(void);

/* Kill every process running on the terminal of `tty` (a pty's) and its
 * children, wait until they are gone, and reap the ones that were the
 * caller's children. Nothing if `tty` has no terminal of its own. */
void exec_term_kill(macjr_tty_t *tty);

/* Free the hardware the program left taken (exec_hw.c). */
void exec_hw_release(void);

#endif
