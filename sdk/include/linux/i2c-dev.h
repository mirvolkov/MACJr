#ifndef _LINUX_I2C_DEV_H
#define _LINUX_I2C_DEV_H

#include <linux/i2c.h>
#include <linux/types.h>

/* ioctl requests of /dev/i2c */
#define I2C_RETRIES     0x0701 /* tries after a chip doesn't answer */
#define I2C_TIMEOUT     0x0702 /* in units of 10 ms */
#define I2C_SLAVE       0x0703 /* the address read() and write() use; EBUSY if the firmware runs that chip */
#define I2C_TENBIT      0x0704 /* 0 only: 7-bit addresses */
#define I2C_FUNCS       0x0705 /* unsigned long *: I2C_FUNC_* */
#define I2C_SLAVE_FORCE 0x0706 /* the same as I2C_SLAVE, without the EBUSY */
#define I2C_RDWR        0x0707 /* struct i2c_rdwr_ioctl_data *: messages with a repeated start between; a read only as the last */
#define I2C_PEC         0x0708 /* 0 only: no packet error checking */
#define I2C_SMBUS       0x0720 /* struct i2c_smbus_ioctl_data * */

struct i2c_smbus_ioctl_data {
  __u8 read_write;
  __u8 command;
  __u32 size;
  union i2c_smbus_data *data;
};

struct i2c_rdwr_ioctl_data {
  struct i2c_msg *msgs;
  __u32 nmsgs;
};
#define I2C_RDWR_IOCTL_MAX_MSGS 42

#endif
