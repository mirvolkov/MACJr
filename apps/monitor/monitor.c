/*
 * MONITOR.ELF -- the system monitor: CPU load per core, memory, the chip's
 * temperature, the SD card, Wi-Fi and the process tree, as top shows them,
 * refreshed every second. П→x / x→П scroll, ←ШГ / ШГ→ go to the ends, Cx
 * exits.
 *
 *   ╔═════════[MacJr system monitor]═════════╗
 *   ║ ...                                    ▲
 *   ╚═[Cx close  P->x x->P]══════════════════╝
 *
 * It draws on the tty it is given and takes that tty's size, so it runs
 * anywhere a program does: from the navigator, in a window of EXPLORER, from
 * sh over USB or SSH. F + K shows it over whatever the board is running: the
 * firmware (components/monitor) starts it on a pty of the panel's then, and
 * ends it on the next F + K.
 *
 * CPU load comes from FreeRTOS run-time stats: the share of wall time each
 * core's idle task did NOT run since the previous refresh (both counters
 * are esp_timer microseconds, so 32-bit wrap-around cancels out in deltas).
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "keyboard.h"
#include "macjr.h"
#include "monitor.h"
#include "net.h"
#include "sdcard.h"
#include "tty/list.h"

/* In PSRAM (more than the default 16 KB): F + K must work when a program
 * has left little internal SRAM. */
MACJR_STACK(20 * 1024);

#define REFRESH_MS 1000
#define FIRST_MS   100 /* the first CPU figures, not after a whole REFRESH_MS */

/* The page is a list of lines shown through the scrollable list widget,
 * between the top and bottom edges, the scroll bar in the last column. */
#define VIEW_ROW  2
#define MAX_LINES 32
#define LINE_MAX_ 128 /* the list's own limit */
#define COLS_MAX  129 /* the widest page: the list draws at most 127 cells and its bar */
#define COLS_MIN  16
#define ROWS_MIN  4

#define COLOR_FRAME "\x1b[0;37m"
#define COLOR_TITLE "\x1b[0;97;40m"
#define COLOR_HINT  "\x1b[0;90;40m"

static macjr_tty_t *s_tty;
static int s_cols, s_rows; /* the size the page is laid out for */
static int s_text_w;       /* cells of a line */
static char s_lines[MAX_LINES][LINE_MAX_];
static int s_nlines;
static macjr_tty_list_t s_list;

static void out(const char *s) {
  macjr_tty_write(s_tty, s, strlen(s));
}

static void addline(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void addline(const char *fmt, ...) {
  if (s_nlines >= MAX_LINES) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s_lines[s_nlines], sizeof(s_lines[0]), fmt, ap);
  va_end(ap);
  s_nlines++;
}

/* ---- CPU and memory ------------------------------------------------------ */

typedef struct {
  uint32_t idle[portNUM_PROCESSORS];
  uint32_t now;
} cpu_sample_t;

static void cpu_sample(cpu_sample_t *s) {
  for (int c = 0; c < portNUM_PROCESSORS; c++) {
    s->idle[c] = (uint32_t)ulTaskGetIdleRunTimeCounterForCore(c);
  }
  s->now = (uint32_t)esp_timer_get_time();
}

/* Busy percentage of core c between two samples. */
static int cpu_load(const cpu_sample_t *a, const cpu_sample_t *b, int c) {
  uint32_t wall = b->now - a->now;
  uint32_t idle = b->idle[c] - a->idle[c];
  if (wall == 0 || idle >= wall) {
    return 0;
  }
  return (int)(100 - (uint64_t)idle * 100 / wall);
}

/* Green under 50%, yellow under 80%, red above. */
static const char *load_color(int pct) {
  return pct < 50 ? "\x1b[92m" : (pct < 80 ? "\x1b[93m" : "\x1b[91m");
}

/* One core's meter, as in htop: "0[|||||       23%]", the bars in the
 * load color, the figure in the meter's right end; `w` cells between the
 * brackets. */
#define METER_MIN 5
#define METER_MAX 30 /* two of them fit a line's bytes, escapes included */
static int cpu_meter(char *buf, size_t len, int core, int pct, int w) {
  char num[8];
  int nl = snprintf(num, sizeof(num), "%d%%", pct);
  int fill = (pct * w + 50) / 100;
  int n = snprintf(buf, len, "\x1b[96m%d\x1b[97m[%s", core, load_color(pct));
  for (int i = 0; i < w && n + 12 < (int)len; i++) {
    if (i == w - nl) {
      n += snprintf(buf + n, len - n, "\x1b[37m");
    }
    buf[n++] = i >= w - nl ? num[i - (w - nl)] : i < fill ? '|' : ' ';
  }
  n += snprintf(buf + n, len - n, "\x1b[97m]");
  return n;
}

