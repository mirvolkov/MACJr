/*
 * Pseudo-terminals (sys_pty_*, macjr.h): a tty on a display the owner
 * gives -- the master side, a graphic shell's window, whose functions draw
 * into its pixels -- a key source and a terminal for them
 * (exec_term_add()). A program spawned on the tty runs on that terminal and
 * draws on the window as it would on the panel; the owner puts keys to the
 * source.
 *
 * The ptys are listed with their owner's PID, so that the kernel closes
 * what a process left open when it ends (exec_pty_release(), from
 * finish(): its children are gone by then).
 */
#include <errno.h>
#include <stdlib.h>

#include "esp_log.h"
#include "exec.h"
#include "exec_priv.h"
#include "freertos/FreeRTOS.h"
#include "keyboard.h"
#include "macjr.h"

static const char *TAG = "pty";

#define PTY_MAX EXEC_MAX_REMOTE

struct sys_pty {
  macjr_tty_t *tty;
  int src;
  int owner; /* PID of the process that opened it */
};

static sys_pty_t *s_ptys[PTY_MAX];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void pty_free(sys_pty_t *p) {
  if (p->tty) {
    exec_term_remove(p->tty);
  }
  if (p->src > 0) {
    keyboard_source_free(p->src);
  }
  macjr_tty_destroy(p->tty);
  free(p);
}

/* Take `p` off the list; false if it isn't there (closed already). */
static bool unlist(sys_pty_t *p) {
  bool found = false;
  taskENTER_CRITICAL(&s_mux);
  for (int i = 0; i < PTY_MAX; i++) {
    if (p && s_ptys[i] == p) {
      s_ptys[i] = NULL;
      found = true;
    }
  }
  taskEXIT_CRITICAL(&s_mux);
  return found;
}

static bool listed(const sys_pty_t *p) {
  bool found = false;
  taskENTER_CRITICAL(&s_mux);
  for (int i = 0; i < PTY_MAX; i++) {
    found |= p && s_ptys[i] == p;
  }
  taskEXIT_CRITICAL(&s_mux);
  return found;
}

sys_pty_t *sys_pty_open(macjr_hal_display_t *display, int glyph_w, int glyph_h) {
  if (!display || !display->blit_1bpp_mask || glyph_w < 1 || glyph_h < 1 || display->width_px < glyph_w ||
      display->height_px < glyph_h) {
    return NULL;
  }
  sys_pty_t *p = calloc(1, sizeof(*p));
  if (!p) {
    return NULL;
  }
  p->owner = sys_getpid();
  p->src = keyboard_source_new();
  p->tty = p->src > 0 ? macjr_tty_create(display, glyph_w, glyph_h) : NULL;
  if (!p->tty || exec_term_add(p->tty, p->src) != ESP_OK) {
    ESP_LOGW(TAG, "no room for a pty (%s)", p->src <= 0 ? "key sources" : p->tty ? "terminals" : "memory");
    exec_term_remove(p->tty); /* nothing if it wasn't added */
    if (p->src > 0) {
      keyboard_source_free(p->src);
    }
    macjr_tty_destroy(p->tty);
    free(p);
    return NULL;
  }
  int at = -1;
  taskENTER_CRITICAL(&s_mux);
  for (int i = 0; i < PTY_MAX && at < 0; i++) {
    if (!s_ptys[i]) {
      s_ptys[i] = p;
      at = i;
    }
  }
  taskEXIT_CRITICAL(&s_mux);
  if (at < 0) {
    pty_free(p);
    return NULL;
  }
  return p;
}

macjr_tty_t *exec_pty_tty(sys_pty_t *pty) {
  return listed(pty) ? pty->tty : NULL;
}

int sys_pty_spawn(sys_pty_t *pty, const char *path, int argc, char *argv[]) {
  if (!listed(pty) || !path) {
    return -EINVAL;
  }
  int pid = 0;
  esp_err_t err = exec_spawn(pty->tty, path, NULL, argc, argv, &pid);
  switch (err) {
  case ESP_OK: return pid;
  case ESP_ERR_NOT_FOUND: return -ENOENT;
  case ESP_ERR_NO_MEM: return -ENOMEM;
  case ESP_ERR_INVALID_ARG: return -ENOEXEC;
  case ESP_ERR_INVALID_STATE: return -EAGAIN;
  default: return -EIO;
  }
}

void sys_pty_key(sys_pty_t *pty, int code) {
  if (listed(pty) && code > 0 && code < 256) {
    keyboard_source_put(pty->src, (uint8_t)code);
  }
}

void sys_pty_close(sys_pty_t *pty) {
  if (!listed(pty)) {
    return;
  }
  exec_term_kill(pty->tty); /* while it still is a terminal */
  if (unlist(pty)) {
    pty_free(pty);
  }
}

void exec_pty_release(int pid) {
  for (int i = 0; i < PTY_MAX; i++) {
    sys_pty_t *p = NULL;
    taskENTER_CRITICAL(&s_mux);
    if (s_ptys[i] && s_ptys[i]->owner == pid) {
      p = s_ptys[i];
      s_ptys[i] = NULL;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (p) {
      exec_term_kill(p->tty); /* nothing left to kill: its children ended first */
      pty_free(p);
    }
  }
}
