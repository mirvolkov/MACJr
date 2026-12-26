#ifndef _I2C_SMBUS_H
#define _I2C_SMBUS_H

/*
 * The SMBus calls of Linux's libi2c, over ioctl(I2C_SMBUS): set the
 * chip's address with ioctl(fd, I2C_SLAVE, addr) first. They give the
 * value read (0 for a write), or -1 with errno set.
 */
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <string.h>
#include <sys/ioctl.h>

static inline __s32 i2c_smbus_access(int fd, char rw, __u8 command, int size, union i2c_smbus_data *data) {
  struct i2c_smbus_ioctl_data args;
  args.read_write = (__u8)rw;
  args.command = command;
  args.size = (__u32)size;
  args.data = data;
  return ioctl(fd, I2C_SMBUS, &args);
}

static inline __s32 i2c_smbus_write_quick(int fd, __u8 value) {
  return i2c_smbus_access(fd, (char)value, 0, I2C_SMBUS_QUICK, NULL);
}

static inline __s32 i2c_smbus_read_byte(int fd) {
  union i2c_smbus_data d;
  return i2c_smbus_access(fd, I2C_SMBUS_READ, 0, I2C_SMBUS_BYTE, &d) < 0 ? -1 : d.byte;
}

static inline __s32 i2c_smbus_write_byte(int fd, __u8 value) {
  return i2c_smbus_access(fd, I2C_SMBUS_WRITE, value, I2C_SMBUS_BYTE, NULL);
}

static inline __s32 i2c_smbus_read_byte_data(int fd, __u8 command) {
  union i2c_smbus_data d;
  return i2c_smbus_access(fd, I2C_SMBUS_READ, command, I2C_SMBUS_BYTE_DATA, &d) < 0 ? -1 : d.byte;
}

static inline __s32 i2c_smbus_write_byte_data(int fd, __u8 command, __u8 value) {
  union i2c_smbus_data d;
  d.byte = value;
  return i2c_smbus_access(fd, I2C_SMBUS_WRITE, command, I2C_SMBUS_BYTE_DATA, &d);
}

static inline __s32 i2c_smbus_read_word_data(int fd, __u8 command) {
  union i2c_smbus_data d;
  return i2c_smbus_access(fd, I2C_SMBUS_READ, command, I2C_SMBUS_WORD_DATA, &d) < 0 ? -1 : d.word;
}

static inline __s32 i2c_smbus_write_word_data(int fd, __u8 command, __u16 value) {
  union i2c_smbus_data d;
  d.word = value;
  return i2c_smbus_access(fd, I2C_SMBUS_WRITE, command, I2C_SMBUS_WORD_DATA, &d);
}

static inline __s32 i2c_smbus_process_call(int fd, __u8 command, __u16 value) {
  union i2c_smbus_data d;
  d.word = value;
  return i2c_smbus_access(fd, I2C_SMBUS_WRITE, command, I2C_SMBUS_PROC_CALL, &d) < 0 ? -1 : d.word;
}

static inline __s32 i2c_smbus_write_block_data(int fd, __u8 command, __u8 length, const __u8 *values) {
  union i2c_smbus_data d;
  if (length > I2C_SMBUS_BLOCK_MAX) {
    length = I2C_SMBUS_BLOCK_MAX;
  }
  d.block[0] = length;
  memcpy(d.block + 1, values, length);
  return i2c_smbus_access(fd, I2C_SMBUS_WRITE, command, I2C_SMBUS_BLOCK_DATA, &d);
}

/* `length` registers from `command` on; gives how many */
static inline __s32 i2c_smbus_read_i2c_block_data(int fd, __u8 command, __u8 length, __u8 *values) {
  union i2c_smbus_data d;
  if (length > I2C_SMBUS_BLOCK_MAX) {
    length = I2C_SMBUS_BLOCK_MAX;
  }
  d.block[0] = length;
  if (i2c_smbus_access(fd, I2C_SMBUS_READ, command, I2C_SMBUS_I2C_BLOCK_DATA, &d) < 0) {
    return -1;
  }
  memcpy(values, d.block + 1, d.block[0]);
  return d.block[0];
}

static inline __s32 i2c_smbus_write_i2c_block_data(int fd, __u8 command, __u8 length, const __u8 *values) {
  union i2c_smbus_data d;
  if (length > I2C_SMBUS_BLOCK_MAX) {
    length = I2C_SMBUS_BLOCK_MAX;
  }
  d.block[0] = length;
  memcpy(d.block + 1, values, length);
  return i2c_smbus_access(fd, I2C_SMBUS_WRITE, command, I2C_SMBUS_I2C_BLOCK_DATA, &d);
}

#endif
