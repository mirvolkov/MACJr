#ifndef _SYS_TERMIOS_H
#define _SYS_TERMIOS_H

/* The firmware's values (ESP-IDF's <sys/termios.h>), for <termios.h>: serial
 * port settings, for /dev/uart. Only what it has. */
typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned short tcflag_t;

/* c_cc */
#define VMIN      5
#define VTIME     10
#define NCCS      11

/* c_iflag */
#define BRKINT    (1u << 0)
#define ICRNL     (1u << 1)
#define IGNBRK    (1u << 2)
#define IGNCR     (1u << 3)
#define IGNPAR    (1u << 4)
#define INLCR     (1u << 5)
#define INPCK     (1u << 6)
#define ISTRIP    (1u << 7)
#define IXANY     (1u << 9)
#define IXOFF     (1u << 10)
#define IXON      (1u << 11)
#define PARMRK    (1u << 12)

/* c_oflag */
#define OPOST     (1u <<  0)
#define ONLCR     (1u <<  2)
#define OCRNL     (1u <<  3)

/* c_cflag */
#define CSIZE     (3u << 0)
#define CS5       (0u << 0)
#define CS6       (1u << 0)
#define CS7       (2u << 0)
#define CS8       (3u << 0)
#define CSTOPB    (1u << 2)
#define CREAD     (1u << 3)
#define PARENB    (1u << 4)
#define PARODD    (1u << 5)
#define HUPCL     (1u << 6)
#define CLOCAL    (1u << 7)
#define BOTHER    (1u << 10)

/* c_lflag */
#define ECHO      (1u << 0)
#define ECHOE     (1u << 1)
#define ECHOK     (1u << 2)
#define ECHONL    (1u << 3)
#define ICANON    (1u << 4)
#define IEXTEN    (1u << 5)
#define ISIG      (1u << 6)

/* speeds */
#define B0        0
#define B50       1
#define B75       2
#define B110      3
#define B134      4
#define B150      5
#define B200      6
#define B300      7
#define B600      8
#define B1200     9
#define B1800     10
#define B2400     11
#define B4800     12
#define B9600     13
#define B19200    14
#define B38400    15
#define B57600    16
#define B115200   17
#define B230400   18
#define B460800   19
#define B500000   20
#define B576000   21
#define B921600   22
#define B1000000  23
#define B1152000  24
#define B1500000  25
#define B2000000  26
#define B2500000  27
#define B3000000  28
#define B3500000  29
#define B4000000  30

/* tcsetattr(), tcflush() */
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2
#define TCIFLUSH  0
#define TCIOFLUSH 1
#define TCOFLUSH  2

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_cc[NCCS];
    speed_t c_ispeed;
    speed_t c_ospeed;
};

int tcgetattr(int fd, struct termios *t);
int tcsetattr(int fd, int actions, const struct termios *t);
int tcdrain(int fd);
int tcflush(int fd, int which);
int tcsendbreak(int fd, int duration);
speed_t cfgetispeed(const struct termios *t);
speed_t cfgetospeed(const struct termios *t);
int cfsetispeed(struct termios *t, speed_t speed);
int cfsetospeed(struct termios *t, speed_t speed);

#endif
