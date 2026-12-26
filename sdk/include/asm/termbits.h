#ifndef _ASM_TERMBITS_H
#define _ASM_TERMBITS_H

/* What ESP-IDF's <sys/termios.h> leaves out of c_cflag */
#ifndef CRTSCTS
#define CRTSCTS (1u << 11) /* RTS/CTS flow control */
#endif

#endif
