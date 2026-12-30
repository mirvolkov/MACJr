/*
 * /dev/uart: the UART on the DB9 connector (uart_port.h) as a Linux tty
 * (hwdev.h).
 *
 * The settings are the port's, not a descriptor's: they stay after
 * close(), as on Linux. At boot 9600 8N1, bytes as they are. There is no
 * line discipline: ICANON, ECHO, ISIG and XON/XOFF aren't there, and
 * tcgetattr() shows them off whatever was asked. Carriage returns are
 * translated if c_iflag and c_oflag say so.
 *
 * The connector's RTS and CTS are wired to 3.3 V and GND, not to the UART:
 * CRTSCTS is EINVAL, TIOCM_RTS and TIOCM_CTS move and show nothing real,
 * unless a script gave the UART pins for them (machine.UART(1, rts=, cts=)).
 *
 * read() follows VMIN and VTIME. It and a write() waiting for room in the
 * FIFO check for a kill, holding nothing.
 */
#include "exec_priv.h"
#include "hwdev.h"

#include <asm/ioctls.h>
#include <asm/termbits.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/termios.h>

#include "devfs.h"
#include "driver/esp_private/uart_vfs.h"
#include "esp_timer.h"
#include "esp_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "uart_port.h"

#define PORT     UART_PORT_DB9
#define DEV_FDS  8
#define BREAK_MS 250

#define IFLAGS (ICRNL | INLCR | IGNCR | ISTRIP)
#define OFLAGS (OPOST | ONLCR | OCRNL)

typedef struct {
  bool used;
  bool nonblock;
} uart_fd_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static uart_fd_t s_fds[DEV_FDS];
static tcflag_t s_iflag, s_oflag;
static cc_t s_cc[NCCS] = {[VMIN] = 1};

static const uint32_t s_speeds[] = {
  [B50] = 50,           [B75] = 75,           [B110] = 110,         [B134] = 134,         [B150] = 150,
  [B200] = 200,         [B300] = 300,         [B600] = 600,         [B1200] = 1200,       [B1800] = 1800,
  [B2400] = 2400,       [B4800] = 4800,       [B9600] = 9600,       [B19200] = 19200,     [B38400] = 38400,
  [B57600] = 57600,     [B115200] = 115200,   [B230400] = 230400,   [B460800] = 460800,   [B500000] = 500000,
  [B576000] = 576000,   [B921600] = 921600,   [B1000000] = 1000000, [B1152000] = 1152000, [B1500000] = 1500000,
  [B2000000] = 2000000, [B2500000] = 2500000, [B3000000] = 3000000, [B3500000] = 3500000, [B4000000] = 4000000,
};
#define N_SPEEDS (sizeof(s_speeds) / sizeof(s_speeds[0]))

static bool fd_valid(int fd) {
  if (fd >= 0 && fd < DEV_FDS && s_fds[fd].used) {
    return true;
  }
  errno = EBADF;
  return false;
}

static int result(esp_err_t err) {
  if (err == ESP_OK) {
    return 0;
  }
  errno = err == ESP_ERR_INVALID_ARG ? EINVAL : EIO;
  return -1;
}

static int dev_open(void *ctx, const char *path, int flags, int mode) {
  (void)ctx;
  (void)mode;
  if (path[0] && strcmp(path, "/") != 0) {
    errno = ENOENT;
    return -1;
  }
  taskENTER_CRITICAL(&s_mux);
  for (int fd = 0; fd < DEV_FDS; fd++) {
    if (!s_fds[fd].used) {
      s_fds[fd] = (uart_fd_t){.used = true, .nonblock = (flags & O_NONBLOCK) != 0};
      taskEXIT_CRITICAL(&s_mux);
      return fd;
    }
  }
  taskEXIT_CRITICAL(&s_mux);
  errno = ENFILE;
  return -1;
}

static int dev_close(void *ctx, int fd) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  bool last = true;
  taskENTER_CRITICAL(&s_mux);
  s_fds[fd].used = false;
  for (int i = 0; i < DEV_FDS; i++) {
    last = last && !s_fds[i].used;
  }
  taskEXIT_CRITICAL(&s_mux);
  if (last) { /* what would leave the port deaf or stuck after a killed program */
    uart_port_set_break(PORT, false);
    uart_port_set_loop(PORT, false);
  }
  return 0;
}

/* Up to `len` received bytes, translated as c_iflag says. */
static size_t take(uint8_t *buf, size_t len) {
  size_t n = uart_port_read(PORT, buf, len);
  if (!(s_iflag & IFLAGS)) {
    return n;
  }
  size_t kept = 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (s_iflag & ISTRIP) ? buf[i] & 0x7f : buf[i];
    if (c == '\r') {
      if (s_iflag & IGNCR) {
        continue;
      }
      c = (s_iflag & ICRNL) ? '\n' : c;
    } else if (c == '\n' && (s_iflag & INLCR)) {
      c = '\r';
    }
    buf[kept++] = c;
  }
  return kept;
}