/* All cores on one line, the meters sharing its width. */
static void cpu_line(const cpu_sample_t *prev, const cpu_sample_t *cur) {
  char text[LINE_MAX_];
  int w = (s_text_w - (portNUM_PROCESSORS - 1)) / portNUM_PROCESSORS - 3; /* "0[" and "]" */
  w = w < METER_MIN ? METER_MIN : w > METER_MAX ? METER_MAX : w;
  int n = 0;
  for (int c = 0; c < portNUM_PROCESSORS; c++) {
    if (c) {
      text[n++] = ' ';
    }
    n += cpu_meter(text + n, sizeof(text) - n, c, cpu_load(prev, cur, c), w);
  }
  text[n] = '\0';
  addline("%s", text);
}

/* "SRAM 120/337K" */
static int mem_part(char *buf, size_t len, const char *name, uint32_t caps) {
  size_t total = heap_caps_get_total_size(caps);
  if (total == 0) {
    return snprintf(buf, len, "\x1b[96m%s \x1b[97moff", name);
  }
  size_t used = total - heap_caps_get_free_size(caps);
  return snprintf(buf, len, "\x1b[96m%s \x1b[97m%u/%uK", name, (unsigned)(used / 1024), (unsigned)(total / 1024));
}

static void mem_line(void) {
  char sram[48], psram[48];
  mem_part(sram, sizeof(sram), "SRAM", MALLOC_CAP_INTERNAL);
  mem_part(psram, sizeof(psram), "PSRAM", MALLOC_CAP_SPIRAM);
  addline("%s  %s", sram, psram);
}

/* ---- the process tree ---------------------------------------------------- */

#define MAX_PROCS 12 /* all there can be (macjr.h) */

static sys_proc_t s_procs[MAX_PROCS];
static int s_nprocs;
/* run time of each PID at the last refresh, for the CPU column */
static struct {
  int pid;
  uint32_t runtime;
} s_prev_rt[MAX_PROCS];
static int s_nprev;

/* CPU share of process `p` since the last refresh, -1 if just seen. */
static int proc_cpu(const sys_proc_t *p, uint32_t wall) {
  for (int i = 0; i < s_nprev; i++) {
    if (s_prev_rt[i].pid == p->pid && wall > 0 && p->state != 'Z') {
      uint32_t ran = p->runtime - s_prev_rt[i].runtime;
      return ran >= wall ? 100 : (int)((uint64_t)ran * 100 / wall);
    }
  }
  return -1;
}

static bool has_later_sibling(int idx) {
  const sys_proc_t *p = &s_procs[idx];
  for (int i = 0; i < s_nprocs; i++) {
    if (s_procs[i].ppid == p->ppid && s_procs[i].pid > p->pid) {
      return true;
    }
  }
  return false;
}

static int proc_index(int pid) {
  for (int i = 0; i < s_nprocs; i++) {
    if (s_procs[i].pid == pid) {
      return i;
    }
  }
  return -1;
}

/* One line of the tree: "  12 S   3% ├─└─NAME" (CP866 box drawing). */
static void proc_line(int idx, uint32_t wall) {
  const sys_proc_t *p = &s_procs[idx];
  char tree[32] = "", cpu[16];
  /* the ancestors' columns, outermost first: │ where one has a sibling below */
  int chain[8], depth = 0;
  for (int at = proc_index(p->ppid); at >= 0 && depth < 8; at = proc_index(s_procs[at].ppid)) {
    chain[depth++] = at;
  }
  int n = 0;
  for (int d = depth - 1; d >= 0 && n < (int)sizeof(tree) - 3; d--) {
    tree[n++] = has_later_sibling(chain[d]) ? '\xB3' : ' '; /* │ */
    tree[n++] = ' ';
  }
  tree[n++] = has_later_sibling(idx) ? '\xC3' : '\xC0'; /* ├ └ */
  tree[n++] = '\xC4';                                    /* ─ */
  tree[n] = '\0';
  int pct = proc_cpu(p, wall);
  if (pct < 0) {
    snprintf(cpu, sizeof(cpu), "   -");
  } else {
    snprintf(cpu, sizeof(cpu), "%3d%%", pct);
  }
  const char *color = p->state == 'R' ? "\x1b[92m" : p->state == 'Z' ? "\x1b[90m" : "\x1b[97m";
  addline("%s%5d %c %s \x1b[37m%s%s%s", color, p->pid, p->state, cpu, tree, color, p->name);
}

