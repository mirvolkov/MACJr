#ifndef _LINUX_IOCTL_H
#define _LINUX_IOCTL_H

/* How an ioctl request says its direction, size, driver and number: as on
 * ARM Linux. _IO(), _IOR() and _IOW() are left out: lwIP's sockets.h has
 * its own, different ones. */
#define _IOC_NRSHIFT   0
#define _IOC_TYPESHIFT 8
#define _IOC_SIZESHIFT 16
#define _IOC_DIRSHIFT  30
#define _IOC_SIZEBITS  14

#define _IOC_NONE  0U
#define _IOC_WRITE 1U /* the program gives data */
#define _IOC_READ  2U /* the program gets data */

#define _IOC(dir, type, nr, size) \
  (((unsigned)(dir) << _IOC_DIRSHIFT) | ((unsigned)(type) << _IOC_TYPESHIFT) | \
   ((unsigned)(nr) << _IOC_NRSHIFT) | ((unsigned)(size) << _IOC_SIZESHIFT))

#define _IOC_DIR(req)  ((unsigned)(req) >> _IOC_DIRSHIFT)
#define _IOC_TYPE(req) (((unsigned)(req) >> _IOC_TYPESHIFT) & 0xff)
#define _IOC_NR(req)   ((unsigned)(req) & 0xff)
#define _IOC_SIZE(req) (((unsigned)(req) >> _IOC_SIZESHIFT) & ((1U << _IOC_SIZEBITS) - 1))

#endif