static ssize_t dev_read(void *ctx, int fd, void *dst, size_t size) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  if (size == 0) {
    return 0;
  }
  const size_t want = s_cc[VMIN] < size ? s_cc[VMIN] : size;
  const int64_t limit = s_cc[VTIME] * 100000LL; /* us; 0: none */
  int64_t since = esp_timer_get_time();         /* the read's start, or with VMIN the last byte */
  size_t got = 0;
  for (;;) {
    size_t n = take((uint8_t *)dst + got, size - got);
    if (n > 0) {
      got += n;
      since = esp_timer_get_time();
    }
    if (got > 0 && got >= want) {
      return (ssize_t)got;
    }
    if (want == 0 && limit == 0) {
      return 0; /* a poll */
    }
    if (s_fds[fd].nonblock) {
      if (got > 0) {
        return (ssize_t)got;
      }
      errno = EAGAIN;
      return -1;
    }
    /* VTIME alone runs from the start; with VMIN from the first byte on */
    if (limit > 0 && (want == 0 || got > 0) && esp_timer_get_time() - since >= limit) {
      return (ssize_t)got;
    }
    exec_sig_point();
    vTaskDelay(1);
  }
}

static ssize_t dev_write(void *ctx, int fd, const void *buf, size_t size) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  const char *p = buf;
  const bool post = (s_oflag & OPOST) && (s_oflag & (ONLCR | OCRNL));
  size_t done = 0;
  bool cr_sent = false; /* of the "\r\n" that p[done] becomes */
  while (done < size) {
    size_t n;
    if (!post) {
      n = uart_port_write(PORT, p + done, size - done);
      done += n;
    } else if (p[done] == '\n' && (s_oflag & ONLCR) && !cr_sent) {
      n = uart_port_write(PORT, "\r", 1);
      cr_sent = n > 0;
    } else {
      char c = p[done] == '\r' && (s_oflag & OCRNL) ? '\n' : p[done];
      n = uart_port_write(PORT, &c, 1);
      if (n > 0) {
        done++;
        cr_sent = false;
      }
    }
    if (n > 0) {
      continue;
    }
    if (s_fds[fd].nonblock && !cr_sent) {
      if (done > 0) {
        break;
      }
      errno = EAGAIN;
      return -1;
    }
    exec_sig_point();
    vTaskDelay(1);
  }
  return (ssize_t)done;
}

static int dev_fcntl(void *ctx, int fd, int cmd, int arg) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  switch (cmd) {
  case F_GETFL:
    return O_RDWR | (s_fds[fd].nonblock ? O_NONBLOCK : 0);
  case F_SETFL:
    s_fds[fd].nonblock = (arg & O_NONBLOCK) != 0;
    return 0;
  default:
    errno = EINVAL;
    return -1;
  }
}

static int dev_fstat(void *ctx, int fd, struct stat *st) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  memset(st, 0, sizeof(*st));
  st->st_mode = S_IFCHR | 0666;
  st->st_rdev = UART_RDEV;
  return 0;
}

/* ---- termios ------------------------------------------------------------- */

static int dev_tcgetattr(void *ctx, int fd, struct termios *t) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  uart_port_format_t fmt;
  uart_port_get_format(PORT, &fmt);
  memset(t, 0, sizeof(*t));
  t->c_iflag = s_iflag;
  t->c_oflag = s_oflag;
  t->c_cflag = CREAD | CLOCAL;
  t->c_cflag |= fmt.data_bits == 5 ? CS5 : fmt.data_bits == 6 ? CS6 : fmt.data_bits == 7 ? CS7 : CS8;
  t->c_cflag |= fmt.stop_bits == 2 ? CSTOPB : 0;
  t->c_cflag |= fmt.parity == 'E' ? PARENB : fmt.parity == 'O' ? PARENB | PARODD : 0;
  t->c_cflag |= uart_port_flow(PORT) ? CRTSCTS : 0;
  memcpy(t->c_cc, s_cc, sizeof(s_cc));

  t->c_ospeed = fmt.baud;
  tcflag_t kind = BOTHER;
  for (size_t b = 1; b < N_SPEEDS; b++) {
    if (s_speeds[b] == fmt.baud) {
      t->c_ospeed = b;
      kind = b <= B38400 ? CBAUD : CBAUDEX;
    }
  }
  t->c_cflag |= kind;
  t->c_ispeed = t->c_ospeed;
  return 0;
}

