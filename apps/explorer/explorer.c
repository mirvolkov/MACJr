/*
 * EXPLORER.ELF -- the graphic shell: a desktop with windows, in the look of the
 * mid-90s window systems. Programs run in windows: each window is a
 * pseudo-terminal (sys_pty_open(), macjr.h) on a display of the window's
 * own -- a macjr_hal_display_t whose functions draw into the window's
 * pixels in PSRAM -- with a tty of TERM_COLS x TERM_ROWS small (6x12)
 * cells on it, inside a frame with a title bar. The
 * Explorer is a window of the shell's own: the file system as a list of
 * folders and files, from the mount points (/bin, /dev, /sdcard,
 * and /usbflash while a USB flash drive is plugged in, which opens a window
 * of its own and has an icon on the desktop) down. Up to
 * MAX_WINDOWS at a time. A taskbar along the bottom has a button for each
 * window and a clock; there is no start menu yet: programs start from the
 * icons on the desktop, or from the Explorer.
 *
 * Graphic programs (IMAGEVIEWER, LIFE, CAM_VIEWER: the agreed ones that draw on the
 * display HAL) draw on the window's display as they would on the panel;
 * their window is the Explorer's size.
 *
 * One of the agreed exceptions to console-only apps: it draws on the display
 * HAL behind its tty. The whole picture is composed in a framebuffer in PSRAM
 * and only the part that changed is sent to the panel. The panel is the
 * shell's while its tty is in front (macjr_tty_front()); when the monitor, the
 * F window or a notice has been on it, the picture is sent again whole.
 *
 * Mouse (mouse.h mouse_get(): a USB mouse, or apps/remote):
 *   click a window        bring it to the front, its program gets the keys
 *   drag a title bar      move the window
 *   _ / x in a title bar  minimize / close (the program is asked to quit with
 *                         a Cx; killed if it hasn't within CLOSE_MS, or on a
 *                         second click)
 *   a taskbar button      bring its window back, or minimize it
 *   double-click an icon  start its program in a new window
 *   click the desktop     no window has the keys
 *   right button          a menu (as F + В↑ for what has the keys): on a
 *                         program (an icon, an Explorer entry) Open and
 *                         its parameters (MACJR_PARAMS; a <value> asked
 *                         for in a dialog), on any other entry Open, on
 *                         the desktop the F + key chords
 * The tray shows Wi-Fi (gray: off or not connected; else the signal, in
 * arcs and color) and the time.
 * In the Explorer (hidden files left out: names starting with '.', FAT
 * hidden or system): click selects, double-click opens -- a folder in place
 * (".." goes up), a program (.elf) in a new window, a text with TEXTVIEWER,
 * a .py with UPYTHON, a picture (.png .jpg) with IMAGEVIEWER; the scroll bar scrolls (arrows, the track a page,
 * the thumb dragged). Its keys: П->x / x->П a row, - / + a page, ←ШГ /
 * ШГ-> the first / the last, В↑ opens, Cx goes up a folder (at the top,
 * closes the window).
 * Keys go to the program of the window in front. With no window in front:
 * П->x / x->П (Up / Down) pick an icon, В↑ starts it, Cx leaves the shell.
 * A window closes when its program ends -- unless it fails within HOLD_MS
 * (a program that finds the window too small): then its last screen stays,
 * the title saying the exit code, until the window is closed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "keyboard.h"
#include "mouse.h"
#include "macjr.h"
#include "monitor.h"
#include "net.h"
#include "sdcard.h"
#include "usbdev.h"

/* No MACJR_STACK: a stack in PSRAM is out of reach while the flash is read
 * with the cache off, and starting a program in a window reads /bin. */

#define MAX_WINDOWS 4
#define TERM_COLS   35 /* a program window's tty, in cells */
#define TERM_ROWS   12
#define CELL_W      6 /* its glyphs: the tty's small font */
#define CELL_H      12
#define GW          8 /* the shell's own font */
#define GH          16

#define POLL_MS     20  /* the loop: keys, the mouse, the windows */
#define DCLICK_MS   500 /* two clicks this close are a double click */
#define CLOSE_MS    1500 /* a program asked to quit (Cx) has this long before it is killed */
#define HOLD_MS     3000 /* a program failing this soon keeps its window, to show why */

/* ---- colors ---------------------------------------------------------------- */

#define C_DESKTOP  0x008080
#define C_FACE     0xC0C0C0
#define C_LIGHT    0xFFFFFF
#define C_SHADOW   0x808080
#define C_DARK     0x000000
#define C_TITLE    0x000080 /* the active window's title bar */
#define C_TITLE_IN 0x808080 /* an inactive one's */
#define C_TEXT_IN  0xC0C0C0
#define C_SELECT   0x000080

/* ---- geometry ---------------------------------------------------------------- */

#define FRAME   3  /* a window's border */
#define TITLE_H 18 /* its title bar */
#define INSET   2  /* the sunken edge around a client area */
#define BTN_W   16 /* title bar buttons */
#define BTN_H   14
#define TASK_H  28 /* the taskbar */
#define TRAY_W  70 /* the Wi-Fi fan and the clock */
#define ICON    32 /* desktop icons */
#define ICON_CW 72 /* an icon's cell on the desktop */
#define ICON_CH 52

#define TERM_W (2 * FRAME + 2 * INSET + TERM_COLS * CELL_W)
#define TERM_H (2 * FRAME + TITLE_H + 1 + 2 * INSET + TERM_ROWS * CELL_H)

/* The Explorer: a list of FILES_ROWS entries, a scroll bar, a status bar */
#define FILES_ROWS 9
#define ROW_H      16
#define SB_W       16
#define STATUS_H   20
#define FILES_W    (2 * FRAME + 2 * INSET + 20 + 22 * GW + SB_W)
#define FILES_H    (2 * FRAME + TITLE_H + 1 + 2 * INSET + FILES_ROWS * ROW_H + STATUS_H)
#define GFX_W      (FILES_W - 2 * FRAME - 2 * INSET) /* a graphic window's client area: the Explorer's size */
#define GFX_H      (FILES_H - 2 * FRAME - TITLE_H - 1 - 2 * INSET)
#define FILES_MAX  1024 /* entries of a folder shown */
#define PATH_LEN   160

typedef struct {
  int x0, y0, x1, y1; /* x1, y1 exclusive; empty if x0 >= x1 */
} rect_t;

static rect_t rect(int x, int y, int w, int h) {
  return (rect_t){x, y, x + w, y + h};
}

static bool empty(rect_t r) {
  return r.x0 >= r.x1 || r.y0 >= r.y1;
}

static bool inside(rect_t r, int x, int y) {
  return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
}

static rect_t unite(rect_t a, rect_t b) {
  if (empty(a)) return b;
  if (empty(b)) return a;
  return (rect_t){a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1,
                  a.y1 > b.y1 ? a.y1 : b.y1};
}

static rect_t meet(rect_t a, rect_t b) {
  rect_t r = {a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1,
              a.y1 < b.y1 ? a.y1 : b.y1};
  return r;
}

/* ---- state --------------------------------------------------------------- */

typedef void (*icon_fn)(int x, int y);

typedef struct {
  const char *label;
  const char *path; /* NULL: the Explorer */
  icon_fn draw;
} app_t;

/* An Explorer entry. */
enum { E_UP, E_DIR, E_PROG, E_TEXT, E_PY, E_FILE, E_DEV, E_IMAGE, E_AUDIO };
typedef struct {
  char name[64];
  uint32_t size;
  uint8_t kind; /* E_* */
} entry_t;

typedef enum { WK_TERM, WK_FILES } wkind_t;

/* A window's display: the HAL its pty's tty, and a graphic program, draw
 * on (sys_pty_open()). `d` first: the functions get it as the context.
 * They run in the drawing program's task; the shell copies the pixels out
 * when `dirty` says so. */
typedef struct {
  macjr_hal_display_t d;
  int w, h;
  uint8_t *px;         /* w x h, RGB888, PSRAM */
  volatile bool dirty; /* drawn since the shell last looked */
} gfx_t;

typedef struct {
  bool used;
  wkind_t kind;
  int x, y; /* outer top left */
  int w, h;
  bool minimized;
  /* WK_TERM: a program on a pty */
  char label[24];
  sys_pty_t *pty;
  int pid;
  gfx_t *gfx; /* its display */
  bool ended; /* the program failed at once: its last screen stays, for the reason */
  int status;
  unsigned start_ms;
  unsigned closing_ms; /* asked to quit at (never 0), 0: not asked */
  /* WK_FILES: a folder */
  char path[PATH_LEN];
  entry_t *ents; /* PSRAM */
  int n, cap;
  int sel, top;
  bool error;
  int last_row; /* for a double click */
  unsigned last_ms;
} win_t;

typedef enum {
  PRESS_NONE, PRESS_DRAG, PRESS_CLOSE, PRESS_MIN, PRESS_OK, PRESS_SB_UP, PRESS_SB_DOWN, PRESS_THUMB,
  PRESS_ASK_OK, PRESS_ASK_CANCEL
} press_t;

/* A context menu (the right button): what its items do. */
typedef enum { MA_SEP, MA_OPEN, MA_PARAMS, MA_CHORD } menu_act_t;
#define MENU_MAX    18
#define MENU_ITEM_H 18
#define MENU_SEP_H  8
#define INPUT_MAX   64

/* A program to start in a window, with the arguments of a MACJR_PARAMS
 * line: its <name=init> words asked for one after another (the input
 * dialog), then started. */
typedef struct {
  char path[PATH_LEN];
  char label[24];
  bool graphic;
  char line[MACJR_PARAMS_MAX + 1]; /* the line, cut up in place as it goes */
  char *at;                        /* the words not looked at yet */
  int argc;
  char *argv[10];
  char buf[MACJR_PARAMS_MAX + 8 * INPUT_MAX];
  size_t used;
} launch_t;

static struct {
  macjr_tty_t *tty;
  macjr_hal_display_t *d;
  int w, h;    /* the screen */
  int desk_h;  /* above the taskbar */
  uint8_t *fb; /* w * h * 3: the picture, RGB888 */
  rect_t clip; /* where drawing goes */
  rect_t dirty;
  bool own;        /* the panel shows the shell */
  uint32_t frames; /* hal->frames of the shell's last frame */

  win_t win[MAX_WINDOWS];
  int z[MAX_WINDOWS]; /* window slots, bottom to top */
  int nz;
  int focus; /* the window that gets the keys, -1: the desktop */
  int cascade;

  int icon_sel; /* -1: none */
  int last_click_icon;
  unsigned last_click_ms;

  usb_flash_state_t flash; /* as last seen */

  int mx, my; /* the pointer */
  uint8_t buttons;
  press_t press; /* what the left button went down on */
  int press_win;
  int drag_dx, drag_dy;
  bool press_over; /* the pointer is still over the button pressed */
  bool eat_up;     /* the button going up belongs to the press that closed the menu */

  bool msg_on; /* the message box */
  char msg_title[24];
  char msg_text[2][40];

  struct { /* the context menu */
    bool on;
    int x, y, w, h;
    int n, sel;
    char label[MENU_MAX][40];
    uint8_t act[MENU_MAX]; /* menu_act_t */
    int arg[MENU_MAX];     /* MA_PARAMS: the line; MA_CHORD: the key */
    int win, icon;         /* MA_OPEN: the files window's entry, or the desktop icon */
    char path[PATH_LEN];   /* MA_PARAMS: the program */
    char tlabel[24];
    bool graphic;
    char params[MACJR_PARAMS_MAX + 1];
    char *lines[MENU_MAX];
  } menu;

  struct { /* the input dialog: a value for a program's parameter */
    bool on;
    char title[24];
    char text[INPUT_MAX];
  } ask;
  launch_t launch;

  int chord; /* an F + key chord to send once the menu is off the screen */
  int wifi;  /* the tray's Wi-Fi: -1 off, else the arcs lit (0-3) */
  uint32_t wifi_rgb;
  unsigned wifi_ms;

  int clock_min;
  bool quit;
} G;

/* ---- drawing into the framebuffer ------------------------------------------------- */

static void fill(int x, int y, int w, int h, uint32_t c) {
  rect_t r = meet(rect(x, y, w, h), G.clip);
  if (empty(r)) {
    return;
  }
  uint8_t r8 = (uint8_t)(c >> 16), g8 = (uint8_t)(c >> 8), b8 = (uint8_t)c;
  for (int yy = r.y0; yy < r.y1; yy++) {
    uint8_t *p = G.fb + ((size_t)yy * G.w + r.x0) * 3;
    for (int n = r.x1 - r.x0; n > 0; n--) {
      *p++ = r8;
      *p++ = g8;
      *p++ = b8;
    }
  }
}

static void pixel(int x, int y, uint32_t c) {
  if (inside(G.clip, x, y)) {
    uint8_t *p = G.fb + ((size_t)y * G.w + x) * 3;
    p[0] = (uint8_t)(c >> 16);
    p[1] = (uint8_t)(c >> 8);
    p[2] = (uint8_t)c;
  }
}

