/*
 * REMOTE.ELF -- the board's mouse and keys, worked from a shell: for a host
 * (a script over the USB shell, apps/tools/board.py) to drive EXPLORER (the
 * graphic shell) while there is no USB mouse or keyboard. The pointer events go to the mouse
 * queue (mouse.h mouse_post()), the keys to the board's keyboard
 * (keyboard_inject()): whatever runs on the board's display gets them, as
 * if they were typed there.
 *
 *   remote CMD [ARGS] [CMD [ARGS]...]    the commands one after another
 *
 * (sh hands a program at most 15 arguments: a longer line is cut short
 * without a word, so split long sequences over several calls.)
 *
 *   to X Y          pointer to (X, Y)
 *   by DX DY        pointer by (DX, DY)
 *   down [r|m]      press the left (right, middle) button
 *   up [r|m]        let it go
 *   click [X Y]     (move, then) a left click; rclick: a right one
 *   dclick [X Y]    a double click
 *   drag X Y X2 Y2  press at (X, Y), move to (X2, Y2) in steps, let go
 *   type TEXT       type TEXT (\n: В↑; digits as the digit keys)
 *   key NAME|CODE   a key: enter esc bs up down left right home end, or its code
 *   wait MS         wait
 *   shot            a screenshot (F + ↑↓): SHOTS/SHOTnnnn.PNG on the card
 *   get FILE        send FILE to the host in base64 pages (below)
 *   mem             free internal RAM and PSRAM, the largest internal block
 *
 * get: the tty's rows but the last hold base64, one row after the other
 * (cols - 1 characters each); the last row says "#PAGE i n size crc32".
 * After each page it waits for a key: q stops, any other sends the next.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "keyboard.h"
#include "mouse.h"
#include "macjr.h"
#include "mbedtls/base64.h"

#define STEP_MS 15 /* between the events of a click or a drag */

static uint8_t s_buttons;
static int s_x = -1, s_y = -1; /* last absolute position given, -1: unknown */

static void post(int x, int y, bool absolute) {
  mouse_event_t ev = {.x = (int16_t)x, .y = (int16_t)y, .buttons = s_buttons, .absolute = absolute};
  for (int tries = 0; !mouse_post(&ev) && tries < 50; tries++) {
    sys_delay(10); /* the queue is full: EXPLORER takes them every 20 ms */
  }
  if (absolute) {
    s_x = x;
    s_y = y;
  }
}

static void move_to(int x, int y) {
  post(x, y, true);
}

static void buttons(uint8_t b) {
  s_buttons = b;
  if (s_x >= 0) {
    post(s_x, s_y, true);
  } else {
    post(0, 0, false);
  }
  sys_delay(STEP_MS);
}

static uint8_t which(const char *s) {
  return s && s[0] == 'r' ? MOUSE_RIGHT : s && s[0] == 'm' ? MOUSE_MIDDLE : MOUSE_LEFT;
}

static void click(uint8_t b) {
  buttons(s_buttons | b);
  buttons(s_buttons & ~b);
}

static void key(int code) {
  keyboard_inject((uint8_t)code);
  sys_delay(STEP_MS);
}

static const struct {
  const char *name;
  int code;
} s_keys[] = {
    {"enter", SYS_KEY_ENTER}, {"esc", SYS_KEY_ESC},       {"bs", KEY_MK_STEP_BCK}, {"up", KEY_MK_P_TO_X},
    {"down", KEY_MK_X_TO_P},  {"left", KEY_MK_STEP_BCK},  {"right", KEY_MK_STEP_FWD}, {"home", KEY_MK_HOME},
    {"end", KEY_MK_END},      {"tab", '\t'},              {"space", ' '},
};

static int key_code(const char *s) {
  for (size_t i = 0; i < sizeof(s_keys) / sizeof(s_keys[0]); i++) {
    if (strcmp(s, s_keys[i].name) == 0) {
      return s_keys[i].code;
    }
  }
  return atoi(s);
}

static void type(const char *s) {
  static const uint8_t digits[10] = {KEY_MK_0, KEY_MK_1, KEY_MK_2, KEY_MK_3, KEY_MK_4,
                                     KEY_MK_5, KEY_MK_6, KEY_MK_7, KEY_MK_8, KEY_MK_9};
  for (; *s; s++) {
    if (s[0] == '\\' && s[1] == 'n') {
      key(SYS_KEY_ENTER);
      s++;
    } else if (*s == '\n') {
      key(SYS_KEY_ENTER);
    } else if (*s >= '0' && *s <= '9') {
      key(digits[*s - '0']);
    } else {
      key((uint8_t)*s);
    }
  }
}

/* ---- get -------------------------------------------------------------------- */

