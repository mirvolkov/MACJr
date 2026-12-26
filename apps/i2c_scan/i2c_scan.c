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
 *   0x20: 0x20   --   --   --   --   --   --   --
 *
 * A green number: a chip is at that address (7 bits). One the firmware
 * runs itself (the keyboard's) counts without being asked: /dev/i2c says
 * EBUSY. --: nobody.
 * 16 addresses a row where they fit, else 8. The board's panel has no room
 * for gaps between them: there neighbours differ in the shade of green.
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

#define LABEL 5 /* "0x20:" */
#define CELL  4 /* "0x20" */

static int scan(int cols) {
  int per_row = cols > LABEL + 16 * (CELL + 1) ? 16 : 8;
  bool gaps = cols > LABEL + per_row * (CELL + 1);
  const char *gap = gaps ? " " : "";
  int fd = open(DEV, O_RDWR);
  if (fd < 0) {
    printf("i2c_scan: %s: %s\n", DEV, strerror(errno));
    return 1;
  }
  int found = 0;
  for (int addr = FIRST - FIRST % per_row; addr < END; addr++) {
    if (addr % per_row == 0) {
      printf("%s\x1b[90m0x%02x:\x1b[0m%s", addr >= per_row && addr > FIRST ? "\n" : "", addr,
             gaps ? "" : " ");
    }
    if (addr < FIRST) {
      printf("%s    ", gap);
    } else if ((ioctl(fd, I2C_SLAVE, addr) < 0 && errno == EBUSY) ||
               i2c_smbus_write_quick(fd, I2C_SMBUS_WRITE) == 0) {
      found++;
      printf("%s\x1b[%dm0x%02x\x1b[0m", gap, gaps || addr % 2 == 0 ? 92 : 32, addr);
    } else if (errno == ENXIO) {
      printf("%s\x1b[90m  --\x1b[0m", gap);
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
  int status = scan(macjr_tty_cols(tty));
  if (wait) {
    printf("  \x1b[90many key\x1b[0m");
    sys_getkey();
  } else if (status == 0) {
    printf("\n");
  }
  return status;
}