/* An 8x16 glyph; `opaque`: its background too. */
static void glyph(int x, int y, uint8_t ch, uint32_t fg, uint32_t bg, bool opaque) {
  if (empty(meet(rect(x, y, GW, GH), G.clip))) {
    return;
  }
  const uint8_t *bits = macjr_font_builtin_8x16[ch];
  for (int row = 0; row < GH; row++) {
    for (int col = 0; col < GW; col++) {
      if (bits[row] & (0x80u >> col)) {
        pixel(x + col, y + row, fg);
      } else if (opaque) {
        pixel(x + col, y + row, bg);
      }
    }
  }
}

/* Text on one line, at most `max_px` wide (cut with "..": "Shel.."). */
static void text(int x, int y, const char *s, int max_px, uint32_t fg) {
  int n = (int)strlen(s), fit = max_px / GW;
  bool cut = n > fit;
  if (cut) {
    n = fit >= 2 ? fit - 2 : 0;
  }
  for (int i = 0; i < n; i++) {
    glyph(x + i * GW, y, (uint8_t)s[i], fg, 0, false);
  }
  for (int i = 0; cut && i < 2 && i < fit; i++) {
    glyph(x + (n + i) * GW, y, '.', fg, 0, false);
  }
}

static int text_w(const char *s) {
  return (int)strlen(s) * GW;
}

/* Two-pixel 3D edge: outer and inner lines, top-left and bottom-right. */
static void edge(int x, int y, int w, int h, uint32_t tl_out, uint32_t br_out, uint32_t tl_in, uint32_t br_in) {
  fill(x, y, w, 1, tl_out);
  fill(x, y, 1, h, tl_out);
  fill(x, y + h - 1, w, 1, br_out);
  fill(x + w - 1, y, 1, h, br_out);
  fill(x + 1, y + 1, w - 2, 1, tl_in);
  fill(x + 1, y + 1, 1, h - 2, tl_in);
  fill(x + 1, y + h - 2, w - 2, 1, br_in);
  fill(x + w - 2, y + 1, 1, h - 2, br_in);
}

static void raised(int x, int y, int w, int h) {
  edge(x, y, w, h, C_LIGHT, C_DARK, C_FACE, C_SHADOW);
}

static void sunken(int x, int y, int w, int h) {
  edge(x, y, w, h, C_SHADOW, C_LIGHT, C_DARK, C_FACE);
}

/* A push button, face and edge; `down`: pressed in. */
static void button(int x, int y, int w, int h, bool down) {
  fill(x, y, w, h, C_FACE);
  if (down) {
    edge(x, y, w, h, C_DARK, C_LIGHT, C_SHADOW, C_FACE);
  } else {
    raised(x, y, w, h);
  }
}

/* Pixel art from strings: 'X' black, 'o' white, 'g' gray, 'G' dark gray,
 * 'r' red, 'n' green, 'y' yellow, 'Y' folder yellow, 'd' its shade, 'b' blue,
 * anything else see-through. */
static void art(int x, int y, const char *const *rows, int n) {
  for (int r = 0; r < n; r++) {
    for (int c = 0; rows[r][c]; c++) {
      uint32_t col;
      switch (rows[r][c]) {
      case 'X': col = 0x000000; break;
      case 'o': col = 0xFFFFFF; break;
      case 'g': col = C_FACE; break;
      case 'G': col = C_SHADOW; break;
      case 'r': col = 0xFF0000; break;
      case 'n': col = 0x00A000; break;
      case 'y': col = 0xFFFF00; break;
      case 'Y': col = 0xFFE080; break;
      case 'd': col = 0xC0A000; break;
      case 'b': col = 0x000080; break;
      case 'B': col = 0x306998; break; /* a Python script's blue and yellow */
      case 'P': col = 0xFFD43B; break;
      default: continue;
      }
      pixel(x + c, y + r, col);
    }
  }
}

/* ---- icons (32 x 32) ----------------------------------------------------- */

static void icon_explorer(int x, int y) {
  static const char *const folder[] = {
      "",
      "",
      "",
      "    XXXXXXXXX",
      "   XYYYYYYYYYX",
      "  XYYYYYYYYYYYX",
      " XXXXXXXXXXXXXXXXXXXXXXXXXX",
      " XoYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XYYYYYYYYYYYYYYYYYYYYYYYYdX",
      " XddddddddddddddddddddddddddX",
      "  XXXXXXXXXXXXXXXXXXXXXXXXXX",
  };
  art(x + 2, y + 2, folder, 22);
  /* a magnifying glass over it */
  static const char *const glass[] = {
      "  XXXX",
      " XooooX",
      "XoooooGX",
      "XooooGGX",
      "XoooGGGX",
      " XGGGGX",
      "  XXXXXX",
      "       XXX",
      "        XXX",
      "         XX",
  };
  art(x + 16, y + 16, glass, 10);
}

static void icon_shell(int x, int y) {
  fill(x + 2, y + 3, 28, 21, C_FACE); /* the monitor */
  raised(x + 2, y + 3, 28, 21);
  fill(x + 5, y + 6, 22, 15, C_DARK);
  static const char *const prompt[] = {
      "n...",
      ".n..",
      "..n.",
      ".n..",
      "n...    nnnn",
  };
  art(x + 8, y + 9, prompt, 5);
  fill(x + 12, y + 24, 8, 3, C_SHADOW); /* the stand */
  fill(x + 7, y + 27, 18, 3, C_FACE);
  fill(x + 7, y + 29, 18, 1, C_DARK);
}

static void icon_calc(int x, int y) {
  fill(x + 4, y + 1, 24, 30, 0x302820); /* the case */
  edge(x + 4, y + 1, 24, 30, C_SHADOW, C_DARK, 0x605850, 0x201810);
  fill(x + 7, y + 4, 18, 6, C_DARK);    /* the display */
  static const char *const digits[] = {"nn n nn", "n  n  n", "nn n nn"};
  art(x + 10, y + 5, digits, 3);
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      uint32_t key = c == 3 ? 0xAA5500 : r == 0 ? 0x808080 : C_FACE;
      fill(x + 7 + c * 5, y + 13 + r * 4, 3, 2, key);
    }
  }
}

static void icon_timer(int x, int y) {
  static const char *const clock[] = {
      "           XXXXXXXXX            ",
      "         XXoooooooooXX          ",
      "       XXoooooooooooooXX        ",
      "      XoooooooXoooooooooX       ",
      "     XooooooooXooooooooooX      ",
      "    XoooXoooooXoooooooXoooX     ",
      "    XoooooooooXoooooooooooX     ",
      "   XooooooooooXooooooooooooX    ",
      "   XooooooooooXooooooooooooX    ",
      "  XoooooooooooXoooooooooooooX   ",
      "  XoXXoooooooXXXooooooooXXooX   ",
      "  XoooooooooooXXXXXXXooooooooX  ",
      "  XoooooooooooooooooooooooooX   ",
      "   XooooooooooooooooooooooooX   ",
      "   XoooooooooooooooooooooooX    ",
      "    XoooXoooooXooooooXoooooX    ",
      "    XooooooooooooooooooooooX    ",
      "     XoooooooooXooooooooooX     ",
      "      XoooooooooooooooooXX      ",
      "       XXoooooooooooooXX        ",
      "         XXoooooooooXX          ",
      "           XXXXXXXXX            ",
  };
  fill(x + 13, y + 2, 7, 3, 0xAA0000); /* the button on top */
  art(x, y + 5, clock, 22);
  fill(x + 6, y + 27, 4, 3, C_SHADOW); /* feet */
  fill(x + 22, y + 27, 4, 3, C_SHADOW);
}

static void icon_monitor(int x, int y) {
  fill(x + 2, y + 3, 28, 26, C_FACE);
  raised(x + 2, y + 3, 28, 26);
  fill(x + 5, y + 6, 22, 20, C_DARK);
  static const uint8_t load[] = {3, 5, 4, 8, 12, 9, 14, 11, 6, 7}; /* a CPU graph */
  for (int i = 0; i < (int)sizeof(load); i++) {
    fill(x + 6 + i * 2, y + 25 - load[i], 2, load[i], load[i] > 10 ? 0xAA5500 : 0x00AA00);
  }
}

static void icon_flash(int x, int y) {
  fill(x + 10, y + 1, 12, 10, C_FACE); /* the plug */
  edge(x + 10, y + 1, 12, 10, C_LIGHT, C_DARK, C_FACE, C_SHADOW);
  fill(x + 13, y + 4, 2, 3, C_DARK);
  fill(x + 17, y + 4, 2, 3, C_DARK);
  fill(x + 7, y + 11, 18, 20, 0x0055AA); /* the case */
  edge(x + 7, y + 11, 18, 20, C_LIGHT, C_DARK, 0x55AAFF, 0x003366);
  fill(x + 10, y + 15, 12, 8, C_LIGHT); /* the label */
  fill(x + 12, y + 17, 8, 1, C_SHADOW);
  fill(x + 12, y + 20, 6, 1, C_SHADOW);
  fill(x + 14, y + 26, 4, 2, 0x00FF00); /* the lamp */
}

/* What the desktop offers. Programs built for any tty size, which lay out
 * in the window's TERM_COLS x TERM_ROWS. */
static const app_t s_apps[] = {
    {"Explorer", NULL, icon_explorer},
    {"Shell", "/bin/sh.elf", icon_shell},
    {"MK-52", "/bin/mk52.elf", icon_calc},
    {"Timer", "/bin/countdown_timer.elf", icon_timer},
    {"Monitor", "/bin/monitor.elf", icon_monitor},
};
#define N_APPS ((int)(sizeof(s_apps) / sizeof(s_apps[0])))

/* One more icon after them while a USB flash drive is mounted: its files. */
static const app_t s_flash_icon = {"Flash", NULL, icon_flash};
#define FLASH_ICON N_APPS

static int n_icons(void) {
  return N_APPS + (G.flash == USB_FLASH_MOUNTED ? 1 : 0);
}

static const app_t *icon_app(int i) {
  return i == FLASH_ICON ? &s_flash_icon : &s_apps[i];
}

/* Icon i's cell on the desktop: columns from the left, top to bottom. */
static rect_t icon_cell(int i) {
  int per_col = (G.desk_h - 2) / ICON_CH;
  if (per_col < 1) {
    per_col = 1;
  }
  return rect(4 + (i / per_col) * ICON_CW, 2 + (i % per_col) * ICON_CH, ICON_CW, ICON_CH);
}

static void draw_icon(int i) {
  rect_t c = icon_cell(i);
  int ix = c.x0 + (ICON_CW - ICON) / 2, iy = c.y0;
  icon_app(i)->draw(ix, iy);
  const char *label = icon_app(i)->label;
  int tw = text_w(label);
  if (tw > ICON_CW - 2) {
    tw = ICON_CW - 2;
  }
  int tx = c.x0 + (ICON_CW - tw) / 2, ty = iy + ICON + 4;
  if (G.icon_sel == i) {
    fill(tx - 1, ty, tw + 2, GH, C_SELECT);
    for (int k = 0; k < tw + 2; k += 2) { /* the dotted focus edge */
      pixel(tx - 1 + k, ty, C_LIGHT);
      pixel(tx - 1 + k, ty + GH - 1, C_LIGHT);
    }
  }
  text(tx, ty, label, ICON_CW - 2, C_LIGHT);
}

/* ---- windows ------------------------------------------------------------ */

static rect_t win_rect(const win_t *w) {
  return rect(w->x, w->y, w->w, w->h);
}

static rect_t title_rect(const win_t *w) {
  return rect(w->x + FRAME, w->y + FRAME, w->w - 2 * FRAME, TITLE_H);
}

static rect_t close_rect(const win_t *w) {
  rect_t t = title_rect(w);
  return rect(t.x1 - 2 - BTN_W, t.y0 + 2, BTN_W, BTN_H);
}

static rect_t min_rect(const win_t *w) {
  rect_t c = close_rect(w);
  return rect(c.x0 - 2 - BTN_W, c.y0, BTN_W, BTN_H);
}

/* Where the client area starts: a program window's display, a files window's list. */
static int client_x(const win_t *w) {
  return w->x + FRAME + INSET;
}

static int client_y(const win_t *w) {
  return w->y + FRAME + TITLE_H + 1 + INSET;
}

static void mark(rect_t r) {
  G.dirty = unite(G.dirty, meet(r, rect(0, 0, G.w, G.h)));
}

static void mark_all(void) {
  mark(rect(0, 0, G.w, G.h));
}

static void mark_win(const win_t *w) {
  if (!w->minimized) {
    mark(win_rect(w));
  }
}

/* The title bar's text, or the taskbar button's (`short_`). */
static void win_title(const win_t *w, char *buf, size_t len, bool short_) {
  if (w->kind == WK_FILES) {
    const char *base = strrchr(w->path, '/');
    base = base && base[1] ? base + 1 : w->path;
    snprintf(buf, len, short_ ? "%s" : "Exploring - %s", short_ ? base : w->path);
  } else if (w->ended) {
    snprintf(buf, len, "%s (exit %d)", w->label, w->status);
  } else {
    snprintf(buf, len, "%s", w->label);
  }
}

