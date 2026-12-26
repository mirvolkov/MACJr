#ifndef _LINUX_I2C_H
#define _LINUX_I2C_H

#include <linux/types.h>

/* One message of an I2C_RDWR transfer */
struct i2c_msg {
  __u16 addr;  /* 7 bits, not shifted */
  __u16 flags;
  __u16 len;
  __u8 *buf;
};
#define I2C_M_RD  0x0001 /* read; else write */
#define I2C_M_TEN 0x0010 /* a 10-bit address: not supported */

/* What the bus can do (I2C_FUNCS) */
#define I2C_FUNC_I2C                    0x00000001
#define I2C_FUNC_10BIT_ADDR             0x00000002
#define I2C_FUNC_SMBUS_QUICK            0x00010000
#define I2C_FUNC_SMBUS_READ_BYTE        0x00020000
#define I2C_FUNC_SMBUS_WRITE_BYTE       0x00040000
#define I2C_FUNC_SMBUS_READ_BYTE_DATA   0x00080000
#define I2C_FUNC_SMBUS_WRITE_BYTE_DATA  0x00100000
#define I2C_FUNC_SMBUS_READ_WORD_DATA   0x00200000
#define I2C_FUNC_SMBUS_WRITE_WORD_DATA  0x00400000
#define I2C_FUNC_SMBUS_PROC_CALL        0x00800000
#define I2C_FUNC_SMBUS_READ_BLOCK_DATA  0x01000000
#define I2C_FUNC_SMBUS_WRITE_BLOCK_DATA 0x02000000
#define I2C_FUNC_SMBUS_READ_I2C_BLOCK   0x04000000
#define I2C_FUNC_SMBUS_WRITE_I2C_BLOCK  0x08000000

/* SMBus transfers (I2C_SMBUS); <i2c/smbus.h> has functions for them */
#define I2C_SMBUS_BLOCK_MAX 32
union i2c_smbus_data {
  __u8 byte;
  __u16 word;
  __u8 block[I2C_SMBUS_BLOCK_MAX + 2]; /* block[0] is the length */
};
#define I2C_SMBUS_READ  1
#define I2C_SMBUS_WRITE 0

#define I2C_SMBUS_QUICK          0
#define I2C_SMBUS_BYTE           1
#define I2C_SMBUS_BYTE_DATA      2
#define I2C_SMBUS_WORD_DATA      3
#define I2C_SMBUS_PROC_CALL      4
#define I2C_SMBUS_BLOCK_DATA     5
#define I2C_SMBUS_I2C_BLOCK_DATA 8

#endif
