#ifndef _LINUX_SPI_SPIDEV_H
#define _LINUX_SPI_SPIDEV_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Mode bits */
#define SPI_CPHA      0x01
#define SPI_CPOL      0x02
#define SPI_MODE_0    0
#define SPI_MODE_1    SPI_CPHA
#define SPI_MODE_2    SPI_CPOL
#define SPI_MODE_3    (SPI_CPOL | SPI_CPHA)
#define SPI_CS_HIGH   0x04 /* not supported */
#define SPI_LSB_FIRST 0x08
#define SPI_3WIRE     0x10 /* not supported */
#define SPI_LOOP      0x20 /* not supported */
#define SPI_NO_CS     0x40 /* leave the display's CS released */

#define SPI_IOC_MAGIC 'k'

/* One transfer of a message */
struct spi_ioc_transfer {
  __u64 tx_buf; /* a pointer, cast to unsigned long; 0 sends zeros */
  __u64 rx_buf; /* 0: the display's bus has no MISO line */
  __u32 len;
  __u32 speed_hz;      /* 0: the descriptor's */
  __u16 delay_usecs;
  __u8 bits_per_word;  /* 0 or 8 */
  __u8 cs_change;      /* release CS before the next transfer */
  __u8 tx_nbits;
  __u8 rx_nbits;
  __u8 word_delay_usecs;
  __u8 pad;
};

/* n transfers under one CS: ioctl(fd, SPI_IOC_MESSAGE(n), array) */
#define SPI_MSGSIZE(n) \
  ((((n) * sizeof(struct spi_ioc_transfer)) < (1U << _IOC_SIZEBITS)) ? ((n) * sizeof(struct spi_ioc_transfer)) : 0)
#define SPI_IOC_MESSAGE(n) _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 0, SPI_MSGSIZE(n))

/* The descriptor's settings */
#define SPI_IOC_RD_MODE          _IOC(_IOC_READ, SPI_IOC_MAGIC, 1, 1) /* __u8 * */
#define SPI_IOC_WR_MODE          _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 1, 1)
#define SPI_IOC_RD_LSB_FIRST     _IOC(_IOC_READ, SPI_IOC_MAGIC, 2, 1) /* __u8 * */
#define SPI_IOC_WR_LSB_FIRST     _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 2, 1)
#define SPI_IOC_RD_BITS_PER_WORD _IOC(_IOC_READ, SPI_IOC_MAGIC, 3, 1) /* __u8 * */
#define SPI_IOC_WR_BITS_PER_WORD _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 3, 1)
#define SPI_IOC_RD_MAX_SPEED_HZ  _IOC(_IOC_READ, SPI_IOC_MAGIC, 4, 4) /* __u32 * */
#define SPI_IOC_WR_MAX_SPEED_HZ  _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 4, 4)
#define SPI_IOC_RD_MODE32        _IOC(_IOC_READ, SPI_IOC_MAGIC, 5, 4) /* __u32 * */
#define SPI_IOC_WR_MODE32        _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 5, 4)

/* MACJr's own: the display's D/C line during this descriptor's transfers,
 * __u8 *: 0 a command, 1 data (as opened). On Linux a program would drive
 * that GPIO itself; here the console shares it. */
#define SPI_IOC_RD_DC _IOC(_IOC_READ, SPI_IOC_MAGIC, 0x80, 1)
#define SPI_IOC_WR_DC _IOC(_IOC_WRITE, SPI_IOC_MAGIC, 0x80, 1)

#endif