static uint32_t crc32(const uint8_t *p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  while (n--) {
    c ^= *p++;
    for (int k = 0; k < 8; k++) {
      c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
  }
  return ~c;
}

static int get(macjr_tty_t *tty, const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    printf("remote: can't open %s\n", path);
    return 1;
  }
  size_t cap = 16384, len = 0;
  uint8_t *data = malloc(cap);
  for (;;) {
    if (!data) {
      close(fd);
      printf("remote: out of memory\n");
      return 1;
    }
    if (len == cap) {
      uint8_t *more = realloc(data, cap * 2);
      if (!more) {
        free(data);
        data = NULL;
        continue;
      }
      data = more;
      cap *= 2;
    }
    int n = read(fd, data + len, cap - len);
    if (n <= 0) {
      break;
    }
    len += (size_t)n;
  }
  close(fd);
  size_t b64_len = 0;
  mbedtls_base64_encode(NULL, 0, &b64_len, data, len);
  char *b64 = malloc(b64_len + 1);
  if (!b64 || mbedtls_base64_encode((unsigned char *)b64, b64_len + 1, &b64_len, data, len) != 0) {
    free(data);
    free(b64);
    printf("remote: out of memory\n");
    return 1;
  }
  uint32_t crc = crc32(data, len);
  free(data);

  int cols = macjr_tty_cols(tty) - 1, rows = macjr_tty_rows(tty) - 1;
  size_t per_page = (size_t)cols * (size_t)rows;
  int pages = (int)((b64_len + per_page - 1) / per_page);
  if (pages == 0) {
    pages = 1;
  }
  char line[64];
  int ret = 0;
  for (int pg = 0; pg < pages; pg++) {
    macjr_tty_write(tty, "\x1b[0m\x1b[2J", 8);
    size_t at = (size_t)pg * per_page;
    for (int r = 0; r < rows && at < b64_len; r++) {
      size_t n = b64_len - at < (size_t)cols ? b64_len - at : (size_t)cols;
      int m = snprintf(line, sizeof(line), "\x1b[%d;1H", r + 1);
      macjr_tty_write(tty, line, (size_t)m);
      macjr_tty_write(tty, b64 + at, n);
      at += n;
    }
    int m = snprintf(line, sizeof(line), "\x1b[%d;1H#PAGE %d %d %u %08x", rows + 1, pg + 1, pages,
                     (unsigned)len, (unsigned)crc);
    macjr_tty_write(tty, line, (size_t)m);
    macjr_display_flush(tty);
    int k = sys_getkey();
    if (k == 'q' || k == SYS_KEY_ESC) {
      ret = 1;
      break;
    }
  }
  free(b64);
  macjr_tty_write(tty, "\x1b[2J\x1b[H", 7);
  macjr_display_flush(tty);
  return ret;
}

/* ---- the commands -------------------------------------------------------------- */

static int num(int argc, char **argv, int i) {
  return i < argc ? atoi(argv[i]) : 0;
}

static bool is_num(int argc, char **argv, int i) {
  return i < argc && ((argv[i][0] >= '0' && argv[i][0] <= '9') || argv[i][0] == '-');
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  if (argc < 2) {
    printf("usage: remote to X Y | by DX DY | down|up [r|m] | click|dclick|rclick [X Y]\n"
           "  | drag X Y X2 Y2 | type TEXT | key NAME|CODE | wait MS | shot | get FILE | mem\n");
    return 1;
  }
  for (int i = 1; i < argc; i++) {
    const char *c = argv[i];
    if (!strcmp(c, "to") || !strcmp(c, "by")) {
      int x = num(argc, argv, i + 1), y = num(argc, argv, i + 2);
      i += 2;
      if (c[0] == 't') {
        move_to(x, y);
      } else {
        post(x, y, false);
        s_x = -1;
      }
      sys_delay(STEP_MS);
    } else if (!strcmp(c, "down") || !strcmp(c, "up")) {
      uint8_t b = which(i + 1 < argc ? argv[i + 1] : NULL);
      if (i + 1 < argc && (argv[i + 1][0] == 'r' || argv[i + 1][0] == 'm' || argv[i + 1][0] == 'l')) {
        i++;
      }
      buttons(c[0] == 'd' ? s_buttons | b : s_buttons & ~b);
    } else if (!strcmp(c, "click") || !strcmp(c, "dclick") || !strcmp(c, "rclick")) {
      if (is_num(argc, argv, i + 1) && is_num(argc, argv, i + 2)) {
        move_to(num(argc, argv, i + 1), num(argc, argv, i + 2));
        sys_delay(STEP_MS);
        i += 2;
      }
      uint8_t b = c[0] == 'r' ? MOUSE_RIGHT : MOUSE_LEFT;
      click(b);
      if (c[0] == 'd') {
        sys_delay(60);
        click(b);
      }
    } else if (!strcmp(c, "drag")) {
      int x = num(argc, argv, i + 1), y = num(argc, argv, i + 2);
      int x2 = num(argc, argv, i + 3), y2 = num(argc, argv, i + 4);
      i += 4;
      move_to(x, y);
      sys_delay(STEP_MS);
      buttons(s_buttons | MOUSE_LEFT);
      const int steps = 8;
      for (int s = 1; s <= steps; s++) {
        move_to(x + (x2 - x) * s / steps, y + (y2 - y) * s / steps);
        sys_delay(STEP_MS);
      }
      buttons(s_buttons & ~MOUSE_LEFT);
    } else if (!strcmp(c, "type") && i + 1 < argc) {
      type(argv[++i]);
    } else if (!strcmp(c, "key") && i + 1 < argc) {
      key(key_code(argv[++i]));
    } else if (!strcmp(c, "wait")) {
      sys_delay((unsigned)num(argc, argv, ++i));
    } else if (!strcmp(c, "shot")) {
      key(KEY_MK_F_UPDOWN);
    } else if (!strcmp(c, "mem")) {
        printf("internal %u free; psram %u free\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    } else if (!strcmp(c, "get") && i + 1 < argc) {
      return get(tty, argv[++i]);
    } else {
      printf("remote: what is '%s'?\n", c);
      return 1;
    }
  }
  return 0;
}