static void draw_title_buttons(const win_t *w, int slot) {
  rect_t c = close_rect(w), m = min_rect(w);
  bool c_down = G.press == PRESS_CLOSE && G.press_win == slot && G.press_over;
  bool m_down = G.press == PRESS_MIN && G.press_win == slot && G.press_over;
  button(c.x0, c.y0, BTN_W, BTN_H, c_down);
  button(m.x0, m.y0, BTN_W, BTN_H, m_down);
  static const char *const x_mark[] = {
      "XX    XX", ".XX  XX.", "..XXXX..", "...XX...", "..XXXX..", ".XX  XX.", "XX    XX",
  };
  art(c.x0 + 4 + c_down, c.y0 + 3 + c_down, x_mark, 7);
  fill(m.x0 + 4 + m_down, m.y0 + 9 + m_down, 6, 2, C_DARK); /* _ */
}

/* The client area of a program window: its display. */
static rect_t client_rect(const win_t *w) {
  return rect(client_x(w), client_y(w), w->gfx->w, w->gfx->h);
}

static void draw_term(const win_t *w) {
  rect_t cr = client_rect(w);
  sunken(cr.x0 - INSET, cr.y0 - INSET, cr.x1 - cr.x0 + 2 * INSET, cr.y1 - cr.y0 + 2 * INSET);
  rect_t r = meet(cr, meet(G.clip, rect(0, 0, G.w, G.h)));
  for (int y = r.y0; y < r.y1; y++) {
    memcpy(G.fb + ((size_t)y * G.w + r.x0) * 3, w->gfx->px + ((size_t)(y - cr.y0) * w->gfx->w + (r.x0 - cr.x0)) * 3,
           (size_t)(r.x1 - r.x0) * 3);
  }
}

/* ---- the files window (the explorer) ---------------------------------------- */

/* Its parts: the list of entries, the scroll bar right of it, the status
 * bar along the bottom. */
static rect_t list_rect(const win_t *w) {
  return rect(client_x(w), client_y(w), w->w - 2 * FRAME - 2 * INSET - SB_W, FILES_ROWS * ROW_H);
}

static rect_t sb_rect(const win_t *w) {
  rect_t l = list_rect(w);
  return rect(l.x1, l.y0, SB_W, l.y1 - l.y0);
}

static rect_t status_rect(const win_t *w) {
  rect_t l = list_rect(w);
  return rect(w->x + FRAME, l.y1 + INSET + 2, w->w - 2 * FRAME, STATUS_H - 2);
}

static int max_top(const win_t *w) {
  return w->n > FILES_ROWS ? w->n - FILES_ROWS : 0;
}

/* The thumb of the scroll bar, empty when everything fits. */
static rect_t thumb_rect(const win_t *w) {
  rect_t sb = sb_rect(w);
  int t0 = sb.y0 + SB_W, th = sb.y1 - SB_W - t0, mt = max_top(w);
  if (mt == 0 || th <= 0) {
    return rect(0, 0, 0, 0);
  }
  int h = th * FILES_ROWS / w->n;
  if (h < 8) h = 8;
  return rect(sb.x0, t0 + (th - h) * w->top / mt, SB_W, h);
}

/* "4.4K": a size in at most 5 characters. */
static void fmt_size(uint32_t n, char *buf, size_t len) {
  if (n < 1000) {
    snprintf(buf, len, "%uB", (unsigned)n);
  } else if (n < 10 * 1024) {
    snprintf(buf, len, "%u.%uK", (unsigned)(n / 1024), (unsigned)(n % 1024 * 10 / 1024));
  } else if (n < 1000 * 1024) {
    snprintf(buf, len, "%uK", (unsigned)(n / 1024));
  } else if (n < 10 * 1024 * 1024) {
    snprintf(buf, len, "%u.%uM", (unsigned)(n >> 20), (unsigned)((n & 0xFFFFF) * 10 >> 20));
  } else {
    snprintf(buf, len, "%uM", (unsigned)(n >> 20));
  }
}

/* Small icons, 16 x 16. */
static void small_icon(int x, int y, uint8_t kind) {
  static const char *const folder[] = {
      "",
      "",
      "  XXXXX",
      " XYYYYYX",
      "XXXXXXXXXXXXXX",
      "XoYYYYYYYYYYYdX",
      "XYYYYYYYYYYYYdX",
      "XYYYYYYYYYYYYdX",
      "XYYYYYYYYYYYYdX",
      "XYYYYYYYYYYYYdX",
      "XYYYYYYYYYYYYdX",
      "XYYYYYYYYYYYYdX",
      "XddddddddddddddX",
      " XXXXXXXXXXXXXX",
  };
  static const char *const up[] = {
      "",
      "",
      "  XXXXX",
      " XYYYYYX",
      "XXXXXXXXXXXXXX",
      "XoYYYYYXYYYYYdX",
      "XYYYYYXXXYYYYdX",
      "XYYYYXXXXXYYYdX",
      "XYYYYYYXYYYYYdX",
      "XYYYYYYXYYYYYdX",
      "XYYYYYYXXXXYYdX",
      "XYYYYYYYYYYYYdX",
      "XddddddddddddddX",
      " XXXXXXXXXXXXXX",
  };
  static const char *const page[] = {
      " XXXXXXXX",
      " XooooooXX",
      " XooooooXoX",
      " XooooooXXXX",
      " XoGGGGGoooX",
      " XoooooooooX",
      " XoGGGGGGGoX",
      " XoooooooooX",
      " XoGGGGGGGoX",
      " XoooooooooX",
      " XoGGGGGoooX",
      " XoooooooooX",
      " XoooooooooX",
      " XXXXXXXXXXX",
  };
  static const char *const prog[] = {
      "",
      "XXXXXXXXXXXXXX",
      "XbbbbbbbbbboXX",
      "XbbbbbbbbbbbbX",
      "XoooooooooooooX",
      "XoggggggggggoX",
      "XogXXXXXXXXgoX",
      "XogXnnXXXXXgoX",
      "XogXXXXXXXXgoX",
      "XogXXXXXXXXgoX",
      "XoggggggggggoX",
      "XoooooooooooooX",
      "XXXXXXXXXXXXXX",
  };
  static const char *const dev[] = {
      "",
      "",
      "   G G G G G",
      "   G G G G G",
      "  XXXXXXXXXXX",
      "  XGGGGGGGGGX",
      "  XGGGGGGGGGX",
      "  XGGGoooGGGX",
      "  XGGGGGGGGGX",
      "  XGGGGGGGGGX",
      "  XXXXXXXXXXX",
      "   G G G G G",
      "   G G G G G",
  };
  static const char *const picture[] = {
      "",
      "XXXXXXXXXXXXXX",
      "XbbbbbbbbbbbbX",
      "XbbbbbbbbyybbX",
      "XbbbbbbbbyybbX",
      "XbbbbnbbbbbbbX",
      "XbbbnnnbbbbbbX",
      "XbbnnnnnbbnbbX",
      "XbnnnnnnnnnnbX",
      "XnnnnnnnnnnnnX",
      "XnnnnnnnnnnnnX",
      "XXXXXXXXXXXXXX",
  };
  static const char *const note[] = {
      "",
      "      XXXXXXXX",
      "      XbbbbbbX",
      "      XXXXXXXX",
      "      X      X",
      "      X      X",
      "      X      X",
      "      X      X",
      "   XXXX   XXXX",
      "  XbbbX  XbbbX",
      "  XbbbX  XbbbX",
      "   XXX    XXX",
  };
  static const char *const script[] = { /* a page with two snakes: blue and yellow, an eye each */
      " XXXXXXXX",
      " XooooooXX",
      " XooooooXoX",
      " XoBBBBoXXXX",
      " XBoBBBBoooX",
      " XBBBBBBoooX",
      " XoooBBBPPoX",
      " XoBBBBPPPoX",
      " XoBBPPPPPPX",
      " XoooPPPPPPX",
      " XoooPPPPoPX",
      " XooooPPPPoX",
      " XoooooooooX",
      " XXXXXXXXXXX",
  };
  switch (kind) {
  case E_PY: art(x, y, script, 14); break;
  case E_IMAGE: art(x + 1, y, picture, 12); break;
  case E_AUDIO: art(x, y, note, 12); break;
  case E_UP: art(x, y, up, 14); break;
  case E_DIR: art(x, y, folder, 14); break;
  case E_PROG: art(x, y, prog, 13); break;
  case E_DEV: art(x, y, dev, 13); break;
  default: art(x, y, page, 14); break;
  }
}

static void draw_scrollbar(const win_t *w) {
  rect_t sb = sb_rect(w);
  for (int yy = sb.y0; yy < sb.y1; yy++) { /* the checkered track */
    for (int xx = sb.x0; xx < sb.x1; xx++) {
      pixel(xx, yy, ((xx ^ yy) & 1) ? C_LIGHT : C_FACE);
    }
  }
  static const char *const up[] = {"   X", "  XXX", " XXXXX", "XXXXXXX"};
  static const char *const down[] = {"XXXXXXX", " XXXXX", "  XXX", "   X"};
  bool up_down = G.press == PRESS_SB_UP && G.press_win == (int)(w - G.win) && G.press_over;
  bool dn_down = G.press == PRESS_SB_DOWN && G.press_win == (int)(w - G.win) && G.press_over;
  button(sb.x0, sb.y0, SB_W, SB_W, up_down);
  art(sb.x0 + 4 + up_down, sb.y0 + 6 + up_down, up, 4);
  button(sb.x0, sb.y1 - SB_W, SB_W, SB_W, dn_down);
  art(sb.x0 + 4 + dn_down, sb.y1 - SB_W + 6 + dn_down, down, 4);
  rect_t t = thumb_rect(w);
  if (!empty(t)) {
    button(t.x0, t.y0, t.x1 - t.x0, t.y1 - t.y0, false);
  }
}

static void draw_files(const win_t *w, bool active) {
  rect_t l = list_rect(w), sb = sb_rect(w), st = status_rect(w);
  sunken(l.x0 - INSET, l.y0 - INSET, sb.x1 - l.x0 + 2 * INSET, l.y1 - l.y0 + 2 * INSET);
  fill(l.x0, l.y0, l.x1 - l.x0, l.y1 - l.y0, C_LIGHT);
  int size_w = 5 * GW, name_x = l.x0 + 20, name_w = l.x1 - 4 - size_w - 4 - name_x;
  for (int i = 0; i < FILES_ROWS && w->top + i < w->n; i++) {
    const entry_t *e = &w->ents[w->top + i];
    int y = l.y0 + i * ROW_H;
    if (empty(meet(rect(l.x0, y, l.x1 - l.x0, ROW_H), G.clip))) {
      continue;
    }
    small_icon(l.x0 + 2, y + 1, e->kind);
    bool sel = w->top + i == w->sel;
    int tw = text_w(e->name) < name_w ? text_w(e->name) : name_w;
    if (sel) {
      fill(name_x - 2, y, tw + 4, ROW_H, active ? C_SELECT : C_FACE);
    }
    text(name_x, y, e->name, name_w, sel && active ? C_LIGHT : C_DARK);
    if (e->kind != E_DIR && e->kind != E_UP && e->kind != E_DEV) {
      char size[12];
      fmt_size(e->size, size, sizeof(size));
      text(l.x1 - 4 - text_w(size), y, size, size_w, C_SHADOW);
    }
  }
  draw_scrollbar(w);
  sunken(st.x0, st.y0, st.x1 - st.x0, st.y1 - st.y0);
  char line[40];
  if (w->error) {
    snprintf(line, sizeof(line), "Cannot read this folder");
  } else {
    int n = w->n - (w->n > 0 && w->ents[0].kind == E_UP);
    snprintf(line, sizeof(line), "%d object%s", n, n == 1 ? "" : "s");
  }
  text(st.x0 + 4, st.y0, line, st.x1 - st.x0 - 8, C_DARK);
}

static void draw_window(int slot) {
  const win_t *w = &G.win[slot];
  if (empty(meet(win_rect(w), G.clip))) {
    return;
  }
  fill(w->x, w->y, w->w, w->h, C_FACE);
  edge(w->x, w->y, w->w, w->h, C_FACE, C_DARK, C_LIGHT, C_SHADOW);
  rect_t t = title_rect(w);
  bool active = G.focus == slot;
  fill(t.x0, t.y0, t.x1 - t.x0, TITLE_H, active ? C_TITLE : C_TITLE_IN);
  rect_t m = min_rect(w);
  char title[48];
  win_title(w, title, sizeof(title), false);
  text(t.x0 + 3, t.y0 + 1, title, m.x0 - t.x0 - 6, active ? C_LIGHT : C_TEXT_IN);
  draw_title_buttons(w, slot);
  if (w->kind == WK_FILES) {
    draw_files(w, active);
  } else {
    draw_term(w);
  }
}

static void gfx_free(gfx_t *g); /* with the window display, below */

/* ---- the taskbar ---------------------------------------------------------- */

static int n_windows(void) {
  int n = 0;
  for (int i = 0; i < MAX_WINDOWS; i++) {
    n += G.win[i].used;
  }
  return n;
}

