/*
 * /dev/pipe: pipes between processes (pipedev.h), on FreeRTOS stream
 * buffers.
 *
 * A pipe is a stream buffer of PIPE_SIZE bytes in PSRAM and two counts:
 * its read ends and its write ends open. Pipe <n> is /dev/pipe/<n>: an
 * open() with O_RDONLY is one more read end, with O_WRONLY one more write
 * end, so a process can hand an end to another by opening it again (the
 * descriptor is the other's from then on, see sys_spawn_ex()). The pipe
 * goes away when its last end is closed.
 *
 * read(): what is there, at least one byte, waiting for it; 0 (end of
 * file) once the buffer is empty and no write end is left open.
 * write(): all of it, waiting for room as the reader takes the bytes;
 * fails with EPIPE once no read end is left. Writers take turns: one
 * write() goes in whole before the next starts (unless its process is
 * killed in the middle), so a message sent with one write() is never
 * mixed with another's. Readers take turns too, a read() at a time.
 * O_NONBLOCK: EAGAIN instead of waiting; a write of at most PIPE_SIZE
 * bytes then goes in whole or not at all.
 *
 * A stream buffer allows one task blocked on each side, which the turns
 * guarantee. The waits are slices of EXEC_SIG_POLL_MS: between them
 * comes a safe point (exec_sig_point()), where a process that is being
 * killed ends, without holding a turn.
 *
 * select(): a read end is readable when it has bytes or is at end of file,
 * a write end writable when there is room or no reader is left (then
 * write() reports it). Any change wakes every select() waiting on a pipe,
 * which looks again.
 *
 * fstat(): S_IFIFO, st_ino = the pipe's number.
 */
#include "pipedev.h"
#include "exec_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>

#include "devfs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs.h"
#include "esp_vfs_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/idf_additions.h"

#define PIPE_MAX_FDS 48 /* ends open, all pipes together */

static const char *TAG = "pipedev";

typedef struct {
  bool used;
  StreamBufferHandle_t sb;
  SemaphoreHandle_t rturn, wturn; /* one reader, one writer at a time */
  int readers, writers;           /* ends open */
  bool opened;                    /* an end has been: it goes with the last one */
} pipe_t;

typedef struct {
  bool used;
  bool write; /* the write end, else the read end */
  bool nonblock;
  int pipe;
} pfd_t;

/* A select() waiting on pipes: what it asked for, and where to say what
 * is ready. */
typedef struct sel {
  esp_vfs_select_sem_t sem;
  int nfds;
  fd_set want_r, want_w, want_e;
  fd_set *r, *w, *e;
  struct sel *next;
} sel_t;

static SemaphoreHandle_t s_lock; /* the tables, the counts, the select list */
static pipe_t s_pipes[PIPE_MAX];
static pfd_t s_fds[PIPE_MAX_FDS];
static sel_t *s_sels;

static void lock(void) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
  xSemaphoreGive(s_lock);
}

/* The pipe of descriptor `fd`, NULL if it isn't one of ours. Under the lock. */
static pipe_t *pipe_of(int fd) {
  if (fd < 0 || fd >= PIPE_MAX_FDS || !s_fds[fd].used) {
    return NULL;
  }
  return &s_pipes[s_fds[fd].pipe];
}

/* Wake every select() waiting on a pipe: something changed. Under the lock. */
static void wake_selects(void) {
  for (sel_t *s = s_sels; s; s = s->next) {
    esp_vfs_select_triggered(s->sem);
  }
}

static void pipe_free(pipe_t *p) {
  if (p->sb) {
    vStreamBufferDeleteWithCaps(p->sb);
  }
  if (p->rturn) {
    vSemaphoreDelete(p->rturn);
  }
  if (p->wturn) {
    vSemaphoreDelete(p->wturn);
  }
  memset(p, 0, sizeof(*p));
}

