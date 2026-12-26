/*
 * /dev/i2c: the board's I2C bus, SDA 8 and SCL 9 (i2c_bus.h), which goes
 * to the external port, as Linux's i2c-dev (hwdev.h).
 *
 * The keyboard's chip and the Si5351 hang on the same bus. ESP-IDF's
 * driver takes turns between them and us, a whole transfer at a time.
 * I2C_SLAVE refuses a chip a firmware driver runs (EBUSY);
 * I2C_SLAVE_FORCE and I2C_RDWR don't, as on Linux: writing to the
 * keyboard's chip can leave the board without keys until a restart.
 *
 * An I2C_RDWR transfer is writes and at most one read, the last; as many
 * as fit the hardware's command list (2 messages of any length, 3 with a
 * read of one byte). Others fail with EOPNOTSUPP before anything is sent.
 *
 * The clock is 100 kHz, which every chip and a longer cable take. A chip
 * that doesn't answer is ENXIO, a stuck bus ETIMEDOUT.
 */
#include "hwdev.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "devfs.h"
#include "esp_vfs.h"
#include "freertos/FreeRTOS.h"
#include "i2c_bus.h"

#define DEV_FDS     8
#define BUS_HZ      100000
#define TIMEOUT_MS  1000
#define PROBE_MS    50
#define MAX_LEN     8192 /* of one message, as Linux */
#define MAX_OPS     8    /* the hardware's command list */

#define FUNCS (I2C_FUNC_I2C | I2C_FUNC_SMBUS_QUICK | I2C_FUNC_SMBUS_READ_BYTE | I2C_FUNC_SMBUS_WRITE_BYTE | \
               I2C_FUNC_SMBUS_READ_BYTE_DATA | I2C_FUNC_SMBUS_WRITE_BYTE_DATA | \
               I2C_FUNC_SMBUS_READ_WORD_DATA | I2C_FUNC_SMBUS_WRITE_WORD_DATA | \
               I2C_FUNC_SMBUS_PROC_CALL | I2C_FUNC_SMBUS_WRITE_BLOCK_DATA | \
               I2C_FUNC_SMBUS_READ_I2C_BLOCK | I2C_FUNC_SMBUS_WRITE_I2C_BLOCK)

typedef struct {
  bool used;
  uint8_t addr;
  uint8_t retries;
  int timeout_ms;
} i2c_fd_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static i2c_fd_t s_fds[DEV_FDS];
static i2c_master_bus_handle_t s_bus;

static int fail(int err) {
  errno = err;
  return -1;
}

static i2c_fd_t *fd_get(int fd) {
  if (fd >= 0 && fd < DEV_FDS && s_fds[fd].used) {
    return &s_fds[fd];
  }
  errno = EBADF;
  return NULL;
}

/* ---- transfers ----------------------------------------------------------- */

/* Any messages, with a repeated start between: the driver's command list. */
static esp_err_t transfer_list(i2c_master_dev_handle_t dev, const struct i2c_msg *m, size_t n, int timeout_ms) {
  i2c_operation_job_t ops[MAX_OPS];
  uint8_t *out[MAX_OPS] = {0}; /* address byte and data of each message */
  size_t count = 0;
  esp_err_t err = ESP_OK;
  for (size_t i = 0; i < n && err == ESP_OK; i++) {
    bool rd = (m[i].flags & I2C_M_RD) != 0;
    size_t need = !rd ? 2 : m[i].len > 1 ? 4 : 3;
    if (count + need + 1 > MAX_OPS) { /* + the stop */
      err = ESP_ERR_NOT_SUPPORTED;
      break;
    }
    size_t body = rd ? 0 : m[i].len;
    out[i] = malloc(1 + body);
    if (!out[i]) {
      err = ESP_ERR_NO_MEM;
      break;
    }
    out[i][0] = (uint8_t)(m[i].addr << 1 | rd);
    if (body > 0) {
      memcpy(out[i] + 1, m[i].buf, body);
    }
    ops[count++] = (i2c_operation_job_t){.command = I2C_MASTER_CMD_START};
    ops[count++] = (i2c_operation_job_t){
      .command = I2C_MASTER_CMD_WRITE,
      .write = {.ack_check = true, .data = out[i], .total_bytes = 1 + body},
    };
    if (rd && m[i].len > 1) {
      ops[count++] = (i2c_operation_job_t){
        .command = I2C_MASTER_CMD_READ,
        .read = {.ack_value = I2C_ACK_VAL, .data = m[i].buf, .total_bytes = m[i].len - 1},
      };
    }
    if (rd) {
      ops[count++] = (i2c_operation_job_t){
        .command = I2C_MASTER_CMD_READ,
        .read = {.ack_value = I2C_NACK_VAL, .data = m[i].buf + m[i].len - 1, .total_bytes = 1},
      };
    }
  }
  if (err == ESP_OK) {
    ops[count++] = (i2c_operation_job_t){.command = I2C_MASTER_CMD_STOP};
    err = i2c_master_execute_defined_operations(dev, ops, count, timeout_ms);
  }
  for (size_t i = 0; i < MAX_OPS; i++) {
    free(out[i]);
  }
  return err;
}