/* Button k of the taskbar (k-th open window, in slot order). */
static rect_t task_button(int k, int n) {
  int x = 4, right = G.w - 4 - TRAY_W - 4;
  int bw = n > 0 ? (right - x - 3 * (n - 1)) / n : 0;
  if (bw > 104) {
    bw = 104;
  }
  return rect(x + k * (bw + 3), G.h - TASK_H + 4, bw, TASK_H - 6);
}

static rect_t tray_rect(void) {
  return rect(G.w - 4 - TRAY_W, G.h - TASK_H + 4, TRAY_W, TASK_H - 6);
}

/* The Wi-Fi fan, 13 x 8: '1'-'3' its arcs, inner to outer, 'd' the dot.
 * Off (or not connected): all gray. Connected: the dot and as many arcs
 * as the signal has, in its color; the rest gray. */
static void draw_wifi(int x, int y) {
  static const char *const fan[] = {
      "   3333333", " 33       33", "3   22222   3", "  22     22", " 2  11111  2", "   1     1", "     ddd",
      "     ddd",
  };
  for (int r = 0; r < 8; r++) {
    for (int c = 0; fan[r][c]; c++) {
      char k = fan[r][c];
      if (k == ' ') {
        continue;
      }
      bool lit = G.wifi >= 0 && (k == 'd' || k - '0' <= G.wifi);
      pixel(x + c, y + r, lit ? G.wifi_rgb : C_SHADOW);
    }
  }
}

/* Read the Wi-Fi's state now and then: the fan follows it. */
static void poll_wifi(void) {
  unsigned now = sys_millis();
  if (G.wifi_ms && now - G.wifi_ms < 2000) {
    return;
  }
  G.wifi_ms = now | 1;
  int8_t rssi = 0;
  int level = -1;
  uint32_t rgb = C_SHADOW;
  if (net_wifi_rssi(&rssi)) {
    level = rssi >= -60 ? 3 : rssi >= -70 ? 2 : rssi >= -80 ? 1 : 0;
    rgb = rssi >= -60 ? 0x00A000 : rssi >= -70 ? 0x80A000 : rssi >= -80 ? 0xD09000 : 0xC00000;
  }
  if (level != G.wifi || rgb != G.wifi_rgb) {
    G.wifi = level;
    G.wifi_rgb = rgb;
    mark(tray_rect());
  }
}

static void draw_taskbar(void) {
  int y0 = G.h - TASK_H;
  if (empty(meet(rect(0, y0, G.w, TASK_H), G.clip))) {
    return;
  }
  fill(0, y0, G.w, TASK_H, C_FACE);
  fill(0, y0 + 1, G.w, 1, C_LIGHT);
  int n = n_windows(), k = 0;
  for (int i = 0; i < MAX_WINDOWS; i++) {
    const win_t *w = &G.win[i];
    if (!w->used) {
      continue;
    }
    rect_t b = task_button(k++, n);
    bool down = G.focus == i;
    button(b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0, down);
    if (down) { /* the pressed one has a checkered face */
      for (int yy = b.y0 + 2; yy < b.y1 - 1; yy++) {
        for (int xx = b.x0 + 2 + ((yy ^ b.y0) & 1); xx < b.x1 - 1; xx += 2) {
          pixel(xx, yy, C_LIGHT);
        }
      }
    }
    char title[48];
    win_title(w, title, sizeof(title), true);
    text(b.x0 + 5 + down, b.y0 + 3 + down, title, b.x1 - b.x0 - 2 * 5, C_DARK);
  }
  rect_t t = tray_rect();
  sunken(t.x0, t.y0, t.x1 - t.x0, t.y1 - t.y0);
  draw_wifi(t.x0 + 4, t.y0 + 6);
  time_t now = time(NULL);
  struct tm *tm = localtime(&now);
  char clock[8];
  snprintf(clock, sizeof(clock), "%02d:%02d", tm ? tm->tm_hour : 0, tm ? tm->tm_min : 0);
  text(t.x1 - 4 - text_w(clock), t.y0 + 3, clock, TRAY_W, C_DARK);
}

/* ---- the message box --------------------------------------------------------- */

static rect_t msg_rect(void) {
  int tw = text_w(G.msg_text[0]), tw2 = text_w(G.msg_text[1]);
  int w = (tw > tw2 ? tw : tw2) + 24;
  int min_w = text_w(G.msg_title) + 2 * FRAME + 8 + BTN_W + 8;
  if (w < min_w) w = min_w;
  if (w < 160) w = 160;
  if (w > G.w - 8) w = G.w - 8;
  int h = 2 * FRAME + TITLE_H + 8 + 2 * GH + 8 + 23 + 8;
  return rect((G.w - w) / 2, (G.desk_h - h) / 2, w, h);
}

static rect_t msg_ok_rect(void) {
  rect_t m = msg_rect();
  return rect(m.x0 + (m.x1 - m.x0 - 72) / 2, m.y1 - FRAME - 8 - 23, 72, 23);
}

static void draw_msg(void) {
  if (!G.msg_on) {
    return;
  }
  rect_t m = msg_rect();
  int w = m.x1 - m.x0, h = m.y1 - m.y0;
  fill(m.x0, m.y0, w, h, C_FACE);
  edge(m.x0, m.y0, w, h, C_FACE, C_DARK, C_LIGHT, C_SHADOW);
  fill(m.x0 + FRAME, m.y0 + FRAME, w - 2 * FRAME, TITLE_H, C_TITLE);
  text(m.x0 + FRAME + 3, m.y0 + FRAME + 1, G.msg_title, w - 2 * FRAME - 6, C_LIGHT);
  int ty = m.y0 + FRAME + TITLE_H + 8;
  for (int i = 0; i < 2; i++) {
    text(m.x0 + 12, ty + i * GH, G.msg_text[i], w - 24, C_DARK);
  }
  rect_t ok = msg_ok_rect();
  bool down = G.press == PRESS_OK && G.press_over;
  button(ok.x0, ok.y0, ok.x1 - ok.x0, ok.y1 - ok.y0, down);
  fill(ok.x0 - 1, ok.y0 - 1, ok.x1 - ok.x0 + 2, 1, C_DARK); /* the default button's black ring */
  fill(ok.x0 - 1, ok.y1, ok.x1 - ok.x0 + 2, 1, C_DARK);
  fill(ok.x0 - 1, ok.y0, 1, ok.y1 - ok.y0, C_DARK);
  fill(ok.x1, ok.y0, 1, ok.y1 - ok.y0, C_DARK);
  text(ok.x0 + (ok.x1 - ok.x0 - text_w("OK")) / 2 + down, ok.y0 + 3 + down, "OK", 72, C_DARK);
}

static void message(const char *title, const char *line1, const char *line2) {
  if (G.msg_on) {
    mark(msg_rect());
  }
  snprintf(G.msg_title, sizeof(G.msg_title), "%s", title);
  snprintf(G.msg_text[0], sizeof(G.msg_text[0]), "%s", line1 ? line1 : "");
  snprintf(G.msg_text[1], sizeof(G.msg_text[1]), "%s", line2 ? line2 : "");
  G.msg_on = true;
  mark(msg_rect());
}

static void message_close(void) {
  if (G.msg_on) {
    mark(msg_rect());
    G.msg_on = false;
  }
}

/* ---- the pointer ------------------------------------------------------------- */

static const char *const s_arrow[] = {
    "X",           "XX",          "XoX",         "XooX",        "XoooX",      "XooooX",
    "XoooooX",     "XooooooX",    "XoooooooX",   "XooooooooX",  "XoooooXXXXX", "XooXooX",
    "XoX XooX",    "XX  XooX",    "X    XooX",   "     XooX",   "      XX",
};
#define ARROW_W 11
#define ARROW_H 17

static rect_t pointer_rect(void) {
  return rect(G.mx, G.my, ARROW_W, ARROW_H);
}

/* ---- the scene ---------------------------------------------------------------- */

static void draw_menu(void);
static void draw_ask(void);

static void draw_scene(rect_t clip) {
  G.clip = clip;
  fill(0, 0, G.w, G.desk_h, C_DESKTOP);
  for (int i = 0; i < n_icons(); i++) {
    if (!empty(meet(icon_cell(i), clip))) {
      draw_icon(i);
    }
  }
  for (int k = 0; k < G.nz; k++) {
    if (!G.win[G.z[k]].minimized) {
      draw_window(G.z[k]);
    }
  }
  draw_taskbar();
  draw_ask();
  draw_msg();
  draw_menu();
  art(G.mx, G.my, s_arrow, ARROW_H);
}

/* Whether the panel shows the shell: its tty in front, the monitor closed.
 * Coming back to it, or something else having drawn a frame meanwhile (a
 * status badge), means the whole picture again. */
static void check_panel(void) {
  macjr_tty_t *front = macjr_tty_front();
  bool own = (!front || front == G.tty) && !monitor_is_open();
  if (own && (!G.own || G.d->frames != G.frames)) {
    mark_all();
  }
  G.own = own;
}

static void render(void) {
  check_panel();
  if (empty(G.dirty) || !G.own) {
    return;
  }
  /* whole rows: the panel takes them as one transfer per run of rows, the
   * way the console sends its text (narrow pieces, a transfer per row of
   * them, have wedged the panel's DMA) */
  rect_t r = {0, G.dirty.y0, G.w, G.dirty.y1};
  G.dirty = (rect_t){0, 0, 0, 0};
  draw_scene(r);
  macjr_hal_display_t *d = G.d;
  if (d->begin_frame) d->begin_frame(d);
  G.frames = d->frames; /* ours: nobody else draws inside our frame */
  for (int y = r.y0; y < r.y1; y++) {
    d->blit_rgb888(d, r.x0, y, r.x1 - r.x0, 1, G.fb + ((size_t)y * G.w + r.x0) * 3);
  }
  if (d->end_frame) d->end_frame(d);
}

/* ---- window management ---------------------------------------------------------- */

static int top_visible(void) {
  for (int k = G.nz - 1; k >= 0; k--) {
    if (!G.win[G.z[k]].minimized) {
      return G.z[k];
    }
  }
  return -1;
}

static void mark_taskbar(void) {
  mark(rect(0, G.h - TASK_H, G.w, TASK_H));
}

static void set_focus(int slot) {
  if (G.focus == slot) {
    return;
  }
  if (G.focus >= 0 && G.win[G.focus].used) {
    mark_win(&G.win[G.focus]); /* its title, its cursor, its selection */
  }
  G.focus = slot;
  if (slot >= 0) {
    mark_win(&G.win[slot]);
  }
  mark_taskbar();
}

static void raise_win(int slot) {
  int k = 0;
  while (k < G.nz && G.z[k] != slot) {
    k++;
  }
  if (k < G.nz && k != G.nz - 1) {
    memmove(&G.z[k], &G.z[k + 1], (size_t)(G.nz - 1 - k) * sizeof(int));
    G.z[G.nz - 1] = slot;
    mark(win_rect(&G.win[slot]));
  }
  if (G.win[slot].minimized) {
    G.win[slot].minimized = false;
    mark(win_rect(&G.win[slot]));
  }
  set_focus(slot);
}

static void minimize(int slot) {
  win_t *w = &G.win[slot];
  mark_win(w);
  w->minimized = true;
  mark_taskbar();
  if (G.focus == slot) {
    G.focus = -1;
    set_focus(top_visible());
  }
}

static void remove_win(int slot) {
  win_t *w = &G.win[slot];
  if (!w->used) {
    return;
  }
  if (w->kind == WK_TERM) {
    sys_pty_close(w->pty); /* kills the program if it still runs: nobody draws on its display now */
    w->pty = NULL;
    gfx_free(w->gfx);
    w->gfx = NULL;
  } else {
    heap_caps_free(w->ents);
    w->ents = NULL;
  }
  mark_win(w);
  w->used = false;
  int k = 0;
  while (k < G.nz && G.z[k] != slot) {
    k++;
  }
  if (k < G.nz) {
    memmove(&G.z[k], &G.z[k + 1], (size_t)(G.nz - 1 - k) * sizeof(int));
    G.nz--;
  }
  if (G.press_win == slot) {
    G.press = PRESS_NONE;
  }
  mark_taskbar();
  if (G.focus == slot) {
    G.focus = -1;
    set_focus(top_visible());
  }
}

/* Close window `slot` the way its program would end: a terminal window's
 * program is asked first (a Cx, as its own way out), and killed only if it
 * hasn't ended within CLOSE_MS (poll_windows()) -- a killed program can't
 * free what it allocated. Asked twice, or for any other window: at once. */
static void request_close(int slot) {
  win_t *w = &G.win[slot];
  if (w->kind != WK_TERM || w->ended || w->closing_ms) {
    remove_win(slot);
    return;
  }
  sys_pty_key(w->pty, SYS_KEY_ESC);
  w->closing_ms = sys_millis() | 1;
}

/* A free slot for a new window, -1 (and the message) if all are taken. */
static int new_slot(void) {
  if (n_windows() >= MAX_WINDOWS) {
    message("Too many windows", "Close a window to", "start another one.");
    return -1;
  }
  int slot = 0;
  while (G.win[slot].used) {
    slot++;
  }
  return slot;
}

/* Put window `slot` (its size set) on the desktop, on top, with the keys:
 * cascading from the top left, past the icons, inside the desktop. */