int pipedev_create(void) {
  if (!s_lock) {
    return -ENODEV;
  }
  lock();
  int n = -1;
  for (int i = 0; i < PIPE_MAX && n < 0; i++) {
    if (!s_pipes[i].used) {
      n = i;
    }
  }
  if (n < 0) {
    unlock();
    return -ENFILE;
  }
  pipe_t *p = &s_pipes[n];
  p->sb = xStreamBufferCreateWithCaps(PIPE_SIZE, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  p->rturn = xSemaphoreCreateMutex();
  p->wturn = xSemaphoreCreateMutex();
  if (!p->sb || !p->rturn || !p->wturn) {
    pipe_free(p);
    unlock();
    return -ENOMEM;
  }
  p->used = true;
  unlock();
  return n;
}

void pipedev_drop(int n) {
  if (!s_lock || n < 0 || n >= PIPE_MAX) {
    return;
  }
  lock();
  pipe_t *p = &s_pipes[n];
  if (p->used && p->readers == 0 && p->writers == 0) {
    pipe_free(p);
  }
  unlock();
}

/* ---- the VFS driver ---------------------------------------------------- */

static int dev_open(void *ctx, const char *path, int flags, int mode) {
  (void)ctx;
  (void)mode;
  char *end;
  long n = path[0] == '/' ? strtol(path + 1, &end, 10) : -1;
  if (n < 0 || n >= PIPE_MAX || end == path + 1 || *end) {
    errno = ENOENT;
    return -1;
  }
  int acc = flags & O_ACCMODE;
  if (acc != O_RDONLY && acc != O_WRONLY) {
    errno = EINVAL; /* one end per descriptor */
    return -1;
  }
  lock();
  pipe_t *p = &s_pipes[n];
  if (!p->used) {
    unlock();
    errno = ENOENT;
    return -1;
  }
  for (int fd = 0; fd < PIPE_MAX_FDS; fd++) {
    if (!s_fds[fd].used) {
      s_fds[fd] = (pfd_t){.used = true, .write = acc == O_WRONLY, .nonblock = (flags & O_NONBLOCK) != 0, .pipe = n};
      if (acc == O_WRONLY) {
        p->writers++;
      } else {
        p->readers++;
      }
      p->opened = true;
      unlock();
      return fd;
    }
  }
  unlock();
  errno = ENFILE;
  return -1;
}

static int dev_close(void *ctx, int fd) {
  (void)ctx;
  lock();
  pipe_t *p = pipe_of(fd);
  if (!p) {
    unlock();
    errno = EBADF;
    return -1;
  }
  if (s_fds[fd].write) {
    p->writers--;
  } else {
    p->readers--;
  }
  s_fds[fd].used = false;
  if (p->readers == 0 && p->writers == 0) {
    pipe_free(p);
  }
  wake_selects(); /* end of file, or EPIPE, for the other side */
  unlock();
  return 0;
}

/* The descriptor's pipe and how it is open, checked: false (errno set) if
 * it isn't the `write` end of a pipe. */
static bool end_of(int fd, bool write, pipe_t **p, bool *nonblock) {
  lock();
  *p = pipe_of(fd);
  bool ok = *p && s_fds[fd].write == write;
  if (ok) {
    *nonblock = s_fds[fd].nonblock;
  }
  unlock();
  if (!ok) {
    errno = EBADF;
  }
  return ok;
}

/* Take a turn (rturn/wturn), checking for a kill while waiting for it. */
static bool take_turn(SemaphoreHandle_t turn, bool nonblock) {
  while (xSemaphoreTake(turn, nonblock ? 0 : pdMS_TO_TICKS(EXEC_SIG_POLL_MS)) != pdTRUE) {
    if (nonblock) {
      return false;
    }
    exec_sig_point();
  }
  return true;
}

static ssize_t dev_read(void *ctx, int fd, void *dst, size_t size) {
  (void)ctx;
  pipe_t *p;
  bool nonblock;
  if (!end_of(fd, false, &p, &nonblock)) {
    return -1;
  }
  if (size == 0) {
    return 0;
  }
  for (;;) {
    if (!take_turn(p->rturn, nonblock)) {
      errno = EAGAIN;
      return -1;
    }
    size_t n = xStreamBufferReceive(p->sb, dst, size, nonblock ? 0 : pdMS_TO_TICKS(EXEC_SIG_POLL_MS));
    xSemaphoreGive(p->rturn);
    lock();
    if (n > 0) {
      wake_selects(); /* room for the writers */
    }
    bool eof = n == 0 && p->writers == 0 && xStreamBufferIsEmpty(p->sb);
    unlock();
    if (n > 0) {
      return (ssize_t)n;
    }
    if (eof) {
      return 0;
    }
    if (nonblock) {
      errno = EAGAIN;
      return -1;
    }
    exec_sig_point();
  }
}

static ssize_t dev_write(void *ctx, int fd, const void *src, size_t size) {
  (void)ctx;
  pipe_t *p;
  bool nonblock;
  if (!end_of(fd, true, &p, &nonblock)) {
    return -1;
  }
  if (size == 0) {
    return 0;
  }
  if (!take_turn(p->wturn, nonblock)) {
    errno = EAGAIN;
    return -1;
  }
  if (nonblock && size <= PIPE_SIZE && xStreamBufferSpacesAvailable(p->sb) < size) {
    xSemaphoreGive(p->wturn); /* small writes go in whole or not at all */
    errno = EAGAIN;
    return -1;
  }
  size_t done = 0;
  while (done < size) {
    lock();
    bool no_reader = p->readers == 0;
    unlock();
    if (no_reader) {
      xSemaphoreGive(p->wturn);
      if (done > 0) {
        return (ssize_t)done;
      }
      errno = EPIPE;
      return -1;
    }
    size_t n = xStreamBufferSend(p->sb, (const char *)src + done, size - done,
                                 nonblock ? 0 : pdMS_TO_TICKS(EXEC_SIG_POLL_MS));
    done += n;
    if (n > 0) {
      lock();
      wake_selects();
      unlock();
    }
    if (done < size) {
      if (nonblock) {
        break;
      }
      if (exec_kill_pending()) {
        xSemaphoreGive(p->wturn); /* not taken along: the others go on */
        exec_sig_point();
      }
    }
  }
  xSemaphoreGive(p->wturn);
  if (done == 0) {
    errno = EAGAIN;
    return -1;
  }
  return (ssize_t)done;
}

static int dev_fcntl(void *ctx, int fd, int cmd, int arg) {
  (void)ctx;
  lock();
  pipe_t *p = pipe_of(fd);
  int ret = 0;
  if (!p) {
    errno = EBADF;
    ret = -1;
  } else if (cmd == F_GETFL) {
    ret = (s_fds[fd].write ? O_WRONLY : O_RDONLY) | (s_fds[fd].nonblock ? O_NONBLOCK : 0);
  } else if (cmd == F_SETFL) {
    s_fds[fd].nonblock = (arg & O_NONBLOCK) != 0;
  } else {
    errno = EINVAL;
    ret = -1;
  }
  unlock();
  return ret;
}

static int dev_fstat(void *ctx, int fd, struct stat *st) {
  (void)ctx;
  lock();
  pipe_t *p = pipe_of(fd);
  if (!p) {
    unlock();
    errno = EBADF;
    return -1;
  }
  memset(st, 0, sizeof(*st));
  st->st_mode = S_IFIFO | (s_fds[fd].write ? 0222 : 0444);
  st->st_ino = (ino_t)s_fds[fd].pipe;
  st->st_size = (off_t)xStreamBufferBytesAvailable(p->sb);
  unlock();
  return 0;
}

/* ---- select() ------------------------------------------------------------ */

/* Under the lock. */
static bool readable(int fd) {
  pipe_t *p = pipe_of(fd);
  return p && !s_fds[fd].write && (!xStreamBufferIsEmpty(p->sb) || p->writers == 0);
}

static bool writable(int fd) {
  pipe_t *p = pipe_of(fd);
  return p && s_fds[fd].write && (xStreamBufferSpacesAvailable(p->sb) > 0 || p->readers == 0);
}

/* Which of what `s` asked for is ready, into its sets; how many. Under
 * the lock. */
static int collect(sel_t *s) {
  int n = 0;
  FD_ZERO(s->r);
  FD_ZERO(s->w);
  FD_ZERO(s->e);
  for (int fd = 0; fd < s->nfds; fd++) {
    if (FD_ISSET(fd, &s->want_r) && readable(fd)) {
      FD_SET(fd, s->r);
      n++;
    }
    if (FD_ISSET(fd, &s->want_w) && writable(fd)) {
      FD_SET(fd, s->w);
      n++;
    }
    if (FD_ISSET(fd, &s->want_e) && !pipe_of(fd)) {
      FD_SET(fd, s->e); /* closed meanwhile */
      n++;
    }
  }
  return n;
}

static esp_err_t dev_start_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
                                  esp_vfs_select_sem_t sem, void **end_select_args) {
  sel_t *s = calloc(1, sizeof(*s));
  if (!s) {
    return ESP_ERR_NO_MEM;
  }
  s->sem = sem;
  s->nfds = nfds < PIPE_MAX_FDS ? nfds : PIPE_MAX_FDS;
  s->want_r = *readfds;
  s->want_w = *writefds;
  s->want_e = *exceptfds;
  s->r = readfds;
  s->w = writefds;
  s->e = exceptfds;
  lock();
  s->next = s_sels;
  s_sels = s;
  if (collect(s) > 0) {
    esp_vfs_select_triggered(sem); /* ready already */
  }
  unlock();
  *end_select_args = s;
  return ESP_OK;
}

