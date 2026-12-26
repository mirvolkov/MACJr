/*
 * I2C_SCAN.ELF -- which chips answer on the I2C bus of the external port,
 * as i2cdetect on Linux, through /dev/i2c.
 *
 *   i2c_scan [-w]
 *
 * -w  wait for a key before exiting, so the result stays on the screen:
 *     what the navigator starts it with (MACJR_PARAMS); in sh it just
 *     prints and returns.
 *
 *   0x20: 20 -- -- -- -- -- -- --
 *
 * A green number: a chip is at that address (7 bits). One the firmware
 * runs itself (the keyboard's) counts without being asked: /dev/i2c says
 * EBUSY. --: nobody.
 * 16 addresses a row where they fit, 8 on the board's panel.
 *
 * Exits 0, or 1 when the bus can't be scanned.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <i2c/smbus.h>
#include <linux/i2c-dev.h>

#include "macjr.h"

MACJR_PARAMS("-w\tScan the bus");

#define DEV   "/dev/i2c"
#define FIRST 0x08 /* the addresses below and from END on are reserved */
#define END   0x78

static int scan(int per_row) {
  int fd = open(DEV, O_RDWR);
  if (fd < 0) {
    printf("i2c_scan: %s: %s\n", DEV, strerror(errno));
    return 1;
  }
  int found = 0;
  for (int addr = FIRST - FIRST % per_row; addr < END; addr++) {
    if (addr % per_row == 0) {
      printf("%s\x1b[90m0x%02x:\x1b[0m", addr >= per_row && addr > FIRST ? "\n" : "", addr);
    }
    if (addr < FIRST) {
      printf("   ");
    } else if ((ioctl(fd, I2C_SLAVE, addr) < 0 && errno == EBUSY) ||
               i2c_smbus_write_quick(fd, I2C_SMBUS_WRITE) == 0) {
      found++;
      printf(" \x1b[92m%02x\x1b[0m", addr);
    } else if (errno == ENXIO) {
      printf(" \x1b[90m--\x1b[0m");
    } else { /* the bus itself: a line held low, no pull-ups */
      printf("\ni2c_scan: %s\n", strerror(errno));
      close(fd);
      return 1;
    }
  }
  close(fd);
  printf("\n%d found", found);
  return 0;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  bool wait = argc == 2 && strcmp(argv[1], "-w") == 0;
  if (argc > 1 && !wait) {
    printf("usage: i2c_scan [-w]\n");
    return 2;
  }
  int status = scan(macjr_tty_cols(tty) >= 5 + 16 * 3 ? 16 : 8);
  if (wait) {
    printf("  \x1b[90many key\x1b[0m");
    sys_getkey();
  } else if (status == 0) {
    printf("\n");
  }
  return status;
}