static void place(int slot) {
  win_t *w = &G.win[slot];
  w->used = true;
  int k = G.cascade++ % MAX_WINDOWS;
  int room_x = G.w - w->w, room_y = G.desk_h - w->h;
  w->x = ICON_CW + 8 + k * 20;
  w->y = 4 + k * 16;
  if (w->x > room_x) w->x = room_x > 0 ? room_x : 0;
  if (w->y > room_y) w->y = room_y > 0 ? room_y : 0;
  G.z[G.nz++] = slot;
  mark(win_rect(w));
  mark_taskbar();
  if (G.icon_sel >= 0) {
    mark(icon_cell(G.icon_sel));
    G.icon_sel = -1;
  }
  set_focus(slot);
}

/* ---- a window's display: called in the drawing program's task ----------------- */

/* Clip (x, y, w, h) to display `g`; false if nothing is left. */
static bool gfx_clip(const gfx_t *g, int *x, int *y, int *w, int *h, int *sx, int *sy) {
  *sx = *x < 0 ? -*x : 0;
  *sy = *y < 0 ? -*y : 0;
  int x1 = *x + *w > g->w ? g->w : *x + *w, y1 = *y + *h > g->h ? g->h : *y + *h;
  *x += *sx;
  *y += *sy;
  *w = x1 - *x;
  *h = y1 - *y;
  return *w > 0 && *h > 0;
}

static void gfx_touched(gfx_t *g) {
  g->dirty = true;
}

static void gfx_begin(macjr_hal_display_t *d) {
  d->frames++;
}

static void gfx_fill(macjr_hal_display_t *d, int x, int y, int w, int h, uint32_t rgb) {
  gfx_t *g = (gfx_t *)d;
  int sx, sy;
  if (!gfx_clip(g, &x, &y, &w, &h, &sx, &sy)) {
    return;
  }
  for (int yy = y; yy < y + h; yy++) {
    uint8_t *p = g->px + ((size_t)yy * g->w + x) * 3;
    for (int i = 0; i < w; i++, p += 3) {
      p[0] = rgb >> 16;
      p[1] = rgb >> 8;
      p[2] = rgb;
    }
  }
  gfx_touched(g);
}

static void gfx_mask(macjr_hal_display_t *d, int x, int y, int w, int h, int row_bytes, const uint8_t *bits,
                     uint32_t fg, uint32_t bg) {
  gfx_t *g = (gfx_t *)d;
  int sx, sy;
  if (!gfx_clip(g, &x, &y, &w, &h, &sx, &sy)) {
    return;
  }
  for (int r = 0; r < h; r++) {
    const uint8_t *src = bits + (size_t)(r + sy) * row_bytes;
    uint8_t *p = g->px + ((size_t)(y + r) * g->w + x) * 3;
    for (int i = 0; i < w; i++, p += 3) {
      int bx = i + sx;
      uint32_t c = (src[bx >> 3] & (0x80 >> (bx & 7))) ? fg : bg;
      p[0] = c >> 16;
      p[1] = c >> 8;
      p[2] = c;
    }
  }
  gfx_touched(g);
}

static void gfx_rgb(macjr_hal_display_t *d, int x, int y, int w, int h, const uint8_t *rgb) {
  gfx_t *g = (gfx_t *)d;
  int w0 = w, sx, sy;
  if (!gfx_clip(g, &x, &y, &w, &h, &sx, &sy)) {
    return;
  }
  for (int r = 0; r < h; r++) {
    memcpy(g->px + ((size_t)(y + r) * g->w + x) * 3, rgb + ((size_t)(r + sy) * w0 + sx) * 3, (size_t)w * 3);
  }
  gfx_touched(g);
}

static void gfx_xrgb(macjr_hal_display_t *d, int x, int y, int w, int h, const uint32_t *px) {
  gfx_t *g = (gfx_t *)d;
  int w0 = w, sx, sy;
  if (!gfx_clip(g, &x, &y, &w, &h, &sx, &sy)) {
    return;
  }
  for (int r = 0; r < h; r++) {
    uint8_t *out = g->px + ((size_t)(y + r) * g->w + x) * 3;
    const uint32_t *in = px + (size_t)(r + sy) * w0 + sx;
    for (int i = 0; i < w; i++, out += 3) {
      uint32_t v = in[i];
      out[0] = (uint8_t)(v >> 16);
      out[1] = (uint8_t)(v >> 8);
      out[2] = (uint8_t)v;
    }
  }
  gfx_touched(g);
}

static void gfx_read(macjr_hal_display_t *d, uint8_t *rgb) {
  const gfx_t *g = (const gfx_t *)d;
  memcpy(rgb, g->px, (size_t)g->w * g->h * 3);
}

static gfx_t *gfx_new(int w, int h) {
  gfx_t *g = heap_caps_realloc(NULL, sizeof(gfx_t), MALLOC_CAP_SPIRAM);
  uint8_t *px = heap_caps_realloc(NULL, (size_t)w * h * 3, MALLOC_CAP_SPIRAM);
  if (!g || !px) {
    heap_caps_free(g);
    heap_caps_free(px);
    return NULL;
  }
  memset(g, 0, sizeof(*g));
  memset(px, 0, (size_t)w * h * 3); /* black */
  g->px = px;
  g->w = w;
  g->h = h;
  g->d = (macjr_hal_display_t){
      .ctx = g,
      .width_px = w,
      .height_px = h,
      .begin_frame = gfx_begin,
      .fill_rect = gfx_fill,
      .blit_1bpp_mask = gfx_mask,
      .blit_rgb888 = gfx_rgb,
      .read_rgb888 = gfx_read,
      .blit_xrgb8888 = gfx_xrgb,
  };
  return g;
}

static void gfx_free(gfx_t *g) {
  if (g) {
    heap_caps_free(g->px);
    heap_caps_free(g);
  }
}

/* Start the program at `path` (with `arg` as argv[1], if any) in a new
 * window titled `label`: TERM_COLS x TERM_ROWS cells, or `graphic`, for a
 * program that draws on the HAL, the Explorer's size. */