/* Depth first from the kernel, children in PID order. */
static void proc_subtree(int ppid, uint32_t wall) {
  int last = -1;
  for (;;) {
    int next = -1;
    for (int i = 0; i < s_nprocs; i++) {
      if (s_procs[i].ppid == ppid && s_procs[i].pid > last && (next < 0 || s_procs[i].pid < s_procs[next].pid)) {
        next = i;
      }
    }
    if (next < 0) {
      return;
    }
    proc_line(next, wall);
    proc_subtree(s_procs[next].pid, wall);
    last = s_procs[next].pid;
  }
}

/* The header and the tree, the kernel (PID 0, CPU0's load) at its root. */
static void proc_lines(const cpu_sample_t *prev, const cpu_sample_t *cur) {
  uint32_t wall = cur->now - prev->now;
  s_nprocs = sys_procs(s_procs, MAX_PROCS);
  addline("\x1b[93m  PID S  CPU NAME");
  addline("\x1b[97m%5d %c %3d%% kernel", 0, 'R', cpu_load(prev, cur, 0));
  proc_subtree(0, wall);
  s_nprev = 0;
  for (int i = 0; i < s_nprocs; i++) {
    s_prev_rt[s_nprev].pid = s_procs[i].pid;
    s_prev_rt[s_nprev++].runtime = s_procs[i].runtime;
  }
}

/* ---- the page ------------------------------------------------------------ */

/* Rebuild the page's lines from the current stats: one line per thing,
 * as in top -- the summary, then the processes. */
