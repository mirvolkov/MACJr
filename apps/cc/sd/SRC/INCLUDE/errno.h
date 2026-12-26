#ifndef _ERRNO_H
#define _ERRNO_H

/* Why the last call failed; strerror() (string.h) names it. The numbers
 * are the firmware's (picolibc's). */
int *__errno(void);
#define errno (*__errno())

#define EPERM       1
#define ENOENT      2
#define EIO         5
#define ENXIO       6  /* /dev/i2c: the chip doesn't answer */
#define EBADF       9
#define EAGAIN      11 /* O_NONBLOCK: nothing there now */
#define EWOULDBLOCK EAGAIN
#define ENOMEM      12
#define EACCES      13
#define EFAULT      14
#define EBUSY       16 /* /dev/i2c: the firmware runs that chip */
#define EEXIST      17
#define ENODEV      19
#define ENOTDIR     20
#define EISDIR      21
#define EINVAL      22
#define ENFILE      23
#define EMFILE      24
#define ENOTTY      25
#define ENOSPC      28
#define EPIPE       32
#define ENOSYS      88
#define EOPNOTSUPP  95
#define ETIMEDOUT   116

#endif