static void open_prog(const char *label, const char *path, int nargs, char *const args[], bool graphic) {
  int slot = new_slot();
  if (slot < 0) {
    return;
  }
  gfx_t *gfx = graphic ? gfx_new(GFX_W, GFX_H) : gfx_new(TERM_COLS * CELL_W, TERM_ROWS * CELL_H);
  sys_pty_t *pty = gfx ? sys_pty_open(&gfx->d, CELL_W, CELL_H) : NULL;
  if (!pty) {
    gfx_free(gfx);
    message(label, "No room for a window", "(terminals or memory).");
    return;
  }
  char name[32];
  snprintf(name, sizeof(name), "%s", strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
  char *argv[12] = {name};
  int argc = 1;
  for (int i = 0; i < nargs && argc < 11; i++) {
    argv[argc++] = args[i];
  }
  argv[argc] = NULL;
  int pid = sys_pty_spawn(pty, path, argc, argv);
  if (pid < 0) {
    sys_pty_close(pty);
    gfx_free(gfx);
    message(label, name,
            pid == -ENOENT ? "No such program." : pid == -EAGAIN ? "Too many processes." : "It failed to start.");
    return;
  }
  win_t *w = &G.win[slot];
  memset(w, 0, sizeof(*w));
  w->kind = WK_TERM;
  w->gfx = gfx;
  w->w = graphic ? FILES_W : TERM_W;
  w->h = graphic ? FILES_H : TERM_H;
  snprintf(w->label, sizeof(w->label), "%s", label);
  w->pty = pty;
  w->pid = pid;
  w->start_ms = sys_millis();
  place(slot);
}

static void open_term(const char *label, const char *path, const char *arg, bool graphic) {
  char *args[] = {(char *)arg};
  open_prog(label, path, arg ? 1 : 0, args, graphic);
}

/* ---- the files window: reading a folder ----------------------------------------- */

static bool add_entry(win_t *w, const char *name, uint8_t kind, uint32_t size) {
  if (w->n == w->cap) {
    int cap = w->cap ? w->cap * 2 : 64;
    if (cap > FILES_MAX) {
      return false;
    }
    entry_t *more = heap_caps_realloc(w->ents, (size_t)cap * sizeof(entry_t), MALLOC_CAP_SPIRAM);
    if (!more) {
      return false;
    }
    w->ents = more;
    w->cap = cap;
  }
  entry_t *e = &w->ents[w->n++];
  snprintf(e->name, sizeof(e->name), "%s", name);
  e->kind = kind;
  e->size = size;
  return true;
}

/* Does `name` end in ".ext" (any case)? */
static bool has_ext(const char *name, const char *ext) {
  size_t n = strlen(name), x = strlen(ext);
  return n > x + 1 && name[n - x - 1] == '.' && strncasecmp(name + n - x, ext, x) == 0;
}

static uint8_t file_kind(const char *name) {
  static const char *const text[] = {"txt", "md", "log", "ini", "cfg", "csv", "json", "h", "c", "conf", "db"};
  if (has_ext(name, "elf")) {
    return E_PROG;
  }
  if (has_ext(name, "py")) {
    return E_PY;
  }
  if (has_ext(name, "png") || has_ext(name, "jpg") || has_ext(name, "jpeg") || has_ext(name, "bmp") ||
      has_ext(name, "gif")) {
    return E_IMAGE;
  }
  if (has_ext(name, "wav") || has_ext(name, "mp3") || has_ext(name, "ogg") || has_ext(name, "flac")) {
    return E_AUDIO; /* as the navigator plays them */
  }
  for (size_t i = 0; i < sizeof(text) / sizeof(text[0]); i++) {
    if (has_ext(name, text[i])) {
      return E_TEXT;
    }
  }
  return E_FILE;
}

/* Folders first, then the names, letter case aside. */
static int by_kind_name(const void *a, const void *b) {
  const entry_t *x = a, *y = b;
  bool dx = x->kind == E_DIR, dy = y->kind == E_DIR;
  if (dx != dy) {
    return dx ? -1 : 1;
  }
  return strncasecmp(x->name, y->name, sizeof(x->name));
}

/* `w->path` + "/" + `name` into `buf`; false if it doesn't fit. */
static bool join(const win_t *w, const char *name, char *buf, size_t len) {
  int n = snprintf(buf, len, "%s%s%s", w->path, strcmp(w->path, "/") == 0 ? "" : "/", name);
  return n >= 0 && (size_t)n < len;
}

/* Is the folder on the USB flash drive? */
static bool on_usb_flash(const win_t *w) {
  size_t n = strlen(USB_FLASH_MOUNT_POINT);
  return strncmp(w->path, USB_FLASH_MOUNT_POINT, n) == 0 && (w->path[n] == '\0' || w->path[n] == '/');
}

/* Read w->path into the list; select the entry called `select` if any. */
static void load_dir(win_t *w, const char *select) {
  w->n = 0;
  w->sel = 0;
  w->top = 0;
  w->error = false;
  if (strcmp(w->path, "/") == 0) { /* the VFS has no root to list: its mount points */
    static const char *const roots[] = {"bin", "dev", "sdcard"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
      add_entry(w, roots[i], E_DIR, 0);
    }
    if (usb_flash_state() == USB_FLASH_MOUNTED) {
      add_entry(w, USB_FLASH_MOUNT_POINT + 1, E_DIR, 0);
    }
  } else {
    add_entry(w, "..", E_UP, 0);
    DIR *d = opendir(w->path);
    if (!d) {
      w->error = true;
    }
    bool in_dev = strncmp(w->path, "/dev", 4) == 0;
    bool on_card = strncmp(w->path, "/sdcard", 7) == 0;
    bool on_flash = on_usb_flash(w);
    struct dirent *de;
    while (d && (de = readdir(d)) != NULL) {
      const char *name = de->d_name;
      if (name[0] == '.' || strlen(name) >= sizeof(((entry_t *)0)->name)) { /* hidden, as ls has them */
        continue;
      }
      char full[PATH_LEN];
      if (!join(w, name, full, sizeof(full))) {
        continue; /* too deep to show */
      }
      uint8_t kind;
      uint32_t size = 0;
      struct stat st;
      bool known = false;
      if (de->d_type == DT_DIR) {
        kind = E_DIR;
      } else if (de->d_type == DT_CHR || in_dev) {
        kind = E_DEV;
      } else if ((known = stat(full, &st) == 0) && S_ISDIR(st.st_mode)) {
        kind = E_DIR;
      } else {
        kind = file_kind(name);
        size = known ? (uint32_t)st.st_size : 0;
      }
      if (!add_entry(w, name, kind, size)) {
        break;
      }
    }
    if (d) {
      closedir(d);
    }
    /* FAT hidden or system ("System Volume Information") are left out, as
     * the navigator does -- asked with the folder closed. */
    for (int i = 1; (on_card || on_flash) && i < w->n;) {
      char full[PATH_LEN];
      if (join(w, w->ents[i].name, full, sizeof(full)) &&
          (on_card ? sdcard_is_hidden(full) : usb_flash_is_hidden(full))) {
        memmove(&w->ents[i], &w->ents[i + 1], (size_t)(w->n - i - 1) * sizeof(entry_t));
        w->n--;
      } else {
        i++;
      }
    }
    if (w->n > 2) {
      qsort(w->ents + 1, (size_t)(w->n - 1), sizeof(entry_t), by_kind_name);
    }
  }
  for (int i = 0; select && i < w->n; i++) {
    if (strcmp(w->ents[i].name, select) == 0) {
      w->sel = i;
    }
  }
  if (w->sel >= FILES_ROWS) {
    w->top = w->sel - FILES_ROWS / 2;
    if (w->top > max_top(w)) {
      w->top = max_top(w);
    }
  }
  mark_win(w);
  mark_taskbar(); /* its button says the folder */
}

static void open_files(const char *path) {
  int slot = new_slot();
  if (slot < 0) {
    return;
  }
  win_t *w = &G.win[slot];
  memset(w, 0, sizeof(*w));
  w->kind = WK_FILES;
  w->w = FILES_W;
  w->h = FILES_H;
  snprintf(w->path, sizeof(w->path), "%s", path);
  place(slot);
  load_dir(w, NULL);
}

/* Keep the selection in view. */
static void show_sel(win_t *w) {
  if (w->sel < w->top) {
    w->top = w->sel;
  } else if (w->sel >= w->top + FILES_ROWS) {
    w->top = w->sel - FILES_ROWS + 1;
  }
  mark_win(w);
}

static void go_up(win_t *w) {
  if (strcmp(w->path, "/") == 0) {
    return;
  }
  char came[sizeof(((entry_t *)0)->name)];
  char *slash = strrchr(w->path, '/');
  snprintf(came, sizeof(came), "%s", slash + 1);
  if (slash == w->path) {
    slash[1] = '\0'; /* "/sdcard" -> "/" */
  } else {
    *slash = '\0';
  }
  load_dir(w, came);
}

/* The programs that draw on the display HAL (the agreed ones). */
static bool is_graphic(const char *name) {
  return strncasecmp(name, "imageviewer.elf", 16) == 0 || strncasecmp(name, "life.elf", 9) == 0 ||
         strncasecmp(name, "cam_viewer.elf", 15) == 0;
}

/* Open the selected entry: a folder in place, a program or a text in a
 * terminal window. */
static void open_entry(win_t *w) {
  if (w->sel < 0 || w->sel >= w->n) {
    return;
  }
  const entry_t *e = &w->ents[w->sel];
  char full[PATH_LEN];
  if (!join(w, e->name, full, sizeof(full))) {
    message("Explorer", e->name, "The path is too long.");
    return;
  }
  char label[24];
  snprintf(label, sizeof(label), "%.23s", e->name);
  char *dot = strrchr(label, '.');
  switch (e->kind) {
  case E_UP:
    go_up(w);
    break;
  case E_DIR:
    memcpy(w->path, full, sizeof(w->path)); /* fits: the same size */
    load_dir(w, NULL);
    break;
  case E_PROG:
    if (dot && dot != label) {
      *dot = '\0';
    }
    open_term(label, full, NULL, is_graphic(e->name));
    break;
  case E_PY:
    open_term(label, "/bin/upython.elf", full, false);
    break;
  case E_TEXT:
    open_term(label, "/bin/textviewer.elf", full, false);
    break;
  case E_IMAGE:
    open_term(label, "/bin/imageviewer.elf", full, true);
    break;
  case E_AUDIO:
    open_term(label, "/bin/audioplayer.elf", full, false);
    break;
  default:
    message("Explorer", e->name, "No program opens this.");
    break;
  }
}

/* A USB flash drive plugged in: its icon on the desktop and a window with its
 * files. Pulled out: the icon goes, its windows go back to the mount points. */
static void poll_usb_flash(void) {
  usb_flash_state_t now = usb_flash_state(), was = G.flash;
  if (now == was) {
    return;
  }
  G.flash = now;
  bool mounted = now == USB_FLASH_MOUNTED;
  mark(icon_cell(FLASH_ICON)); /* its icon comes or goes */
  if (!mounted && G.icon_sel == FLASH_ICON) {
    G.icon_sel = -1;
  }
  if (!mounted && G.last_click_icon == FLASH_ICON) {
    G.last_click_icon = -1;
  }
  for (int i = 0; (mounted || was == USB_FLASH_MOUNTED) && i < MAX_WINDOWS; i++) {
    win_t *w = &G.win[i];
    if (!w->used || w->kind != WK_FILES) {
      continue;
    }
    if (strcmp(w->path, "/") == 0 && w->sel >= 0 && w->sel < w->n) {
      char keep[sizeof(w->ents[0].name)];
      memcpy(keep, w->ents[w->sel].name, sizeof(keep));
      load_dir(w, keep);
    } else if (!mounted && on_usb_flash(w)) {
      strcpy(w->path, "/");
      load_dir(w, NULL);
    }
  }
  if (mounted) {
    open_files(USB_FLASH_MOUNT_POINT);
  } else if (now == USB_FLASH_UNREADABLE) {
    message("USB flash drive", "Can't be read: only", "FAT16 and FAT32 can.");
  }
}

/* ---- the windows' programs ----------------------------------------------------- */

static void poll_windows(void) {
  for (int i = 0; i < MAX_WINDOWS; i++) {
    win_t *w = &G.win[i];
    if (!w->used || w->kind != WK_TERM || w->ended) {
      continue;
    }
    int st = 0;
    if (sys_waitpid(w->pid, &st, SYS_WNOHANG) == w->pid) {
      if (w->closing_ms || st == 0 || st == SYS_KILLED || sys_millis() - w->start_ms > HOLD_MS) {
        remove_win(i);
        continue;
      }
      /* failed at once: keep its last screen, which likely says why, until closed */
      w->ended = true;
      w->status = st;
      mark_win(w);
      mark_taskbar();
      continue;
    }
    if (w->closing_ms && sys_millis() - w->closing_ms > CLOSE_MS) {
      remove_win(i); /* it didn't quit when asked */
      continue;
    }
    if (w->gfx->dirty) {
      w->gfx->dirty = false;
      if (!w->minimized) {
        mark(client_rect(w));
      }
    }
  }
}

/* ---- input -------------------------------------------------------------------- */

/* The topmost visible window under (x, y), -1 if none. */
static int window_at(int x, int y) {
  for (int k = G.nz - 1; k >= 0; k--) {
    const win_t *w = &G.win[G.z[k]];
    if (!w->minimized && inside(win_rect(w), x, y)) {
      return G.z[k];
    }
  }
  return -1;
}

static int icon_at(int x, int y) {
  for (int i = 0; i < n_icons(); i++) {
    rect_t c = icon_cell(i);
    rect_t hit = rect(c.x0 + 4, c.y0, ICON_CW - 8, ICON + 4 + GH);
    if (inside(hit, x, y)) {
      return i;
    }
  }
  return -1;
}

static void select_icon(int i) {
  if (G.icon_sel >= 0) {
    mark(icon_cell(G.icon_sel));
  }
  G.icon_sel = i;
  if (i >= 0) {
    mark(icon_cell(i));
  }
}

static void open_icon(int i) {
  if (i >= n_icons()) {
    return; /* the flash drive's menu, and it was pulled out meanwhile */
  }
  if (i == FLASH_ICON) {
    open_files(USB_FLASH_MOUNT_POINT);
  } else if (s_apps[i].path) {
    open_term(s_apps[i].label, s_apps[i].path, NULL, false);
  } else {
    open_files("/");
  }
}

/* ---- the context menu (the right button) --------------------------------------- */

static rect_t menu_rect(void) {
  return rect(G.menu.x, G.menu.y, G.menu.w, G.menu.h);
}

static int item_h(int i) {
  return G.menu.act[i] == MA_SEP ? MENU_SEP_H : MENU_ITEM_H;
}

static void menu_add(const char *label, menu_act_t act, int arg) {
  if (G.menu.n < MENU_MAX) {
    snprintf(G.menu.label[G.menu.n], sizeof(G.menu.label[0]), "%.39s", label); /* cut to the menu's width */
    G.menu.act[G.menu.n] = (uint8_t)act;
    G.menu.arg[G.menu.n] = arg;
    G.menu.n++;
  }
}

/* The items of a new menu: none yet, nothing they act on. */
static void menu_begin(void) {
  G.menu.n = 0;
  G.menu.win = -1;
  G.menu.icon = -1;
  G.menu.path[0] = '\0';
}

/* The program's MACJR_PARAMS lines (macjr.h), an item each, after a line. */
static void menu_add_params(const char *label, const char *path, bool graphic) {
  snprintf(G.menu.path, sizeof(G.menu.path), "%s", path);
  snprintf(G.menu.tlabel, sizeof(G.menu.tlabel), "%s", label);
  G.menu.graphic = graphic;
  if (sys_params(path, G.menu.params, sizeof(G.menu.params)) == 0) {
    return;
  }
  menu_add("", MA_SEP, 0);
  int line = 0;
  for (char *at = G.menu.params; *at && G.menu.n < MENU_MAX;) {
    char *nl = strchr(at, '\n');
    if (nl) {
      *nl = '\0';
    }
    char *tab = strchr(at, '\t');
    const char *shown = at;
    if (tab) {
      *tab = '\0';
      shown = tab + 1;
    }
    if (*at || *shown) {
      G.menu.lines[line] = at;
      menu_add(*shown ? shown : "(no arguments)", MA_PARAMS, line++);
    }
    if (!nl) {
      break;
    }
    at = nl + 1;
  }
}

/* Put the menu up with its top left at (x, y), inside the screen. */
static void menu_show(int x, int y) {
  int w = 120, h = 6;
  for (int i = 0; i < G.menu.n; i++) {
    int tw = text_w(G.menu.label[i]) + 16 + 16;
    w = tw > w ? tw : w;
    h += item_h(i);
  }
  if (w > G.w) w = G.w;
  if (x + w > G.w) x = G.w - w;
  if (y + h > G.h) y = y - h >= 0 ? y - h : G.h - h;
  G.menu.on = true;
  G.menu.x = x < 0 ? 0 : x;
  G.menu.y = y < 0 ? 0 : y;
  G.menu.w = w;
  G.menu.h = h;
  G.menu.sel = -1;
  mark(menu_rect());
}

static void menu_close(void) {
  if (G.menu.on) {
    mark(menu_rect());
    G.menu.on = false;
  }
}

/* The item at (x, y): its index, -1 on a separator or the edge, -2 off the menu. */
static int menu_at(int x, int y) {
  if (!G.menu.on || !inside(menu_rect(), x, y)) {
    return -2;
  }
  int yy = G.menu.y + 3;
  for (int i = 0; i < G.menu.n; i++) {
    if (y >= yy && y < yy + item_h(i)) {
      return G.menu.act[i] == MA_SEP ? -1 : i;
    }
    yy += item_h(i);
  }
  return -1;
}

static void menu_select(int i) {
  if (i != G.menu.sel) {
    G.menu.sel = i;
    mark(menu_rect());
  }
}

static void draw_menu(void) {
  if (!G.menu.on || empty(meet(menu_rect(), G.clip))) {
    return;
  }
  int x = G.menu.x, y = G.menu.y, w = G.menu.w;
  fill(x, y, w, G.menu.h, C_FACE);
  edge(x, y, w, G.menu.h, C_FACE, C_DARK, C_LIGHT, C_SHADOW);
  int yy = y + 3;
  for (int i = 0; i < G.menu.n; i++) {
    if (G.menu.act[i] == MA_SEP) {
      fill(x + 3, yy + 3, w - 6, 1, C_SHADOW);
      fill(x + 3, yy + 4, w - 6, 1, C_LIGHT);
    } else {
      bool sel = i == G.menu.sel;
      if (sel) {
        fill(x + 3, yy, w - 6, MENU_ITEM_H, C_SELECT);
      }
      text(x + 3 + 16, yy + 1, G.menu.label[i], w - 6 - 16 - 8, sel ? C_LIGHT : C_DARK);
    }
    yy += item_h(i);
  }
}

/* ---- starting a program with parameters, the input dialog ---------------------- */

/* The next word of `*at`, split at spaces, cut off in place; NULL at the
 * end. A <...> word may hold spaces: it ends at its '>'. (As the navigator.) */
static char *next_word(char **at) {
  char *w = *at;
  while (*w == ' ') {
    w++;
  }
  if (!*w) {
    return NULL;
  }
  char *end = *w == '<' ? strchr(w, '>') : NULL;
  end = end ? end + 1 : w + strcspn(w, " ");
  *at = *end ? end + 1 : end;
  *end = '\0';
  return w;
}

static void launch_arg(const char *a) {
  launch_t *L = &G.launch;
  size_t al = strlen(a) + 1;
  if (L->argc < (int)(sizeof(L->argv) / sizeof(L->argv[0])) && L->used + al <= sizeof(L->buf)) {
    L->argv[L->argc++] = memcpy(L->buf + L->used, a, al);
    L->used += al;
  }
}

static rect_t ask_rect(void) {
  int w = 220, h = 2 * FRAME + TITLE_H + 10 + GH + 4 + 10 + 23 + 8;
  return rect((G.w - w) / 2, (G.desk_h - h) / 2, w, h);
}

static rect_t ask_field(void) {
  rect_t a = ask_rect();
  return rect(a.x0 + 10, a.y0 + FRAME + TITLE_H + 10, a.x1 - a.x0 - 20, GH + 4);
}

static rect_t ask_ok_rect(void) {
  rect_t a = ask_rect();
  return rect(a.x0 + (a.x1 - a.x0) / 2 - 72 - 4, a.y1 - FRAME - 8 - 23, 72, 23);
}

static rect_t ask_cancel_rect(void) {
  rect_t a = ask_rect();
  return rect(a.x0 + (a.x1 - a.x0) / 2 + 4, a.y1 - FRAME - 8 - 23, 72, 23);
}

static void draw_ask(void) {
  if (!G.ask.on || empty(meet(ask_rect(), G.clip))) {
    return;
  }
  rect_t a = ask_rect();
  int w = a.x1 - a.x0, h = a.y1 - a.y0;
  fill(a.x0, a.y0, w, h, C_FACE);
  edge(a.x0, a.y0, w, h, C_FACE, C_DARK, C_LIGHT, C_SHADOW);
  fill(a.x0 + FRAME, a.y0 + FRAME, w - 2 * FRAME, TITLE_H, C_TITLE);
  text(a.x0 + FRAME + 3, a.y0 + FRAME + 1, G.ask.title, w - 2 * FRAME - 6, C_LIGHT);
  rect_t f = ask_field();
  sunken(f.x0, f.y0, f.x1 - f.x0, f.y1 - f.y0);
  fill(f.x0 + 2, f.y0 + 2, f.x1 - f.x0 - 4, f.y1 - f.y0 - 4, C_LIGHT);
  int room = (f.x1 - f.x0 - 8) / GW - 1; /* the caret's cell too */
  int len = (int)strlen(G.ask.text);
  const char *shown = len > room ? G.ask.text + len - room : G.ask.text; /* the end, when it is long */
  text(f.x0 + 4, f.y0 + 2, shown, room * GW, C_DARK);
  fill(f.x0 + 4 + (int)strlen(shown) * GW, f.y0 + 2 + GH - 3, GW, 2, C_DARK); /* the caret */
  const char *names[2] = {"OK", "Cancel"};
  rect_t b[2] = {ask_ok_rect(), ask_cancel_rect()};
  for (int i = 0; i < 2; i++) {
    bool down = G.press == (i ? PRESS_ASK_CANCEL : PRESS_ASK_OK) && G.press_over;
    button(b[i].x0, b[i].y0, b[i].x1 - b[i].x0, b[i].y1 - b[i].y0, down);
    text(b[i].x0 + (b[i].x1 - b[i].x0 - text_w(names[i])) / 2 + down, b[i].y0 + 3 + down, names[i], 72, C_DARK);
  }
}

/* Go on with the line: the arguments up to the next <name=init> word, which
 * the dialog asks for (launch_answer() goes on from there); at the end of
 * the line, the program starts. */
static void launch_next(void) {
  launch_t *L = &G.launch;
  for (char *w; (w = next_word(&L->at));) {
    size_t wl = strlen(w);
    if (wl >= 2 && w[0] == '<' && w[wl - 1] == '>') {
      w[wl - 1] = '\0';
      char *eq = strchr(w + 1, '=');
      if (eq) {
        *eq = '\0';
      }
      snprintf(G.ask.title, sizeof(G.ask.title), "%s", w + 1);
      snprintf(G.ask.text, sizeof(G.ask.text), "%s", eq ? eq + 1 : "");
      G.ask.on = true;
      mark(ask_rect());
      return;
    }
    launch_arg(w);
  }
  open_prog(L->label, L->path, L->argc, L->argv, L->graphic);
}

static void launch_start(const char *label, const char *path, bool graphic, const char *line) {
  launch_t *L = &G.launch;
  memset(L, 0, sizeof(*L));
  snprintf(L->path, sizeof(L->path), "%s", path);
  snprintf(L->label, sizeof(L->label), "%s", label);
  L->graphic = graphic;
  snprintf(L->line, sizeof(L->line), "%s", line);
  L->at = L->line;
  launch_next();
}

/* The dialog's answer: OK goes on with the line, Cancel drops it. */
static void launch_answer(bool ok) {
  if (!G.ask.on) {
    return;
  }
  mark(ask_rect());
  G.ask.on = false;
  if (G.press == PRESS_ASK_OK || G.press == PRESS_ASK_CANCEL) {
    G.press = PRESS_NONE;
  }
  if (ok) {
    launch_arg(G.ask.text);
    launch_next();
  }
}

/* The character a key types into the dialog, 0 if none: ASCII as it is,
 * the MK-52's digits and signs (as the navigator's inputs). */
static int input_char(int key) {
  static const uint8_t mk[10] = {KEY_MK_0, KEY_MK_1, KEY_MK_2, KEY_MK_3, KEY_MK_4,
                                 KEY_MK_5, KEY_MK_6, KEY_MK_7, KEY_MK_8, KEY_MK_9};
  for (int i = 0; i < 10; i++) {
    if (key == mk[i]) {
      return '0' + i;
    }
  }
  switch (key) {
  case KEY_MK_DOT: return '.';
  case KEY_MK_MINUS:
  case KEY_MK_NEG: return '-';
  case KEY_MK_PLUS: return '+';
  case KEY_MK_MUL: return '*';
  case KEY_MK_DIV: return '/';
  default: return key >= ' ' && key < 127 ? key : 0;
  }
}

static void ask_key(int key) {
  size_t n = strlen(G.ask.text);
  if (key == SYS_KEY_ENTER || key == '\r' || key == '\n') {
    launch_answer(true);
  } else if (key == SYS_KEY_ESC) {
    launch_answer(false);
  } else if (key == KEY_MK_STEP_BCK || key == '\b' || key == 127) { /* ←ШГ */
    if (n > 0) {
      G.ask.text[n - 1] = '\0';
      mark(ask_field());
    }
  } else {
    int c = input_char(key);
    if (c && n + 1 < sizeof(G.ask.text)) {
      G.ask.text[n] = (char)c;
      G.ask.text[n + 1] = '\0';
      mark(ask_field());
    }
  }
}

/* Do item `i` of the menu. */
static void menu_do(int i) {
  if (i < 0 || i >= G.menu.n) {
    return;
  }
  int act = G.menu.act[i], arg = G.menu.arg[i];
  menu_close();
  switch (act) {
  case MA_OPEN:
    if (G.menu.win >= 0 && G.win[G.menu.win].used && G.win[G.menu.win].kind == WK_FILES) {
      open_entry(&G.win[G.menu.win]);
    } else if (G.menu.icon >= 0) {
      open_icon(G.menu.icon);
    }
    break;
  case MA_PARAMS:
    launch_start(G.menu.tlabel, G.menu.path, G.menu.graphic, G.menu.lines[arg]);
    break;
  case MA_CHORD:
    G.chord = arg; /* sent once the menu is off the screen (a screenshot without it) */
    break;
  default:
    break;
  }
}

/* The menu of Explorer entry `i` of window `slot`, at (x, y): Open, and a
 * program's parameters. */
static void context_entry(int slot, int i, int x, int y) {
  win_t *w = &G.win[slot];
  menu_begin();
  w->sel = i;
  mark_win(w);
  G.menu.win = slot;
  menu_add("Open", MA_OPEN, 0);
  const entry_t *e = &w->ents[i];
  char full[PATH_LEN];
  if (e->kind == E_PROG && join(w, e->name, full, sizeof(full))) {
    char label[24];
    snprintf(label, sizeof(label), "%.23s", e->name);
    char *dot = strrchr(label, '.');
    if (dot && dot != label) {
      *dot = '\0';
    }
    menu_add_params(label, full, is_graphic(e->name));
  }
  menu_show(x, y);
}

/* The menu of desktop icon `icon` (Open, its program's parameters), or of
 * the desktop itself (-1: the F + key chords, as F shows them, the boot
 * menu's own left out), at (x, y). */
static void context_desktop(int icon, int x, int y) {
  menu_begin();
  set_focus(-1);
  select_icon(icon);
  if (icon >= 0) {
    G.menu.icon = icon;
    menu_add("Open", MA_OPEN, 0);
    const app_t *app = icon_app(icon);
    if (app->path) {
      menu_add_params(app->label, app->path, false);
    }
  } else {
    menu_add("System monitor", MA_CHORD, KEY_MK_F_K);
    menu_add("Screenshot", MA_CHORD, KEY_MK_F_UPDOWN);
    menu_add("", MA_SEP, 0);
    menu_add("USB host on/off", MA_CHORD, KEY_MK_F_A_UP);
    menu_add("Wi-Fi on/off", MA_CHORD, KEY_MK_F_BP);
    menu_add("", MA_SEP, 0);
    menu_add("Boot MacJr / SDR", MA_CHORD, KEY_MK_F_NEG);
  }
  menu_show(x, y);
}

/* The right button let go at (x, y): the menu of what is there -- a
 * program (an Explorer entry, a desktop icon): Open and its parameters;
 * the desktop: the F + key chords. Nothing for a program's window. */
static void context(int x, int y) {
  menu_close();
  if (G.msg_on || G.ask.on || y >= G.h - TASK_H) {
    return;
  }
  int slot = window_at(x, y);
  if (slot >= 0) {
    win_t *w = &G.win[slot];
    raise_win(slot);
    rect_t l = w->kind == WK_FILES ? list_rect(w) : rect(0, 0, 0, 0);
    int i = inside(l, x, y) ? w->top + (y - l.y0) / ROW_H : -1;
    if (i >= 0 && i < w->n) {
      context_entry(slot, i, x, y);
    }
    return;
  }
  context_desktop(icon_at(x, y), x, y);
}

/* F + В↑ (the file menu chord): the right button's menu, for what has the
 * keys -- the Explorer's selected entry, the selected desktop icon, or the
 * desktop. Again: the menu goes. */
static void context_keys(void) {
  if (G.menu.on) {
    menu_close();
    return;
  }
  if (G.msg_on || G.ask.on) {
    return;
  }
  if (G.focus >= 0) {
    win_t *w = &G.win[G.focus];
    if (w->kind == WK_FILES && w->sel >= 0 && w->sel < w->n) {
      show_sel(w);
      rect_t l = list_rect(w);
      context_entry(G.focus, w->sel, l.x0 + 24, l.y0 + (w->sel - w->top + 1) * ROW_H);
    }
    return;
  }
  if (G.icon_sel >= 0) {
    rect_t c = icon_cell(G.icon_sel);
    context_desktop(G.icon_sel, c.x0 + ICON_CW / 2, c.y0 + ICON);
  } else {
    context_desktop(-1, ICON_CW + 8, 8);
  }
}

static void menu_key(int key) {
  int i = G.menu.sel;
  switch (key) {
  case KEY_MK_P_TO_X:
  case KEY_MK_X_TO_P: {
    int step = key == KEY_MK_X_TO_P ? 1 : -1;
    for (int k = 0; k < G.menu.n; k++) {
      i = i < 0 ? (step > 0 ? 0 : G.menu.n - 1) : (i + step + G.menu.n) % G.menu.n;
      if (G.menu.act[i] != MA_SEP) {
        break;
      }
    }
    menu_select(i);
    break;
  }
  case SYS_KEY_ENTER:
  case '\r':
    menu_do(i);
    break;
  case SYS_KEY_ESC:
    menu_close();
    break;
  default:
    break;
  }
}

static void scroll_to(win_t *w, int top) {
  int mt = max_top(w);
  top = top < 0 ? 0 : top > mt ? mt : top;
  if (top != w->top) {
    w->top = top;
    mark_win(w);
  }
}

/* A press in a files window's list or scroll bar. */
static void files_press(int slot, int x, int y, unsigned now) {
  win_t *w = &G.win[slot];
  rect_t l = list_rect(w), sb = sb_rect(w);
  if (inside(l, x, y)) {
    int i = w->top + (y - l.y0) / ROW_H;
    if (i >= w->n) {
      return;
    }
    bool twice = i == w->last_row && now - w->last_ms < DCLICK_MS;
    w->sel = i;
    w->last_row = twice ? -1 : i;
    w->last_ms = now;
    mark_win(w);
    if (twice) {
      open_entry(w);
    }
  } else if (inside(sb, x, y)) {
    rect_t t = thumb_rect(w);
    G.press_win = slot;
    G.press_over = true;
    if (y < sb.y0 + SB_W) {
      G.press = PRESS_SB_UP;
      scroll_to(w, w->top - 1);
    } else if (y >= sb.y1 - SB_W) {
      G.press = PRESS_SB_DOWN;
      scroll_to(w, w->top + 1);
    } else if (!empty(t) && inside(t, x, y)) {
      G.press = PRESS_THUMB;
      G.drag_dy = y - t.y0;
    } else if (!empty(t)) {
      scroll_to(w, w->top + (y < t.y0 ? -FILES_ROWS : FILES_ROWS)); /* a page */
    }
    mark(sb);
  }
}

static void press(int x, int y, unsigned now) {
  if (G.ask.on && !G.msg_on) { /* modal: only its buttons */
    rect_t ok = ask_ok_rect(), cancel = ask_cancel_rect();
    if (inside(ok, x, y) || inside(cancel, x, y)) {
      G.press = inside(ok, x, y) ? PRESS_ASK_OK : PRESS_ASK_CANCEL;
      G.press_over = true;
      mark(ask_rect());
    }
    return;
  }
  if (G.msg_on) { /* modal: only its OK button */
    if (inside(msg_ok_rect(), x, y)) {
      G.press = PRESS_OK;
      G.press_over = true;
      mark(msg_ok_rect());
    }
    return;
  }
  if (y >= G.h - TASK_H) {
    int n = n_windows(), k = 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
      if (!G.win[i].used) {
        continue;
      }
      if (inside(task_button(k++, n), x, y)) {
        if (G.focus == i && !G.win[i].minimized) {
          minimize(i);
        } else {
          raise_win(i);
        }
        return;
      }
    }
    return;
  }
  int slot = window_at(x, y);
  if (slot >= 0) {
    win_t *w = &G.win[slot];
    raise_win(slot);
    if (inside(close_rect(w), x, y)) {
      G.press = PRESS_CLOSE;
    } else if (inside(min_rect(w), x, y)) {
      G.press = PRESS_MIN;
    } else if (inside(title_rect(w), x, y)) {
      G.press = PRESS_DRAG;
      G.drag_dx = x - w->x;
      G.drag_dy = y - w->y;
    } else {
      if (w->kind == WK_FILES) {
        files_press(slot, x, y, now);
      }
      return;
    }
    G.press_win = slot;
    G.press_over = true;
    mark(title_rect(w));
    return;
  }
  int icon = icon_at(x, y);
  set_focus(-1);
  if (icon >= 0 && icon == G.last_click_icon && now - G.last_click_ms < DCLICK_MS) {
    G.last_click_icon = -1;
    open_icon(icon);
    return;
  }
  select_icon(icon);
  G.last_click_icon = icon;
  G.last_click_ms = now;
}

