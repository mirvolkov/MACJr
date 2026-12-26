#ifndef _SYS_IOCTL_H
#define _SYS_IOCTL_H

#include <asm/ioctls.h>

int ioctl(int fd, int request, ...);

#endif
