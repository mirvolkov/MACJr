#ifndef MACJR_PIPEDEV_H
#define MACJR_PIPEDEV_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * /dev/pipe: pipes between processes (see pipedev.c). A pipe is a byte
 * stream with a read end and a write end; pipe <n> is the file
 * PIPE_DEV "/<n>", opened read-only for its read end and write-only for
 * its write end, as many times as wanted. sys_pipe() (macjr.h) makes one
 * and opens both ends.
 */
#define PIPE_DEV "/dev/pipe"

/* Bytes a pipe holds. A write of at most this many bytes is never mixed
 * with another writer's (PIPE_BUF on Unix). */
#define PIPE_SIZE 2048

/* Pipes at a time, all processes together. */
#define PIPE_MAX 8

/* Register PIPE_DEV. At boot; again does nothing. */
esp_err_t pipedev_init(void);

/* A new pipe with no ends open yet: its number (>= 0), or -ENFILE (all
 * PIPE_MAX in use), -ENOMEM. It goes away once its ends have been opened
 * and all closed again, or at pipedev_drop() if none was opened. */
int pipedev_create(void);

/* Free pipe `n` if no end of it is open: for a pipe just made whose ends
 * couldn't be opened. */
void pipedev_drop(int n);

#ifdef __cplusplus
}
#endif

#endif