static void release(int x, int y) {
  press_t p = G.press;
  int slot = G.press_win;
  G.press = PRESS_NONE;
  switch (p) {
  case PRESS_OK:
    message_close();
    break;
  case PRESS_ASK_OK:
  case PRESS_ASK_CANCEL:
    mark(ask_rect());
    if (inside(p == PRESS_ASK_OK ? ask_ok_rect() : ask_cancel_rect(), x, y)) {
      launch_answer(p == PRESS_ASK_OK);
    }
    break;
  case PRESS_CLOSE:
  case PRESS_MIN:
    if (G.win[slot].used) {
      win_t *w = &G.win[slot];
      mark(title_rect(w));
      if (p == PRESS_CLOSE && inside(close_rect(w), x, y)) {
        request_close(slot);
      } else if (p == PRESS_MIN && inside(min_rect(w), x, y)) {
        minimize(slot);
      }
    }
    break;
  case PRESS_SB_UP:
  case PRESS_SB_DOWN:
  case PRESS_THUMB:
    if (G.win[slot].used) {
      mark(sb_rect(&G.win[slot]));
    }
    break;
  default:
    break;
  }
}

static int clamp(int v, int lo, int hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

static void moved(void) {
  win_t *w = G.press_win >= 0 ? &G.win[G.press_win] : NULL;
  if (G.press == PRESS_DRAG && w && w->used) {
    int nx = clamp(G.mx - G.drag_dx, 24 - w->w, G.w - 24);
    int ny = clamp(G.my - G.drag_dy, 0, G.desk_h - FRAME - TITLE_H);
    if (nx != w->x || ny != w->y) {
      mark(win_rect(w));
      w->x = nx;
      w->y = ny;
      mark(win_rect(w));
    }
  } else if (G.press == PRESS_THUMB && w && w->used) {
    rect_t sb = sb_rect(w), t = thumb_rect(w);
    int t0 = sb.y0 + SB_W, room = sb.y1 - SB_W - t0 - (t.y1 - t.y0);
    if (room > 0) {
      int mt = max_top(w);
      scroll_to(w, ((G.my - G.drag_dy - t0) * mt + room / 2) / room);
    }
  } else if (G.press == PRESS_CLOSE || G.press == PRESS_MIN || G.press == PRESS_OK || G.press == PRESS_SB_UP ||
             G.press == PRESS_SB_DOWN || G.press == PRESS_ASK_OK || G.press == PRESS_ASK_CANCEL) {
    rect_t b;
    if (G.press == PRESS_OK) {
      b = msg_ok_rect();
    } else if (G.press == PRESS_ASK_OK || G.press == PRESS_ASK_CANCEL) {
      b = G.press == PRESS_ASK_OK ? ask_ok_rect() : ask_cancel_rect();
    } else if (G.press == PRESS_CLOSE) {
      b = close_rect(w);
    } else if (G.press == PRESS_MIN) {
      b = min_rect(w);
    } else {
      rect_t sb = sb_rect(w);
      b = G.press == PRESS_SB_UP ? rect(sb.x0, sb.y0, SB_W, SB_W) : rect(sb.x0, sb.y1 - SB_W, SB_W, SB_W);
    }
    bool over = inside(b, G.mx, G.my);
    if (over != G.press_over) {
      G.press_over = over;
      mark(b);
    }
  }
}

static void on_mouse(const mouse_event_t *ev) {
  int nx = ev->absolute ? ev->x : G.mx + ev->x;
  int ny = ev->absolute ? ev->y : G.my + ev->y;
  nx = clamp(nx, 0, G.w - 1);
  ny = clamp(ny, 0, G.h - 1);
  if (nx != G.mx || ny != G.my) {
    mark(pointer_rect());
    G.mx = nx;
    G.my = ny;
    mark(pointer_rect());
    moved();
    if (G.menu.on) {
      int i = menu_at(G.mx, G.my);
      menu_select(i >= 0 ? i : -1);
    }
  }
  uint8_t was = G.buttons;
  G.buttons = ev->buttons;
  if (!G.own) {
    return; /* the monitor (or the F window) is up: its keys, nothing to click */
  }
  uint8_t down = ev->buttons & ~was, up = was & ~ev->buttons;
  if (G.menu.on) { /* an item is chosen as a button goes up over it; a press off the menu closes it */
    if (down & (MOUSE_LEFT | MOUSE_RIGHT)) {
      if (menu_at(G.mx, G.my) == -2) {
        menu_close();
        G.eat_up = true;
      }
    } else if (up & (MOUSE_LEFT | MOUSE_RIGHT)) {
      menu_do(menu_at(G.mx, G.my));
    }
    return;
  }
  if (up & (MOUSE_LEFT | MOUSE_RIGHT) && G.eat_up) {
    G.eat_up = false; /* the press that closed the menu */
    return;
  }
  if (down & MOUSE_LEFT) {
    press(G.mx, G.my, ev->ms);
  } else if (up & MOUSE_LEFT) {
    release(G.mx, G.my);
  } else if (up & MOUSE_RIGHT) {
    context(G.mx, G.my); /* on letting go, as the menu then sits under the pointer */
  }
}

/* Keys for a files window: П->x / x->П (Up / Down) a row, - / + a page,
 * ←ШГ / ШГ-> the first / the last, В↑ opens, Cx goes up a folder (and
 * closes the window at the top). */
static void files_key(int slot, int key) {
  win_t *w = &G.win[slot];
  int sel = w->sel;
  switch (key) {
  case KEY_MK_P_TO_X: sel--; break;
  case KEY_MK_X_TO_P: sel++; break;
  case KEY_MK_MINUS: sel -= FILES_ROWS; break;
  case KEY_MK_PLUS: sel += FILES_ROWS; break;
  case KEY_MK_HOME: sel = 0; break;
  case KEY_MK_END: sel = w->n - 1; break;
  case SYS_KEY_ENTER:
  case '\r':
    open_entry(w);
    return;
  case SYS_KEY_ESC:
    if (strcmp(w->path, "/") == 0) {
      remove_win(slot);
    } else {
      go_up(w);
    }
    return;
  default:
    return;
  }
  sel = clamp(sel, 0, w->n > 0 ? w->n - 1 : 0);
  if (sel != w->sel) {
    w->sel = sel;
    show_sel(w);
  }
}

static void on_key(int key) {
  if (!G.own) {
    return; /* the monitor's, or the F window's */
  }
  if (key == KEY_MK_F_ENTER) {
    context_keys(); /* F + В↑: the file menu, as the right button */
    return;
  }
  if (KBD_IS_CHORD(key)) {
    return; /* the system's */
  }
  if (G.menu.on) {
    menu_key(key);
    return;
  }
  if (G.ask.on && !G.msg_on) {
    ask_key(key);
    return;
  }
  if (G.msg_on) {
    if (key == SYS_KEY_ENTER || key == SYS_KEY_ESC || key == '\r' || key == ' ') {
      message_close();
    }
    return;
  }
  if (G.focus >= 0) {
    win_t *w = &G.win[G.focus];
    if (w->kind == WK_FILES) {
      files_key(G.focus, key);
      return;
    }
    if (w->ended) {
      return; /* nobody reads them */
    }
    sys_pty_key(w->pty, key);
    return;
  }
  if (key == KEY_MK_P_TO_X || key == KEY_MK_X_TO_P) { /* up, down */
    int i = G.icon_sel < 0 ? 0 : G.icon_sel + (key == KEY_MK_X_TO_P ? 1 : -1);
    select_icon((i + n_icons()) % n_icons());
  } else if (key == SYS_KEY_ENTER && G.icon_sel >= 0) {
    open_icon(G.icon_sel);
  } else if (key == SYS_KEY_ESC) {
    G.quit = true;
  }
}

static void timers(void) {
  time_t t = time(NULL);
  struct tm *tm = localtime(&t);
  int min = tm ? tm->tm_hour * 60 + tm->tm_min : 0;
  if (min != G.clock_min) {
    G.clock_min = min;
    mark(tray_rect());
  }
}

/* ---- the program ------------------------------------------------------------ */

static void at_end(void) {
  mouse_flush();
  for (int i = 0; i < MAX_WINDOWS; i++) {
    if (G.win[i].ents) {
      heap_caps_free(G.win[i].ents);
      G.win[i].ents = NULL;
    }
  }
  if (G.fb) {
    heap_caps_free(G.fb);
    G.fb = NULL;
  }
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void)argc;
  (void)argv;
  macjr_hal_display_t *d = macjr_tty_display(tty);
  if (!d || !d->blit_rgb888) { /* a remote session's tty */
    printf("EXPLORER needs the board's display\n");
    return 1;
  }
  memset(&G, 0, sizeof(G));
  G.tty = tty;
  G.d = d;
  G.w = d->width_px;
  G.h = d->height_px;
  G.desk_h = G.h - TASK_H;
  G.focus = -1;
  G.icon_sel = 0;
  G.last_click_icon = -1;
  G.press_win = -1;
  G.clock_min = -1;
  G.flash = usb_flash_state(); /* one already in is no news */
  G.wifi = -2; /* unknown: the first poll draws the fan */
  G.menu.win = -1;
  G.menu.icon = -1;
  G.mx = G.w / 2;
  G.my = G.desk_h / 2;
  G.fb = heap_caps_realloc(NULL, (size_t)G.w * G.h * 3, MALLOC_CAP_SPIRAM);
  if (!G.fb) {
    printf("EXPLORER: no memory for the screen\n");
    sys_getkey();
    return 1;
  }
  atexit(at_end);
  macjr_tty_write(tty, "\x1b[2J\x1b[?25l", 10); /* what the panel shows of the tty between frames */

  mouse_event_t ev;
  mouse_get(&ev); /* drops what came before */
  int kfd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  mark_all();
  while (!G.quit) {
    if (kfd >= 0) {
      fd_set keys;
      FD_ZERO(&keys);
      FD_SET(kfd, &keys);
      struct timeval tv = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
      select(kfd + 1, &keys, NULL, NULL, &tv);
      uint8_t key;
      while (read(kfd, &key, 1) == 1 && !G.quit) {
        on_key(key);
      }
    } else {
      sys_delay(POLL_MS);
    }
    while (mouse_get(&ev)) {
      on_mouse(&ev);
    }
    poll_windows();
    poll_wifi();
    poll_usb_flash();
    timers();
    render();
    if (G.chord) { /* the menu's F + key, now that the screen is without it */
      keyboard_inject((uint8_t)G.chord);
      G.chord = 0;
    }
  }

  /* the programs in the windows quit as asked, or are killed after CLOSE_MS */
  for (int i = 0; i < MAX_WINDOWS; i++) {
    if (G.win[i].used) {
      request_close(i);
    }
  }
  unsigned t0 = sys_millis();
  while (n_windows() > 0 && sys_millis() - t0 <= CLOSE_MS + POLL_MS) {
    sys_delay(POLL_MS);
    poll_windows();
  }
  for (int i = 0; i < MAX_WINDOWS; i++) {
    remove_win(i);
  }
  if (kfd >= 0) {
    close(kfd);
  }
  macjr_tty_write(tty, "\x1b[2J\x1b[H\x1b[?25h", 13);
  macjr_display_flush(tty);
  return 0;
}
