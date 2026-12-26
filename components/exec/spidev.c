/*
 * /dev/spi: the display's SPI bus, SCK 47 and MOSI 21, as Linux's spidev
 * (hwdev.h).
 *
 * A message goes out between two frames of the console, under the
 * display's CS (GPIO 1) unless SPI_NO_CS is set: then a program can select
 * another chip on the bus with a GPIO of its own. The bus has no MISO
 * line, so read() and rx_buf fail with EINVAL, as on a Linux controller
 * that can't receive.
 *
 * The panel does what it is sent: the console doesn't know, and draws on.
 * What a program changed there (rotation, inversion) stays until it
 * changes it back or the board restarts.
 */
#include "hwdev.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "devfs.h"
#include "display_hal.h"
#include "esp_vfs.h"
#include "freertos/FreeRTOS.h"

#define DEV_FDS    8
#define MODE_BITS  (SPI_CPHA | SPI_CPOL | SPI_LSB_FIRST | SPI_NO_CS)
#define MIN_HZ     10000
_Static_assert(sizeof(struct spi_ioc_transfer) == 32, "spi_ioc_transfer is not Linux's");

typedef struct {
  bool used;
  bool dc;
  uint8_t mode;
  uint32_t hz;
} spi_fd_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static spi_fd_t s_fds[DEV_FDS];

static int fail(int err) {
  errno = err;
  return -1;
}

static spi_fd_t *fd_get(int fd) {
  if (fd >= 0 && fd < DEV_FDS && s_fds[fd].used) {
    return &s_fds[fd];
  }
  errno = EBADF;
  return NULL;
}

static int dev_open(void *ctx, const char *path, int flags, int mode) {
  (void)ctx;
  (void)flags;
  (void)mode;
  if (path[0] && strcmp(path, "/") != 0) {
    return fail(ENOENT);
  }
  taskENTER_CRITICAL(&s_mux);
  for (int fd = 0; fd < DEV_FDS; fd++) {
    if (!s_fds[fd].used) {
      s_fds[fd] = (spi_fd_t){.used = true, .dc = true, .mode = SPI_MODE_0, .hz = LCD_SPI_MAX_HZ};
      taskEXIT_CRITICAL(&s_mux);
      return fd;
    }
  }
  taskEXIT_CRITICAL(&s_mux);
  return fail(ENFILE);
}

static int dev_close(void *ctx, int fd) {
  (void)ctx;
  spi_fd_t *f = fd_get(fd);
  if (!f) {
    return -1;
  }
  f->used = false;
  return 0;
}

static int send(const spi_fd_t *f, const lcd_raw_xfer_t *x, size_t n) {
  const lcd_raw_cfg_t cfg = {
    .mode = f->mode & SPI_MODE_3,
    .lsb_first = (f->mode & SPI_LSB_FIRST) != 0,
    .no_cs = (f->mode & SPI_NO_CS) != 0,
    .dc = f->dc,
  };
  esp_err_t err = display_hal_raw_transfer(&cfg, x, n);
  return err == ESP_OK ? 0 : fail(err == ESP_ERR_NO_MEM ? ENOMEM : EIO);
}

static ssize_t dev_write(void *ctx, int fd, const void *buf, size_t size) {
  (void)ctx;
  spi_fd_t *f = fd_get(fd);
  if (!f) {
    return -1;
  }
  const lcd_raw_xfer_t x = {.tx = buf, .len = size, .hz = f->hz};
  return size == 0 ? 0 : send(f, &x, 1) == 0 ? (ssize_t)size : -1;
}

static ssize_t dev_read(void *ctx, int fd, void *dst, size_t size) {
  (void)ctx;
  (void)dst;
  (void)size;
  return fd_get(fd) ? fail(EINVAL) : -1;
}

static int message(const spi_fd_t *f, const struct spi_ioc_transfer *t, size_t n) {
  lcd_raw_xfer_t *x = calloc(n, sizeof(*x));
  if (!x) {
    return fail(ENOMEM);
  }
  size_t total = 0;
  int ret = 0;
  for (size_t i = 0; i < n && ret == 0; i++) {
    uint32_t hz = t[i].speed_hz ? t[i].speed_hz : f->hz;
    if (t[i].rx_buf || (t[i].bits_per_word != 0 && t[i].bits_per_word != 8) || t[i].tx_nbits > 1 || hz < MIN_HZ) {
      ret = fail(EINVAL);
    }
    x[i] = (lcd_raw_xfer_t){
      .tx = (const void *)(uintptr_t)t[i].tx_buf,
      .len = t[i].len,
      .hz = hz < LCD_SPI_MAX_HZ ? hz : LCD_SPI_MAX_HZ,
      .delay_us = t[i].delay_usecs,
      .cs_change = t[i].cs_change != 0,
    };
    total += t[i].len;
  }
  if (ret == 0) {
    ret = send(f, x, n);
  }
  free(x);
  return ret == 0 ? (int)total : -1;
}