static void build_lines(const cpu_sample_t *prev, const cpu_sample_t *cur) {
  s_nlines = 0;
  cpu_line(prev, cur);
  mem_line();

  char temp[16] = "n/a", clock[40] = "";
  float celsius;
  if (monitor_temperature(&celsius)) {
    snprintf(temp, sizeof(temp), "%.1fC", celsius);
  }
  time_t now = time(NULL);
  const struct tm *tm = localtime(&now);
  if (tm && tm->tm_year >= 120) { /* year >= 2020: the clock has been set (NTP) */
    snprintf(clock, sizeof(clock), "  \x1b[96mTime \x1b[97m%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
  }
  addline("\x1b[96mTemp \x1b[97m%s%s", temp, clock);

  uint64_t total, free_bytes;
  if (sdcard_info(&total, &free_bytes) == ESP_OK) {
    addline("\x1b[96mSD   \x1b[97m%lu/%lu MB free", (unsigned long)(free_bytes >> 20), (unsigned long)(total >> 20));
  } else {
    addline("\x1b[96mSD   \x1b[97mnot mounted");
  }

  char ssid[NET_SSID_MAX + 1], ip[40];
  uint8_t mac[6] = {0};
  bool online = net_wifi_status(ssid, ip);
  net_wifi_mac(mac);
  if (online) {
    for (char *c = ssid; *c; c++) {
      if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7F) {
        *c = '?'; /* the font has no UTF-8 */
      }
    }
    int room = s_text_w - 5 - 1 - 15; /* "WiFi ", a space, the longest address */
    addline("\x1b[96mWiFi \x1b[97m%.*s \x1b[37m%s", room > 4 ? room : 4, ssid, ip);
  } else {
    addline("\x1b[96mWiFi \x1b[97mnot connected");
  }
  addline("\x1b[96mMAC  \x1b[97m%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  proc_lines(prev, cur);
}

static void page_item(int index, char *text, size_t len, void *ctx) {
  (void)ctx;
  snprintf(text, len, "%s", index < s_nlines ? s_lines[index] : "");
}

/* A horizontal edge on `row`: corners l and r, ═ between, `label` in
 * brackets at column `col` (0-based; -1 centers it), left out if the tty
 * is too narrow for it. */
static void edge(int row, char l, char r, const char *label, const char *color, int col) {
  char bars[COLS_MAX + 1], buf[COLS_MAX + 96];
  int len = (int)strlen(label);
  memset(bars, '\xCD', s_cols); /* ═ */
  bars[0] = l;
  bars[s_cols - 1] = r;
  bars[s_cols] = '\0';
  if (col < 0) {
    col = (s_cols - (len + 2)) / 2;
  }
  if (col < 1 || col + len + 2 >= s_cols) {
    snprintf(buf, sizeof(buf), "\x1b[%d;1H" COLOR_FRAME "%s\x1b[0m", row, bars);
  } else {
    snprintf(buf, sizeof(buf), "\x1b[%d;1H" COLOR_FRAME "%.*s[%s%s" COLOR_FRAME "]%s\x1b[0m", row, col, bars,
             color, label, bars + col + len + 2);
  }
  out(buf);
}

/* Lay the page out for the tty's size and draw its frame. The scroll bar
 * is its right edge; the hint stays clear of the USB badge in the
 * panel's bottom-right corner. */
static void layout(void) {
  int top = s_list.top;
  s_cols = macjr_tty_cols(s_tty);
  s_rows = macjr_tty_rows(s_tty);
  if (s_cols > COLS_MAX) {
    s_cols = COLS_MAX;
  }
  s_text_w = s_cols - 2; /* the left edge, the scroll bar */
  out("\x1b[?25l\x1b[0m\x1b[2J");
  edge(1, '\xC9', '\xBB', "MacJr system monitor", COLOR_TITLE, -1); /* ╔ ╗ */
  for (int r = VIEW_ROW; r < s_rows; r++) {
    char buf[24];
    snprintf(buf, sizeof(buf), "\x1b[%d;1H" COLOR_FRAME "\xBA", r); /* ║ */
    out(buf);
  }
  edge(s_rows, '\xC8', '\xBC', "Cx close  P->x x->P", COLOR_HINT, 2); /* ╚ ╝ */
  macjr_tty_list_init(&s_list, VIEW_ROW, 2, s_cols - 1, s_rows - 2, page_item, NULL);
  macjr_tty_list_set_count(&s_list, s_nlines);
  macjr_tty_list_scroll(&s_list, top);
}

static bool size_changed(void) { /* an SSH client's window */
  int cols = macjr_tty_cols(s_tty);
  return (cols > COLS_MAX ? COLS_MAX : cols) != s_cols || macjr_tty_rows(s_tty) != s_rows;
}

static bool too_small(void) {
  return macjr_tty_cols(s_tty) < COLS_MIN || macjr_tty_rows(s_tty) < ROWS_MIN;
}

static void draw_page(void) {
  macjr_tty_list_draw_view(s_tty, &s_list);
  macjr_display_flush(s_tty);
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void)argc;
  (void)argv;
  s_tty = tty;
  if (too_small()) {
    printf("monitor: the terminal is too small\n");
    return 1;
  }
  int kbd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  if (kbd < 0) {
    printf("monitor: no keyboard\n");
    return 1;
  }
  cpu_sample_t prev, cur;
  cpu_sample(&prev);
  layout();
  macjr_display_flush(tty);

  unsigned next = sys_millis() + FIRST_MS;
  for (;;) {
    int left = (int)(next - sys_millis());
    if (left <= 0) { /* refresh due */
      if (too_small()) {
        break;
      }
      if (size_changed()) {
        layout();
      }
      cpu_sample(&cur);
      build_lines(&prev, &cur);
      prev = cur;
      macjr_tty_list_set_count(&s_list, s_nlines);
      draw_page();
      next = sys_millis() + REFRESH_MS;
      continue;
    }
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(kbd, &rd);
    struct timeval tv = {.tv_sec = left / 1000, .tv_usec = (left % 1000) * 1000};
    uint8_t key;
    if (select(kbd + 1, &rd, NULL, NULL, &tv) <= 0 || read(kbd, &key, 1) != 1 || KBD_IS_CHORD(key) ||
        monitor_is_open()) { /* F + K over this one: the keys are that one's */
      continue;
    }
    if (key == KEY_ESC) {
      break;
    }
    int delta = key == KEY_MK_P_TO_X ? -1 : key == KEY_MK_X_TO_P ? 1 : key == KEY_MK_HOME ? -s_list.count
                : key == KEY_MK_END  ? s_list.count
                                     : 0;
    if (delta && macjr_tty_list_scroll(&s_list, delta)) {
      draw_page();
    }
  }
  close(kbd);
  out("\x1b[0m\x1b[2J\x1b[H\x1b[?25h");
  macjr_display_flush(tty);
  return 0;
}