/* Everything written has gone out. */
static void drain(void) {
  while (!uart_port_tx_done(PORT)) {
    exec_sig_point();
    vTaskDelay(1);
  }
}

static int dev_tcsetattr(void *ctx, int fd, int actions, const struct termios *t) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  if (!t || (actions != TCSANOW && actions != TCSADRAIN && actions != TCSAFLUSH)) {
    errno = EINVAL;
    return -1;
  }
  uart_port_format_t was, fmt;
  uart_port_get_format(PORT, &was);
  /* one clock for both directions: the output speed. A B-number, or the
   * speed itself (BOTHER, or a number too big for a B one). */
  uint32_t speed = t->c_ospeed;
  bool hangup = speed == B0;
  if (hangup) {
    speed = was.baud;
  } else if (speed < N_SPEEDS && !(t->c_cflag & BOTHER)) {
    speed = s_speeds[speed];
  }
  fmt.baud = speed;
  fmt.data_bits = (t->c_cflag & CSIZE) == CS5   ? 5
                  : (t->c_cflag & CSIZE) == CS6 ? 6
                  : (t->c_cflag & CSIZE) == CS7 ? 7
                                                : 8;
  fmt.parity = !(t->c_cflag & PARENB) ? 'N' : (t->c_cflag & PARODD) ? 'O' : 'E';
  fmt.stop_bits = (t->c_cflag & CSTOPB) ? 2 : 1;
  unsigned flow = (t->c_cflag & CRTSCTS) ? UART_FLOW_ALL : 0;

  if (actions != TCSANOW) {
    drain();
  }
  esp_err_t err = ESP_OK;
  if (fmt.baud != was.baud || fmt.data_bits != was.data_bits || fmt.parity != was.parity ||
      fmt.stop_bits != was.stop_bits) {
    err = uart_port_set_format(PORT, &fmt);
  }
  if (err == ESP_OK && flow != uart_port_flow(PORT)) {
    err = uart_port_set_flow(PORT, flow);
  }
  if (err != ESP_OK) {
    return result(err);
  }
  if (hangup && !flow) {
    uart_port_set_rts(PORT, false);
  }
  if (actions == TCSAFLUSH) {
    uart_port_flush_input(PORT);
  }
  s_iflag = t->c_iflag & IFLAGS;
  s_oflag = t->c_oflag & OFLAGS;
  memcpy(s_cc, t->c_cc, sizeof(s_cc));
  return 0;
}

static int dev_tcdrain(void *ctx, int fd) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  drain();
  return 0;
}

/* The output has only the FIFO, which can't be taken back. */
static int dev_tcflush(void *ctx, int fd, int which) {
  (void)ctx;
  if (!fd_valid(fd)) {
    return -1;
  }
  if (which != TCIFLUSH && which != TCOFLUSH && which != TCIOFLUSH) {
    errno = EINVAL;
    return -1;
  }
  if (which != TCOFLUSH) {
    uart_port_flush_input(PORT);
  }
  return 0;
}

static int dev_tcsendbreak(void *ctx, int fd, int duration) {
  (void)ctx;
  (void)duration; /* as on Linux: always 0.25 s */
  if (!fd_valid(fd)) {
    return -1;
  }
  drain();
  int ret = result(uart_port_set_break(PORT, true));
  vTaskDelay(pdMS_TO_TICKS(BREAK_MS));
  uart_port_set_break(PORT, false);
  return ret;
}

static const esp_vfs_termios_ops_t s_termios_ops = {
  .tcsetattr_p = dev_tcsetattr,
  .tcgetattr_p = dev_tcgetattr,
  .tcdrain_p = dev_tcdrain,
  .tcflush_p = dev_tcflush,
  .tcsendbreak_p = dev_tcsendbreak,
};

/* ---- ioctl --------------------------------------------------------------- */

static int set_lines(int on, int off) {
  esp_err_t err = ESP_OK;
  if ((on | off) & TIOCM_LOOP) {
    err = uart_port_set_loop(PORT, (on & TIOCM_LOOP) != 0);
  }
  if (err == ESP_OK && ((on | off) & TIOCM_RTS) && !(uart_port_flow(PORT) & UART_FLOW_RTS)) {
    err = uart_port_set_rts(PORT, (on & TIOCM_RTS) != 0);
  }
  return result(err);
}

