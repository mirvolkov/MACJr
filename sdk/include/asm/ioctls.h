#ifndef _ASM_IOCTLS_H
#define _ASM_IOCTLS_H

/* Requests of a serial port, /dev/uart, with Linux's numbers */
#define TCSBRK   0x5409 /* 0: a break of 0.25 s; else wait for the output, as tcdrain() */
#define TCFLSH   0x540B
#define TIOCMGET 0x5415 /* int *: the modem lines */
#define TIOCMBIS 0x5416 /* int *: assert these */
#define TIOCMBIC 0x5417 /* int *: release these */
#define TIOCMSET 0x5418 /* int *: assert these, release the others */
#define TIOCSBRK 0x5427 /* break on */
#define TIOCCBRK 0x5428 /* break off */

/* int *: received bytes waiting. The one number that isn't Linux's: it is
 * lwIP's (lwip/sockets.h), so both headers can be included. */
#ifndef FIONREAD
#define FIONREAD ((long)0x4004667FUL)
#endif
#define TIOCINQ FIONREAD

/* The modem lines; the board's port has RTS and CTS */
#define TIOCM_DTR  0x002
#define TIOCM_RTS  0x004
#define TIOCM_CTS  0x020
#define TIOCM_CAR  0x040
#define TIOCM_CD   TIOCM_CAR
#define TIOCM_RNG  0x080
#define TIOCM_RI   TIOCM_RNG
#define TIOCM_DSR  0x100
#define TIOCM_LOOP 0x8000 /* what is sent is received, inside the chip */

#endif