static esp_err_t dev_end_select(void *end_select_args) {
  sel_t *s = end_select_args;
  lock();
  for (sel_t **at = &s_sels; *at; at = &(*at)->next) {
    if (*at == s) {
      *at = s->next;
      break;
    }
  }
  collect(s);
  unlock();
  free(s);
  return ESP_OK;
}

static const esp_vfs_select_ops_t s_select_ops = {
  .start_select = dev_start_select,
  .end_select = dev_end_select,
};

static const esp_vfs_fs_ops_t s_dev_ops = {
  .open_p = dev_open,
  .read_p = dev_read,
  .write_p = dev_write,
  .close_p = dev_close,
  .fcntl_p = dev_fcntl,
  .fstat_p = dev_fstat,
  .select = &s_select_ops,
};

esp_err_t pipedev_init(void) {
  if (s_lock) {
    return ESP_OK;
  }
  SemaphoreHandle_t l = xSemaphoreCreateMutex();
  if (!l) {
    return ESP_ERR_NO_MEM;
  }
  esp_err_t err = esp_vfs_register_fs(PIPE_DEV, &s_dev_ops, ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_STATIC, NULL);
  if (err != ESP_OK) {
    vSemaphoreDelete(l);
    ESP_LOGE(TAG, "cannot register %s: %s", PIPE_DEV, esp_err_to_name(err));
    return err;
  }
  s_lock = l;
  devfs_add("pipe", true);
  return ESP_OK;
}