static int dev_ioctl(void *ctx, int fd, int cmd, va_list args) {
  if (!fd_valid(fd)) {
    return -1;
  }
  void *arg = va_arg(args, void *);
  int *val = arg;
  switch (cmd) {
  case TCSBRK:
    return arg ? dev_tcdrain(ctx, fd) : dev_tcsendbreak(ctx, fd, 0);
  case TCFLSH:
    return dev_tcflush(ctx, fd, (int)(intptr_t)arg);
  case TIOCSBRK:
    return result(uart_port_set_break(PORT, true));
  case TIOCCBRK:
    return result(uart_port_set_break(PORT, false));
  case FIONREAD:
  case TIOCMGET:
  case TIOCMSET:
  case TIOCMBIS:
  case TIOCMBIC:
    break;
  default:
    errno = ENOTTY;
    return -1;
  }
  if (!val) {
    errno = EFAULT;
    return -1;
  }
  switch (cmd) {
  case FIONREAD:
    *val = (int)uart_port_available(PORT);
    return 0;
  case TIOCMGET:
    *val = (uart_port_rts(PORT) ? TIOCM_RTS : 0) | (uart_port_cts(PORT) ? TIOCM_CTS : 0) |
           (uart_port_loop(PORT) ? TIOCM_LOOP : 0);
    return 0;
  case TIOCMSET:
    return set_lines(*val, ~*val);
  case TIOCMBIS:
    return set_lines(*val, 0);
  default:
    return set_lines(0, *val);
  }
}

/* ---- select() ------------------------------------------------------------ */

/* ESP-IDF's select() for UARTs, whose descriptors are the port numbers:
 * ours are all the port PORT to it. Always writable: write() waits for the
 * FIFO no longer than it takes to send. */
typedef struct {
  fd_set want_r, want_w, want_e;
  fd_set *out_r, *out_w, *out_e; /* the caller's */
  fd_set r, w, e;                /* ESP-IDF's */
  int nfds;
  void *idf;
} sel_t;

static esp_err_t dev_start_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
                                  esp_vfs_select_sem_t sem, void **end_select_args) {
  sel_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); /* written in the ISR */
  if (!s) {
    return ESP_ERR_NO_MEM;
  }
  s->nfds = nfds < DEV_FDS ? nfds : DEV_FDS;
  s->want_r = *readfds;
  s->want_w = *writefds;
  s->want_e = *exceptfds;
  s->out_r = readfds;
  s->out_w = writefds;
  s->out_e = exceptfds;
  bool writes = false;
  for (int fd = 0; fd < s->nfds; fd++) {
    if (FD_ISSET(fd, &s->want_r)) {
      FD_SET(PORT, &s->r);
    }
    if (FD_ISSET(fd, &s->want_e)) {
      FD_SET(PORT, &s->e);
    }
    writes = writes || FD_ISSET(fd, &s->want_w);
  }
  esp_err_t err = esp_vfs_uart_get_vfs()->select->start_select(PORT + 1, &s->r, &s->w, &s->e, sem, &s->idf);
  if (err != ESP_OK) {
    free(s);
    return err;
  }
  FD_ZERO(readfds);
  FD_ZERO(writefds);
  FD_ZERO(exceptfds);
  if (writes) {
    esp_vfs_select_triggered(sem);
  }
  *end_select_args = s;
  return ESP_OK;
}

static esp_err_t dev_end_select(void *end_select_args) {
  sel_t *s = end_select_args;
  if (!s) {
    return ESP_OK;
  }
  esp_err_t err = esp_vfs_uart_get_vfs()->select->end_select(s->idf);
  for (int fd = 0; fd < s->nfds; fd++) {
    if (FD_ISSET(fd, &s->want_r) && FD_ISSET(PORT, &s->r)) {
      FD_SET(fd, s->out_r);
    }
    if (FD_ISSET(fd, &s->want_w)) {
      FD_SET(fd, s->out_w);
    }
    if (FD_ISSET(fd, &s->want_e) && FD_ISSET(PORT, &s->e)) {
      FD_SET(fd, s->out_e);
    }
  }
  free(s);
  return err;
}

static const esp_vfs_select_ops_t s_select_ops = {
  .start_select = dev_start_select,
  .end_select = dev_end_select,
};

static const esp_vfs_fs_ops_t s_dev_ops = {
  .open_p = dev_open,
  .close_p = dev_close,
  .read_p = dev_read,
  .write_p = dev_write,
  .fcntl_p = dev_fcntl,
  .fstat_p = dev_fstat,
  .ioctl_p = dev_ioctl,
  .termios = &s_termios_ops,
  .select = &s_select_ops,
};

esp_err_t uartdev_init(void) {
  esp_err_t err = uart_port_open(PORT); /* stays open for good */
  if (err != ESP_OK) {
    return err;
  }
  err =
    esp_vfs_register_fs(UART_DEV_TTYS, &s_dev_ops, ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_STATIC, NULL);
  if (err == ESP_OK) {
    devfs_add("uart", false);
  }
  return err;
}
