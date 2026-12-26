/*
 * SPIDEV_TEST.ELF -- tries the SPI bus through /dev/spi, with the options
 * of Linux's spidev_test.
 *
 *   spidev_test [-D dev] [-s hz] [-d us] [-b bits] [-HOLCN3l] [-v]
 *               [-p data] [-S size -I count] [-T] [-w]
 *
 * -D  the device (/dev/spi)       -s  the speed, Hz (500000)
 * -d  delay after a transfer, us  -b  bits per word (8)
 * -H  clock phase  -O  clock polarity  -L  least significant bit first
 * -N  no chip select  -C  chip select high  -3  one data line  -l  loopback
 * -v  show the bytes sent
 * -p  what to send: text, "\xNN" for any byte (else a test pattern)
 * -S  -I  send `count` transfers of `size` bytes and show the rate
 * -T  MACJr's own: color bars on the display, drawn over /dev/spi only,
 *     until a key is pressed (at 40 MHz unless -s says otherwise)
 * -w  wait for a key before exiting (the navigator's: MACJR_PARAMS)
 *
 * The bus is the display's and has no MISO line: nothing is received, so
 * unlike Linux's there is no RX to show or compare. Without -N the bytes go
 * to the display as data. What the device can't do (-C -3 -l, other word
 * sizes) it refuses, and this says so.
 *
 * Exits 0, 1 when a call failed, 2 for wrong options.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/spi/spidev.h>

#include "macjr.h"

MACJR_PARAMS("-T\tColor bars on the display\n"
             "-v -w\tSend a test pattern\n"
             "-N -s 80000000 -S 65536 -I 64 -w\tMeasure the speed");

#define PANEL_W  320
#define PANEL_H  240
#define MAX_SIZE (1024 * 1024)

/* The panel's commands (ST7789) */
#define CASET 0x2A
#define RASET 0x2B
#define RAMWR 0x2C

typedef struct {
  const char *dev;
  uint32_t mode, speed;
  uint8_t bits;
  uint16_t delay;
  bool verbose;
} opts_t;

static int failed(const char *what) {
  printf("spidev_test: %s: %s\n", what, strerror(errno));
  return 1;
}

/* As the Linux tool prints them: offset, bytes, text; as many bytes a row
 * as the terminal has room for. */
static void dump(const uint8_t *b, size_t len, int cols) {
  size_t per_row = cols >= 6 + 32 * 4 ? 32 : cols >= 6 + 16 * 4 ? 16 : 8;
  for (size_t at = 0; at < len; at += per_row) {
    printf("\x1b[90m%03X\x1b[0m", (unsigned)at);
    for (size_t i = at; i < at + per_row; i++) {
      if (i < len) {
        printf(" %02X", b[i]);
      } else {
        printf("   ");
      }
    }
    printf(" ");
    for (size_t i = at; i < at + per_row && i < len; i++) {
      printf("%c", b[i] >= 0x20 && b[i] < 0x7f ? b[i] : '.');
    }
    printf("\n");
  }
}

