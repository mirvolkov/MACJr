#ifndef _TERMIOS_H
#define _TERMIOS_H

/* Serial port settings, for /dev/uart: tcgetattr(), tcsetattr(), ... */
#include <sys/termios.h>
#include <asm/termbits.h>

/* Bytes as they are: 8 bits, no parity, no translation */
static inline void cfmakeraw(struct termios *t) {
  t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
  t->c_oflag &= ~OPOST;
  t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  t->c_cflag &= ~(CSIZE | PARENB);
  t->c_cflag |= CS8;
  t->c_cc[VMIN] = 1;
  t->c_cc[VTIME] = 0;
}

/* Both directions; B9600 or the plain number, 9600 */
static inline int cfsetspeed(struct termios *t, speed_t speed) {
  return cfsetispeed(t, speed) != 0 ? -1 : cfsetospeed(t, speed);
}

#endif
