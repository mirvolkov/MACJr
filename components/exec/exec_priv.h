#ifndef MACJR_EXEC_PRIV_H
#define MACJR_EXEC_PRIV_H

#include <stdbool.h>

/* The next key for a read() of /dev/tty (ttydev.c): a code as
 * sys_getkey() gives it, waiting for one if `block`; -EAGAIN if none is
 * waiting and not `block`, -EPERM outside the program's task. */
int exec_tty_key(bool block);

/* A blocking driver call (pipedev.c) waits in slices this long and calls
 * exec_kill_point() in between. */
#define EXEC_KILL_POLL_MS 50

/* True if the calling process is being killed (false in the kernel). */
bool exec_kill_pending(void);

/* End the calling process here if it is being killed (sys_exit() with
 * EXEC_KILLED: nothing after it runs). Holding no lock, no turn. Does
 * nothing in the kernel. */
void exec_kill_point(void);

/* Free the hardware the program left taken (exec_hw.c). */
void exec_hw_release(void);

#endif