static int hex(char c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "\xNN" in `s` to bytes, in place; the length. */
static size_t unescape(char *s) {
  size_t n = 0;
  for (const char *p = s; *p;) {
    if (p[0] == '\\' && p[1] == 'x' && hex(p[2]) >= 0 && hex(p[3]) >= 0) {
      s[n++] = (char)(hex(p[2]) << 4 | hex(p[3]));
      p += 4;
    } else {
      s[n++] = *p++;
    }
  }
  return n;
}

static int transfer(int fd, const opts_t *o, const void *buf, size_t len) {
  struct spi_ioc_transfer t;
  memset(&t, 0, sizeof(t));
  t.tx_buf = (unsigned long)buf;
  t.len = len;
  t.speed_hz = o->speed;
  t.delay_usecs = o->delay;
  t.bits_per_word = o->bits;
  return ioctl(fd, SPI_IOC_MESSAGE(1), &t);
}

static int pattern(int fd, const opts_t *o, char *text, int cols) {
  uint8_t def[32];
  for (size_t i = 0; i < sizeof(def); i++) { /* walking bits, then a ramp */
    def[i] = i < 8 ? 1u << i : i < 16 ? (uint8_t)~(1u << (i - 8)) : (uint8_t)(i * 0x11);
  }
  const uint8_t *buf = text ? (uint8_t *)text : def;
  size_t len = text ? unescape(text) : sizeof(def);
  if (transfer(fd, o, buf, len) < 0) {
    return failed("can't send spi message");
  }
  if (o->verbose) {
    dump(buf, len, cols);
  }
  printf("%u bytes sent\n", (unsigned)len);
  return 0;
}

static int measure(int fd, const opts_t *o, size_t size, int count) {
  uint8_t *buf = calloc(1, size);
  if (!buf) {
    return failed("no memory");
  }
  unsigned t0 = sys_millis();
  for (int i = 0; i < count; i++) {
    if (transfer(fd, o, buf, size) < 0) {
      free(buf);
      return failed("can't send spi message");
    }
  }
  unsigned ms = sys_millis() - t0;
  free(buf);
  printf("%d x %u bytes in %u ms\n", count, (unsigned)size, ms);
  if (ms > 0) {
    printf("rate: %u kbps\n", (unsigned)((uint64_t)size * count * 8 / ms));
  }
  return 0;
}

/* ---- color bars ---------------------------------------------------------- */

static bool panel(int fd, uint8_t cmd, const void *data, size_t len) {
  uint8_t dc = 0;
  if (ioctl(fd, SPI_IOC_WR_DC, &dc) < 0 || write(fd, &cmd, 1) != 1) {
    return false;
  }
  dc = 1;
  return ioctl(fd, SPI_IOC_WR_DC, &dc) == 0 && write(fd, data, len) == (ssize_t)len;
}

static int bars(int fd, macjr_tty_t *tty) {
  static const uint16_t colors[8] = {0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000};
  const size_t size = PANEL_W * PANEL_H * 2;
  uint8_t *px = malloc(size);
  if (!px) {
    return failed("no memory");
  }
  for (int i = 0; i < PANEL_W * PANEL_H; i++) {
    uint16_t c = colors[i % PANEL_W * 8 / PANEL_W];
    px[2 * i] = c >> 8; /* the panel takes the high byte first */
    px[2 * i + 1] = c & 0xff;
  }
  const uint8_t x[] = {0, 0, (PANEL_W - 1) >> 8, (PANEL_W - 1) & 0xff};
  const uint8_t y[] = {0, 0, (PANEL_H - 1) >> 8, (PANEL_H - 1) & 0xff};
  macjr_hal_display_t *d = macjr_tty_display(tty); /* NULL on a remote terminal */
  if (!d) {
    printf("color bars on the board's display; any key ends\n");
  }
  bool ok = panel(fd, CASET, x, sizeof(x)) && panel(fd, RASET, y, sizeof(y)) && panel(fd, RAMWR, px, size);
  int err = errno;
  free(px);
  if (ok) {
    sys_getkey();
  }
  /* The console doesn't know about the bars: put back what it had drawn. */
  uint8_t *rgb = d && d->read_rgb888 && d->blit_rgb888 ? malloc((size_t)d->width_px * d->height_px * 3) : NULL;
  if (rgb) {
    d->read_rgb888(d, rgb);
    d->begin_frame(d);
    d->blit_rgb888(d, 0, 0, d->width_px, d->height_px, rgb);
    d->end_frame(d);
    free(rgb);
  }
  errno = err;
  return ok ? 0 : failed("can't draw");
}

/* ---- options ------------------------------------------------------------- */

static int usage(void) {
  printf("usage: spidev_test [-D dev] [-s hz]\n"
         "  [-d us] [-b bits] [-HOLCN3l] [-v]\n"
         "  [-p data] [-S size -I count] [-T] [-w]\n");
  return 2;
}

static int run(const opts_t *o, char *text, size_t size, int count, bool test_card, macjr_tty_t *tty) {
  int fd = open(o->dev, O_RDWR);
  if (fd < 0) {
    return failed(o->dev);
  }
  uint32_t mode = o->mode, speed = o->speed;
  uint8_t bits = o->bits;
  int ret;
  if (ioctl(fd, SPI_IOC_WR_MODE32, &mode) < 0 || ioctl(fd, SPI_IOC_RD_MODE32, &mode) < 0) {
    ret = failed("can't set spi mode");
  } else if (ioctl(fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 || ioctl(fd, SPI_IOC_RD_BITS_PER_WORD, &bits) < 0) {
    ret = failed("can't set bits per word");
  } else if (ioctl(fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed) < 0 || ioctl(fd, SPI_IOC_RD_MAX_SPEED_HZ, &speed) < 0) {
    ret = failed("can't set max speed");
  } else if (test_card) {
    ret = bars(fd, tty);
  } else {
    printf("spi mode: 0x%x\n", (unsigned)mode);
    printf("bits per word: %u\n", bits);
    printf("max speed: %u Hz (%u kHz)\n", (unsigned)speed, (unsigned)(speed / 1000));
    ret = count > 0 ? measure(fd, o, size, count) : pattern(fd, o, text, macjr_tty_cols(tty));
  }
  close(fd);
  return ret;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  opts_t o = {.dev = "/dev/spi", .bits = 8};
  char *text = NULL;
  unsigned long size = 0, count = 0;
  bool test_card = false, wait = false;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (a[0] != '-' || !a[1]) {
      return usage();
    }
    if (strchr("DsdbpSI", a[1])) { /* with a value: the next argument */
      if (a[2] || i + 1 >= argc) {
        return usage();
      }
      char *v = argv[++i], *end = v;
      unsigned long n = a[1] == 'D' || a[1] == 'p' ? 0 : strtoul(v, &end, 0);
      if (a[1] != 'D' && a[1] != 'p' && (end == v || *end)) {
        return usage();
      }
      switch (a[1]) {
      case 'D': o.dev = v; break;
      case 'p': text = v; break;
      case 's': o.speed = n; break;
      case 'd': o.delay = n > 0xffff ? 0xffff : n; break;
      case 'b': o.bits = n > 0xff ? 0xff : n; break;
      case 'S': size = n; break;
      default: count = n; break;
      }
      continue;
    }
    for (const char *f = a + 1; *f; f++) {
      switch (*f) {
      case 'H': o.mode |= SPI_CPHA; break;
      case 'O': o.mode |= SPI_CPOL; break;
      case 'L': o.mode |= SPI_LSB_FIRST; break;
      case 'C': o.mode |= SPI_CS_HIGH; break;
      case 'N': o.mode |= SPI_NO_CS; break;
      case '3': o.mode |= SPI_3WIRE; break;
      case 'l': o.mode |= SPI_LOOP; break;
      case 'v': o.verbose = true; break;
      case 'T': test_card = true; break;
      case 'w': wait = true; break;
      default: return usage();
      }
    }
  }
  if ((size > 0) != (count > 0) || size > MAX_SIZE || count > 100000) {
    return usage(); /* -S and -I go together */
  }
  if (o.speed == 0) {
    o.speed = test_card ? 40000000 : 500000;
  }
  int status = run(&o, text, size, (int)count, test_card, tty);
  if (wait && !(test_card && status == 0)) {
    printf("\x1b[90many key\x1b[0m");
    sys_getkey();
  }
  return status;
}