static esp_err_t transfer_once(const struct i2c_msg *m, size_t n, int timeout_ms) {
  const bool wr_rd =
    n == 2 && !(m[0].flags & I2C_M_RD) && (m[1].flags & I2C_M_RD) && m[0].addr == m[1].addr && m[0].len > 0;
  if (n == 1 && m[0].len == 0) { /* only the address: is it there? */
    esp_err_t err = i2c_master_probe(s_bus, m[0].addr, PROBE_MS);
    return err == ESP_ERR_NOT_FOUND ? ESP_ERR_INVALID_RESPONSE : err;
  }
  i2c_device_config_t cfg = {
    .dev_addr_length = I2C_ADDR_BIT_LEN_7,
    .device_address = n == 1 || wr_rd ? m[0].addr : I2C_DEVICE_ADDRESS_NOT_USED,
    .scl_speed_hz = BUS_HZ,
  };
  i2c_master_dev_handle_t dev;
  esp_err_t err = i2c_master_bus_add_device(s_bus, &cfg, &dev);
  if (err != ESP_OK) {
    return err;
  }
  if (wr_rd) {
    err = i2c_master_transmit_receive(dev, m[0].buf, m[0].len, m[1].buf, m[1].len, timeout_ms);
  } else if (n > 1) {
    err = transfer_list(dev, m, n, timeout_ms);
  } else if (m[0].flags & I2C_M_RD) {
    err = i2c_master_receive(dev, m[0].buf, m[0].len, timeout_ms);
  } else {
    err = i2c_master_transmit(dev, m[0].buf, m[0].len, timeout_ms);
  }
  i2c_master_bus_rm_device(dev);
  return err;
}

/* 0, or -1 with errno */
static int transfer(const i2c_fd_t *f, const struct i2c_msg *m, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (m[i].flags & ~I2C_M_RD) {
      return fail(EOPNOTSUPP);
    }
    if (m[i].addr > 0x7f || m[i].len > MAX_LEN || (m[i].len > 0 && !m[i].buf)) {
      return fail(EINVAL);
    }
    if (m[i].len == 0 && (n > 1 || (m[i].flags & I2C_M_RD))) {
      return fail(EOPNOTSUPP); /* the hardware has no empty read */
    }
    if ((m[i].flags & I2C_M_RD) && i + 1 < n) {
      return fail(EOPNOTSUPP); /* ESP-IDF's driver often fails on what comes after a read */
    }
  }
  esp_err_t err;
  int tries = 0;
  do {
    err = transfer_once(m, n, f->timeout_ms);
  } while (err == ESP_ERR_INVALID_RESPONSE && tries++ < f->retries);
  switch (err) {
  case ESP_OK:
    return 0;
  case ESP_ERR_NO_MEM:
    return fail(ENOMEM);
  case ESP_ERR_NOT_SUPPORTED:
    return fail(EOPNOTSUPP);
  case ESP_ERR_TIMEOUT:
    return fail(ETIMEDOUT);
  case ESP_ERR_INVALID_RESPONSE: /* not acknowledged */
  case ESP_ERR_INVALID_STATE:
    return fail(ENXIO);
  default:
    return fail(EIO);
  }
}

/* ---- SMBus --------------------------------------------------------------- */

static int smbus(const i2c_fd_t *f, const struct i2c_smbus_ioctl_data *a) {
  const bool rd = a->read_write == I2C_SMBUS_READ;
  union i2c_smbus_data *d = a->data;
  uint8_t out[2 + I2C_SMBUS_BLOCK_MAX] = {a->command};
  uint8_t in[I2C_SMBUS_BLOCK_MAX];
  size_t n_out = 1, n_in = 0;

  if (!d && a->size != I2C_SMBUS_QUICK && !(a->size == I2C_SMBUS_BYTE && !rd)) {
    return fail(EINVAL);
  }
  switch (a->size) {
  case I2C_SMBUS_QUICK:
    n_out = 0;
    if (rd) {
      return fail(EOPNOTSUPP);
    }
    break;
  case I2C_SMBUS_BYTE:
    n_out = rd ? 0 : 1;
    n_in = rd ? 1 : 0;
    break;
  case I2C_SMBUS_BYTE_DATA:
    if (rd) {
      n_in = 1;
    } else {
      out[n_out++] = d->byte;
    }
    break;
  case I2C_SMBUS_PROC_CALL:
  case I2C_SMBUS_WORD_DATA:
    if (!rd || a->size == I2C_SMBUS_PROC_CALL) {
      out[n_out++] = d->word & 0xff;
      out[n_out++] = d->word >> 8;
    }
    if (rd || a->size == I2C_SMBUS_PROC_CALL) {
      n_in = 2;
    }
    break;
  case I2C_SMBUS_BLOCK_DATA:
  case I2C_SMBUS_I2C_BLOCK_DATA:
    if (d->block[0] == 0 || d->block[0] > I2C_SMBUS_BLOCK_MAX) {
      return fail(EINVAL);
    }
    if (!rd) {
      if (a->size == I2C_SMBUS_BLOCK_DATA) {
        out[n_out++] = d->block[0];
      }
      memcpy(out + n_out, d->block + 1, d->block[0]);
      n_out += d->block[0];
    } else if (a->size == I2C_SMBUS_I2C_BLOCK_DATA) {
      n_in = d->block[0];
    } else {
      return fail(EOPNOTSUPP); /* the chip gives the length: the driver must know it before */
    }
    break;
  default:
    return fail(EOPNOTSUPP);
  }

  struct i2c_msg m[2];
  size_t n = 0;
  if (n_out > 0 || n_in == 0) {
    m[n++] = (struct i2c_msg){.addr = f->addr, .len = (uint16_t)n_out, .buf = out};
  }
  if (n_in > 0) {
    m[n++] = (struct i2c_msg){.addr = f->addr, .flags = I2C_M_RD, .len = (uint16_t)n_in, .buf = in};
  }
  if (transfer(f, m, n) != 0) {
    return -1;
  }
  if (a->size == I2C_SMBUS_I2C_BLOCK_DATA && rd) {
    memcpy(d->block + 1, in, n_in);
  } else if (n_in == 2) {
    d->word = (uint16_t)(in[0] | in[1] << 8);
  } else if (n_in == 1) {
    d->byte = in[0];
  }
  return 0;
}