static int set_mode(spi_fd_t *f, uint32_t mode) {
  if (mode & ~MODE_BITS) {
    return fail(EINVAL);
  }
  f->mode = (uint8_t)mode;
  return 0;
}

static int dev_ioctl(void *ctx, int fd, int cmd, va_list args) {
  (void)ctx;
  spi_fd_t *f = fd_get(fd);
  if (!f) {
    return -1;
  }
  void *arg = va_arg(args, void *);
  const unsigned req = (unsigned)cmd;
  if (_IOC_TYPE(req) != SPI_IOC_MAGIC) {
    return fail(ENOTTY);
  }
  if (!arg) {
    return fail(EFAULT);
  }
  uint8_t *b = arg;
  uint32_t *w = arg;
  switch (req) {
  case SPI_IOC_RD_MODE:
    *b = f->mode;
    return 0;
  case SPI_IOC_RD_MODE32:
    *w = f->mode;
    return 0;
  case SPI_IOC_WR_MODE:
    return set_mode(f, *b);
  case SPI_IOC_WR_MODE32:
    return set_mode(f, *w);
  case SPI_IOC_RD_LSB_FIRST:
    *b = (f->mode & SPI_LSB_FIRST) != 0;
    return 0;
  case SPI_IOC_WR_LSB_FIRST:
    return set_mode(f, *b ? f->mode | SPI_LSB_FIRST : f->mode & ~SPI_LSB_FIRST);
  case SPI_IOC_RD_BITS_PER_WORD:
    *b = 8;
    return 0;
  case SPI_IOC_WR_BITS_PER_WORD:
    return *b == 0 || *b == 8 ? 0 : fail(EINVAL);
  case SPI_IOC_RD_MAX_SPEED_HZ:
    *w = f->hz;
    return 0;
  case SPI_IOC_WR_MAX_SPEED_HZ:
    if (*w < MIN_HZ) {
      return fail(EINVAL);
    }
    f->hz = *w < LCD_SPI_MAX_HZ ? *w : LCD_SPI_MAX_HZ;
    return 0;
  case SPI_IOC_RD_DC:
    *b = f->dc;
    return 0;
  case SPI_IOC_WR_DC:
    f->dc = *b != 0;
    return 0;
  default:
    break;
  }
  if (_IOC_NR(req) != 0 || _IOC_DIR(req) != _IOC_WRITE) {
    return fail(ENOTTY);
  }
  size_t size = _IOC_SIZE(req);
  if (size % sizeof(struct spi_ioc_transfer) != 0) {
    return fail(EINVAL);
  }
  return size == 0 ? 0 : message(f, arg, size / sizeof(struct spi_ioc_transfer));
}

static int dev_fcntl(void *ctx, int fd, int cmd, int arg) {
  (void)ctx;
  (void)arg;
  if (!fd_get(fd)) {
    return -1;
  }
  return cmd == F_GETFL ? O_RDWR : cmd == F_SETFL ? 0 : fail(EINVAL);
}

static int dev_fstat(void *ctx, int fd, struct stat *st) {
  (void)ctx;
  if (!fd_get(fd)) {
    return -1;
  }
  memset(st, 0, sizeof(*st));
  st->st_mode = S_IFCHR | 0666;
  st->st_rdev = (dev_t)SPI_RDEV;
  return 0;
}

static const esp_vfs_fs_ops_t s_dev_ops = {
  .open_p = dev_open,
  .close_p = dev_close,
  .read_p = dev_read,
  .write_p = dev_write,
  .ioctl_p = dev_ioctl,
  .fcntl_p = dev_fcntl,
  .fstat_p = dev_fstat,
};

esp_err_t spidev_init(void) {
  esp_err_t err = esp_vfs_register_fs(SPI_DEV, &s_dev_ops, ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_STATIC, NULL);
  if (err == ESP_OK) {
    devfs_add("spi", false);
  }
  return err;
}