/* ---- the device ---------------------------------------------------------- */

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
      s_fds[fd] = (i2c_fd_t){.used = true, .timeout_ms = TIMEOUT_MS};
      taskEXIT_CRITICAL(&s_mux);
      return fd;
    }
  }
  taskEXIT_CRITICAL(&s_mux);
  return fail(ENFILE);
}

static int dev_close(void *ctx, int fd) {
  (void)ctx;
  i2c_fd_t *f = fd_get(fd);
  if (!f) {
    return -1;
  }
  f->used = false;
  return 0;
}

static ssize_t rdwr(int fd, void *buf, size_t size, uint16_t flags) {
  i2c_fd_t *f = fd_get(fd);
  if (!f) {
    return -1;
  }
  if (size > MAX_LEN) {
    size = MAX_LEN;
  }
  struct i2c_msg m = {.addr = f->addr, .flags = flags, .len = (uint16_t)size, .buf = buf};
  return transfer(f, &m, 1) == 0 ? (ssize_t)size : -1;
}

static ssize_t dev_read(void *ctx, int fd, void *dst, size_t size) {
  (void)ctx;
  return rdwr(fd, dst, size, I2C_M_RD);
}

static ssize_t dev_write(void *ctx, int fd, const void *buf, size_t size) {
  (void)ctx;
  return rdwr(fd, (void *)buf, size, 0);
}

static int dev_ioctl(void *ctx, int fd, int cmd, va_list args) {
  (void)ctx;
  i2c_fd_t *f = fd_get(fd);
  if (!f) {
    return -1;
  }
  void *arg = va_arg(args, void *);
  const unsigned long val = (unsigned long)(uintptr_t)arg;
  switch (cmd) {
  case I2C_SLAVE:
  case I2C_SLAVE_FORCE:
    if (val > 0x7f) {
      return fail(EINVAL);
    }
    if (cmd == I2C_SLAVE && i2c_bus_claimed((uint8_t)val)) {
      return fail(EBUSY);
    }
    f->addr = (uint8_t)val;
    return 0;
  case I2C_TENBIT:
  case I2C_PEC:
    return val == 0 ? 0 : fail(EINVAL);
  case I2C_RETRIES:
    f->retries = val > 10 ? 10 : (uint8_t)val;
    return 0;
  case I2C_TIMEOUT:
    if (val == 0 || val > 1000) {
      return fail(EINVAL);
    }
    f->timeout_ms = (int)val * 10;
    return 0;
  case I2C_FUNCS:
    if (!arg) {
      return fail(EFAULT);
    }
    *(unsigned long *)arg = FUNCS;
    return 0;
  case I2C_RDWR: {
    const struct i2c_rdwr_ioctl_data *d = arg;
    if (!d || !d->msgs) {
      return fail(EFAULT);
    }
    if (d->nmsgs == 0 || d->nmsgs > I2C_RDWR_IOCTL_MAX_MSGS) {
      return fail(EINVAL);
    }
    return transfer(f, d->msgs, d->nmsgs) == 0 ? (int)d->nmsgs : -1;
  }
  case I2C_SMBUS:
    return arg ? smbus(f, arg) : fail(EFAULT);
  default:
    return fail(ENOTTY);
  }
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
  st->st_rdev = I2C_RDEV;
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

esp_err_t i2cdev_init(void) {
  esp_err_t err = i2c_bus_get(&s_bus);
  if (err == ESP_OK) {
    err = esp_vfs_register_fs(I2C_DEV, &s_dev_ops, ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_STATIC, NULL);
  }
  if (err == ESP_OK) {
    devfs_add("i2c", false);
  }
  return err;
}
