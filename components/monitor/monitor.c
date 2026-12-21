/*
 * System monitor: a task that sits on /dev/kbrd waiting for MONITOR_KEY.
 * It is a console app with a tty of its own, a second console on the
 * display: MONITOR_KEY brings that tty to the front with a live status
 * page, the next one puts the program's tty back. The program goes on
 * writing to its tty meanwhile, in the background, so what it shows is up
 * to date when it comes back. The monitor only talks to its tty.
 *
 * CPU load comes from FreeRTOS run-time stats: the share of wall time each
 * core's idle task did NOT run since the previous refresh (both counters
 * are esp_timer microseconds, so 32-bit wrap-around cancels out in deltas).
 *
 * Holding F alone (HELP_HOLD_MS) puts up a window with the F + key
 * chords over the screen, until F is let go or a key comes in.
 *
 * FIRMWARE_KEY puts up the firmware selector: MacJr or SDR, each in its
 * own flash slot; choosing one restarts the board into it.
 *
 * Every line fits a 40-column screen; the page takes the tty's size.
 */
#include "esp_attr.h"
#include "monitor.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "keyboard.h"
#include "net.h"
#include "sdcard.h"
#include "tty/list.h"
#include "tty/window.h"
#include "usbdev.h"

#if !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
#error "monitor needs CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS for CPU load"
#endif

#define REFRESH_MS 1000
#define POLL_MS 50       /* key polling while the monitor is shown */
#define TASK_STACK 6144 /* screenshots encode a PNG here */
#define TASK_PRIO 3

/* The window that shows a screenshot's outcome */
#define NOTICE_MS 1000
#define NOTICE_W  30 /* frame included */
#define NOTICE_H  5

static const char *TAG = "monitor";

static void take_screenshot(void);

static macjr_tty_t *s_tty;  /* the programs' tty: screenshots of the display */
static macjr_tty_t *s_mon;  /* the monitor's own */
static volatile bool s_open;
static volatile bool s_enabled = true; /* MONITOR_KEY handled */
static temperature_sensor_handle_t s_tsens;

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

static void out(const char *s) {
  macjr_tty_write(s_mon, s, strlen(s));
}

/* The page is built as a list of lines and shown through the scrollable
 * list widget (from row 2 to the row above the bottom edge, scroll bar in
 * the last column), so it can hold more than fits on screen. */
#define MON_VIEW_ROW 2
#define MON_VIEW_H   (macjr_tty_rows(s_mon) - 2) /* the edges */
#define MON_MAX_LINES 32
static EXT_RAM_BSS_ATTR char s_lines[MON_MAX_LINES][128]; /* PSRAM */
static int s_nlines;
static macjr_tty_list_t s_list;

static void addline(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void addline(const char *fmt, ...) {
  if (s_nlines >= MON_MAX_LINES) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s_lines[s_nlines], sizeof(s_lines[0]), fmt, ap);
  va_end(ap);
  s_nlines++;
}

/* Green under 50%, yellow under 80%, red above. */
static const char *load_color(int pct) {
  return pct < 50 ? "\x1b[92m" : (pct < 80 ? "\x1b[93m" : "\x1b[91m");
}

/* One core's meter, as in htop: "0[|||||       23%]", the bars in the
 * load color, the figure in the meter's right end. */
#define METER_W 15 /* cells between the brackets */
static int cpu_meter(char *out, size_t len, int core, int pct) {
  char num[8];
  int nl = snprintf(num, sizeof(num), "%d%%", pct);
  int fill = (pct * METER_W + 50) / 100;
  int n = snprintf(out, len, "\x1b[96m%d\x1b[97m[%s", core, load_color(pct));
  for (int i = 0; i < METER_W && n + 8 < (int)len; i++) {
    if (i == METER_W - nl) {
      n += snprintf(out + n, len - n, "\x1b[37m");
    }
    out[n++] = i >= METER_W - nl ? num[i - (METER_W - nl)] : i < fill ? '|' : ' ';
  }
  n += snprintf(out + n, len - n, "\x1b[97m]");
  return n;
}

/* All cores on one line. */
static void cpu_line(const cpu_sample_t *prev, const cpu_sample_t *cur) {
  char text[sizeof(s_lines[0])];
  int n = 0;
  for (int c = 0; c < portNUM_PROCESSORS && n < (int)sizeof(text) - 1; c++) {
    if (c) {
      text[n++] = ' ';
    }
    n += cpu_meter(text + n, sizeof(text) - n, c, cpu_load(prev, cur, c));
  }
  text[n] = '\0';
  addline("%s", text);
}

/* "SRAM 120/337K  PSRAM 1500/8192K" */
static int mem_part(char *out, size_t len, const char *name, uint32_t caps) {
  size_t total = heap_caps_get_total_size(caps);
  size_t used = total - heap_caps_get_free_size(caps);
  return snprintf(out, len, "\x1b[96m%s \x1b[97m%u/%uK", name, (unsigned)(used / 1024), (unsigned)(total / 1024));
}

static void mem_line(void) {
  char text[sizeof(s_lines[0])];
  int n = mem_part(text, sizeof(text), "SRAM", MALLOC_CAP_INTERNAL);
#if CONFIG_SPIRAM
  if (esp_psram_is_initialized()) {
    n += snprintf(text + n, sizeof(text) - n, "  ");
    mem_part(text + n, sizeof(text) - n, "PSRAM", MALLOC_CAP_SPIRAM);
  } else
#endif
  {
    snprintf(text + n, sizeof(text) - n, "  \x1b[96mPSRAM \x1b[97moff");
  }
  addline("%s", text);
}

/* ---- the process tree ---------------------------------------------------- */

#define MAX_PROCS 8

static monitor_procs_cb_t s_procs_cb;
static monitor_proc_t s_procs[MAX_PROCS];
static int s_nprocs;
/* run time of each PID at the last refresh, for the CPU column */
static struct {
  int pid;
  uint32_t runtime;
} s_prev_rt[MAX_PROCS];
static int s_nprev;

void monitor_set_procs_cb(monitor_procs_cb_t cb) {
  s_procs_cb = cb;
}

/* CPU share of process `p` since the last refresh, -1 if just seen. */
static int proc_cpu(const monitor_proc_t *p, uint32_t wall) {
  for (int i = 0; i < s_nprev; i++) {
    if (s_prev_rt[i].pid == p->pid && wall > 0 && p->state != 'Z') {
      uint32_t ran = p->runtime - s_prev_rt[i].runtime;
      return ran >= wall ? 100 : (int)((uint64_t)ran * 100 / wall);
    }
  }
  return -1;
}

static bool has_later_sibling(int idx) {
  const monitor_proc_t *p = &s_procs[idx];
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
  const monitor_proc_t *p = &s_procs[idx];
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
  /* children of `ppid` in PID order (a handful: plain selection) */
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
  s_nprocs = s_procs_cb ? s_procs_cb(s_procs, MAX_PROCS) : 0;
  addline("\x1b[93m  PID S  CPU NAME");
  addline("\x1b[97m%5d %c %3d%% kernel", 0, 'R', cpu_load(prev, cur, 0));
  proc_subtree(0, wall);
  s_nprev = 0;
  for (int i = 0; i < s_nprocs; i++) {
    s_prev_rt[s_nprev].pid = s_procs[i].pid;
    s_prev_rt[s_nprev++].runtime = s_procs[i].runtime;
  }
}

/* Rebuild the page's lines from the current stats: one line per thing,
 * as in top -- the summary, then the processes. */
static void build_lines(const cpu_sample_t *prev, const cpu_sample_t *cur) {
  s_nlines = 0;
  cpu_line(prev, cur);
  mem_line();

  char line[sizeof(s_lines[0])];
  int n;
  float celsius;
  if (s_tsens && temperature_sensor_get_celsius(s_tsens, &celsius) == ESP_OK) {
    n = snprintf(line, sizeof(line), "\x1b[96mTemp \x1b[97m%.1fC", celsius);
  } else {
    n = snprintf(line, sizeof(line), "\x1b[96mTemp \x1b[97mn/a");
  }
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  if (tm.tm_year >= 120) { /* year >= 2020: the clock has been set (NTP) */
    snprintf(line + n, sizeof(line) - n, "  \x1b[96mTime \x1b[97m%02d:%02d:%02d", tm.tm_hour, tm.tm_min,
             tm.tm_sec);
  }
  addline("%s", line);

  uint64_t total, free_bytes;
  if (sdcard_info(&total, &free_bytes) == ESP_OK) {
    addline("\x1b[96mSD   \x1b[97m%lu/%lu MB free", (unsigned long)(free_bytes >> 20), (unsigned long)(total >> 20));
  } else {
    addline("\x1b[96mSD   \x1b[97mnot mounted");
  }

  char ssid[NET_SSID_MAX + 1], ip[40];
  uint8_t mac[6];
  bool online = net_wifi_status(ssid, ip);
  net_wifi_mac(mac);
  if (online) {
    for (char *c = ssid; *c; c++) {
      if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7F) {
        *c = '?'; /* the font has no UTF-8 */
      }
    }
    addline("\x1b[96mWiFi \x1b[97m%.14s \x1b[37m%s", ssid, ip);
  } else {
    addline("\x1b[96mWiFi \x1b[97mnot connected");
  }
  addline("\x1b[96mMAC  \x1b[97m%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  proc_lines(prev, cur);
}

static void mon_item(int index, char *text, size_t len, void *ctx) {
  (void)ctx;
  snprintf(text, len, "%s", index < s_nlines ? s_lines[index] : "");
}

/* The frame, as the navigator's: double lines in grey, the page's scroll
 * bar for the right edge.
 *
 *   ╔═════════[MacJr system monitor]═════════╗
 *   ║ ...                                    ▲
 *   ╚═[F+K close  P->x x->P]═════════════════╝
 *
 * (the hint stays clear of the USB badge in the bottom-right corner) */
#define MON_COLS_MAX 160 /* the widest tty drawn */
#define MON_COLS     (macjr_tty_cols(s_mon) > MON_COLS_MAX ? MON_COLS_MAX : macjr_tty_cols(s_mon))
#define COLOR_FRAME  "\x1b[0;37m"
#define COLOR_TITLE  "\x1b[0;97;40m"
#define COLOR_HINT   "\x1b[0;90;40m"

/* A horizontal edge on `row`: corners l and r, ═ between, `label` in
 * brackets at column `col` (0-based; -1 centers it). */
static void edge(int row, char l, char r, const char *label, const char *color, int col) {
  char bars[MON_COLS_MAX + 1];
  int cols = MON_COLS;
  int len = (int)strlen(label);
  memset(bars, '\xCD', cols); /* ═ */
  bars[0] = l;
  bars[cols - 1] = r;
  bars[cols] = '\0';
  if (col < 0) {
    col = (cols - (len + 2)) / 2;
  }
  char buf[MON_COLS_MAX + 96];
  snprintf(buf, sizeof(buf), "\x1b[%d;1H" COLOR_FRAME "%.*s[%s%s" COLOR_FRAME "]%s\x1b[0m", row, col, bars,
           color, label, bars + col + len + 2);
  out(buf);
}

static void draw_static(void) {
  out("\x1b[?25l\x1b[0m\x1b[2J");
  edge(1, '\xC9', '\xBB', "MacJr system monitor", COLOR_TITLE, -1); /* ╔ ╗ */
  for (int r = MON_VIEW_ROW; r < MON_VIEW_ROW + MON_VIEW_H; r++) {
    char buf[24];
    snprintf(buf, sizeof(buf), "\x1b[%d;1H" COLOR_FRAME "\xBA", r); /* ║ */
    out(buf);
  }
  edge(MON_VIEW_ROW + MON_VIEW_H, '\xC8', '\xBC', "F+K close  P->x x->P", COLOR_HINT, 2); /* ╚ ╝ */
}

/* Rebuild the lines and redraw the scrollable page. */
static void draw_stats(const cpu_sample_t *prev, const cpu_sample_t *cur) {
  build_lines(prev, cur);
  macjr_tty_list_set_count(&s_list, s_nlines);
  macjr_tty_list_draw_view(s_mon, &s_list);
  macjr_display_flush(s_mon);
}

/* Show the monitor until MONITOR_KEY comes in again on fd (non-blocking). */
static void run_monitor(int fd) {
  s_open = true; /* keys are the monitor's now */
  draw_static();
  macjr_tty_set_front(s_mon);
  macjr_tty_list_init(&s_list, MON_VIEW_ROW, 2, MON_COLS - 1, MON_VIEW_H, mon_item, NULL);
  cpu_sample_t prev, cur;
  cpu_sample(&prev);
  vTaskDelay(pdMS_TO_TICKS(100)); /* first CPU figures after 100 ms, not 1 s */

  TickType_t next = xTaskGetTickCount();
  for (;;) {
    if ((int32_t)(xTaskGetTickCount() - next) >= 0) { /* refresh due */
      cpu_sample(&cur);
      draw_stats(&prev, &cur);
      prev = cur;
      next = xTaskGetTickCount() + pdMS_TO_TICKS(REFRESH_MS);
    }
    uint8_t key;
    if (read(fd, &key, 1) == 1) {
      if (key == MONITOR_KEY) {
        break;
      } else if (key == SCREENSHOT_KEY) {
        take_screenshot();
      } else if (key == KEY_MK_P_TO_X || key == KEY_MK_X_TO_P || key == KEY_MK_HOME || key == KEY_MK_END) {
        int delta = key == KEY_MK_P_TO_X ? -1 : key == KEY_MK_X_TO_P ? 1 : key == KEY_MK_HOME ? -s_list.count : s_list.count;
        if (macjr_tty_list_scroll(&s_list, delta)) {
          macjr_tty_list_draw_view(s_mon, &s_list);
          macjr_display_flush(s_mon);
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(POLL_MS));
  }

  macjr_tty_set_front(s_tty);
  s_open = false;
}

/* A centered window with a title in its top edge and a line of text, on
 * the monitor's tty over a copy of what was on screen: the program's
 * screen, or the monitor page (kept and put back after). The program
 * goes on in the background meanwhile, as under the monitor page. */
typedef struct {
  macjr_tty_screen_t *saved; /* the monitor page, when it was open */
  bool was_open;
  macjr_tty_window_t win;
} notice_t;

/* (Re)draw the window's contents. */
static void notice_set(notice_t *n, const char *title, const char *text, const char *fg) {
  macjr_tty_window_draw(s_mon, &n->win, title);
  macjr_tty_window_text(s_mon, &n->win, (NOTICE_H - 2) / 2, fg, true, text);
  macjr_display_flush(s_mon);
}

/* Put an empty `w` x `h` window's place up (the screen under it copied to
 * the monitor's tty, which comes to the front); false if a screen can't be
 * copied (nothing shown). The caller draws the window. */
static bool overlay_open(notice_t *n, int w, int h) {
  n->was_open = s_open;
  if (n->was_open) {
    n->saved = macjr_tty_save_screen(s_mon); /* the page, put back after */
    if (!n->saved) {
      return false;
    }
  } else {
    macjr_tty_screen_t *shown = macjr_tty_save_screen(s_tty);
    if (!shown) {
      return false;
    }
    macjr_tty_restore_screen(s_mon, shown); /* the program's screen, under the window */
    n->saved = NULL;
    s_open = true;
  }
  macjr_tty_window_center(s_mon, &n->win, w, h);
  return true;
}

/* Put the window up; false if a screen can't be copied (nothing shown). */
static bool notice_open(notice_t *n, const char *title, const char *text, const char *fg) {
  if (!overlay_open(n, NOTICE_W, NOTICE_H)) {
    return false;
  }
  notice_set(n, title, text, fg);
  if (!n->was_open) {
    macjr_tty_set_front(s_mon);
  }
  return true;
}

/* Take the window down: the monitor page back, or the program's tty. */
static void notice_close(notice_t *n) {
  if (n->was_open) {
    macjr_tty_restore_screen(s_mon, n->saved);
    macjr_display_flush(s_mon);
  } else {
    macjr_tty_set_front(s_tty);
    s_open = false;
  }
}

/* Show the window for NOTICE_MS. */
static void notice(const char *title, const char *text, const char *fg) {
  notice_t n;
  if (notice_open(&n, title, text, fg)) {
    vTaskDelay(pdMS_TO_TICKS(NOTICE_MS));
    notice_close(&n);
  }
}

/* SCREENSHOT_KEY: grab the picture, then say so at once -- the window
 * isn't in the picture -- while it is written to the card, which takes a
 * moment; then the outcome in the same window. */
static void take_screenshot(void) {
  char msg[48];
  uint8_t *rgb = screenshot_grab(s_tty, msg, sizeof(msg));
  if (!rgb) {
    notice("Screenshot failed", msg, "93");
    return;
  }
  notice_t n;
  bool shown = notice_open(&n, "Taking screenshot", "Saving to the SD card...", "97");
  bool ok = screenshot_write(s_tty, rgb, msg, sizeof(msg));
  if (!shown) {
    notice(ok ? "Screenshot taken" : "Screenshot failed", msg, ok ? "97" : "93");
    return;
  }
  notice_set(&n, ok ? "Screenshot taken" : "Screenshot failed", msg, ok ? "97" : "93");
  vTaskDelay(pdMS_TO_TICKS(NOTICE_MS));
  notice_close(&n);
}

/* The USB host's state in the corner badge (tty.h): [usb/] in red while
 * nothing is plugged in, [usb/kbrd] [usb/flash] [usb/cam] in green, [usb/?]
 * in yellow for a device we don't know; none while the host is off. Called
 * by the USB host (usb_host_set_cb) on every change. */
static void usb_badge(usb_host_dev_t dev) {
  switch (dev) {
    case USB_HOST_OFF:
      macjr_tty_set_badge(NULL, 0);
      break;
    case USB_HOST_EMPTY:
      macjr_tty_set_badge("usb/", 9);
      break;
    case USB_HOST_KBRD:
      macjr_tty_set_badge("usb/kbrd", 10);
      break;
    case USB_HOST_FLASH:
      macjr_tty_set_badge("usb/flash", 10);
      break;
    case USB_HOST_CAM:
      macjr_tty_set_badge("usb/cam", 10);
      break;
    default:
      macjr_tty_set_badge("usb/?", 11);
      break;
  }
}

/* USB_HOST_KEY: switch the USB host on or off. The badge shows it; a
 * window only when it can't start. */
static void toggle_usb_host(void) {
  if (usb_host_active()) {
    usb_host_stop();
    return;
  }
  esp_err_t err = usb_host_start();
  if (err == ESP_ERR_INVALID_STATE) {
    notice("USB host", "USB is in use", "93");
  } else if (err != ESP_OK) {
    notice("USB host", esp_err_to_name(err), "93");
  }
}

/* WIFI_KEY: toggle Wi-Fi through the firmware's callback, and say so. */
static monitor_wifi_cb_t s_wifi_cb;

static void toggle_wifi(void) {
  if (!s_wifi_cb) {
    return;
  }
  bool on = s_wifi_cb();
  notice("Wi-Fi", on ? "On: joining the network" : "Off", "97");
}

void monitor_set_wifi_cb(monitor_wifi_cb_t cb) {
  s_wifi_cb = cb;
}

/* ---- FIRMWARE_KEY: the firmware selector ------------------------------ */

#define FW_MAX 4
#define FW_W   30 /* frame included */

static monitor_fw_list_cb_t s_fw_list;
static monitor_fw_boot_cb_t s_fw_boot;

void monitor_set_firmware_cb(monitor_fw_list_cb_t list, monitor_fw_boot_cb_t boot) {
  s_fw_list = list;
  s_fw_boot = boot;
}

/* The list, `sel` marked, and the keys under it. */
static void firmware_draw(notice_t *n, const monitor_fw_t *fw, int count, int sel) {
  char line[48]; /* cut to the window by macjr_tty_window_text */
  macjr_tty_window_draw(s_mon, &n->win, "Boot firmware");
  for (int i = 0; i < count; i++) {
    snprintf(line, sizeof(line), "%c%d %-6s %-10.10s %s", i == sel ? '>' : ' ', i + 1, fw[i].name,
             fw[i].present ? fw[i].version : "(empty)", fw[i].running ? "runs" : "");
    macjr_tty_window_text(s_mon, &n->win, i, i == sel ? "93" : fw[i].present ? "97" : "37", false, line);
  }
  /* CP866: В↑ is drawn \x82^ (no arrows in the font) */
  macjr_tty_window_text(s_mon, &n->win, count + 1, "37", true, "\x82^ boot   Cx close");
  macjr_display_flush(s_mon);
}

/* The next present firmware from `sel` in direction `dir`, or `sel`. */
static int firmware_step(const monitor_fw_t *fw, int count, int sel, int dir) {
  for (int i = sel + dir; i >= 0 && i < count; i += dir) {
    if (fw[i].present) {
      return i;
    }
  }
  return sel;
}

static void choose_firmware(int fd) {
  monitor_fw_t fw[FW_MAX];
  int count = (s_fw_list && s_fw_boot) ? s_fw_list(fw, FW_MAX) : 0;
  if (count <= 0) {
    return;
  }
  int sel = 0;
  for (int i = 0; i < count; i++) {
    if (fw[i].running) {
      sel = i;
    }
  }
  notice_t n;
  if (!overlay_open(&n, FW_W, count + 4)) { /* the list, a blank line, the keys */
    return;
  }
  firmware_draw(&n, fw, count, sel);
  if (!n.was_open) {
    macjr_tty_set_front(s_mon);
  }
  int chosen = -1;
  for (;;) {
    uint8_t key;
    if (read(fd, &key, 1) != 1) {
      vTaskDelay(pdMS_TO_TICKS(POLL_MS));
      continue;
    }
    if (key == KEY_ESC || key == FIRMWARE_KEY) {
      break;
    } else if (key == KEY_MK_ENTER) {
      chosen = sel;
      break;
    } else if (key == SCREENSHOT_KEY) {
      take_screenshot();
      continue;
    }
    int to = sel;
    if (key == KEY_MK_P_TO_X || key == KEY_MK_X_TO_P) {
      to = firmware_step(fw, count, sel, key == KEY_MK_P_TO_X ? -1 : 1);
    } else {
      static const uint8_t digits[] = {KEY_MK_1, KEY_MK_2, KEY_MK_3, KEY_MK_4};
      for (int i = 0; i < count && i < FW_MAX; i++) {
        if (key == digits[i] && fw[i].present) {
          to = i;
        }
      }
    }
    if (to != sel) {
      sel = to;
      firmware_draw(&n, fw, count, sel);
    }
  }
  if (chosen < 0 || fw[chosen].running) {
    notice_close(&n);
    return;
  }
  char text[32];
  snprintf(text, sizeof(text), "Restarting into %s...", fw[chosen].name);
  notice_close(&n);
  notice_t r;
  bool shown = notice_open(&r, "Boot firmware", text, "97");
  vTaskDelay(pdMS_TO_TICKS(NOTICE_MS / 2));
  esp_err_t err = s_fw_boot(chosen); /* returns only on failure */
  if (shown) {
    notice_close(&r);
  }
  notice("Cannot boot it", esp_err_to_name(err), "93");
}

void monitor_set_enabled(bool on) {
  s_enabled = on;
}

bool monitor_is_open(void) {
  return s_open;
}

/* ---- F held alone: the chords ------------------------------------------ */

#define HELP_HOLD_MS 150 /* F down this long, alone: the window goes up (a tap is shorter) */
#define HELP_POLL_MS 20  /* the monitor task's key polling */
#define HELP_W       32  /* frame included */

/* The F + key chords (keyboard.h), as the window lists them. The font has
 * no arrows: ↑ ↓ are drawn as ^ v. CP866: А↑ БП В↑ С/П. */
static const char *const s_help_lines[] = {
    "K     system monitor",
    "Cx    kill active process",
    "^v    screenshot",
    "\x80^    USB host on/off",
    "\x81\x8F    Wi-Fi on/off",
    "\x82^    file menu *",
    "\x91/\x8F   SD card as USB drive *",
    "/-/   boot MacJr / SDR",
};
#define HELP_LINES ((int)(sizeof(s_help_lines) / sizeof(s_help_lines[0])))

static bool s_help;           /* the window is up */
static bool s_help_armed;     /* F is down, no key came since it went down */
static TickType_t s_help_down; /* when F went down */

/* Put the window up over the program's screen, on the monitor's tty. The
 * monitor isn't "open" (s_open): programs keep getting their keys. */
static void help_show(void) {
  macjr_tty_screen_t *shown = macjr_tty_save_screen(s_tty);
  if (!shown) {
    return;
  }
  macjr_tty_restore_screen(s_mon, shown);
  macjr_tty_window_t win;
  macjr_tty_window_center(s_mon, &win, HELP_W, HELP_LINES + 3);
  macjr_tty_window_draw(s_mon, &win, "F + key");
  for (int i = 0; i < HELP_LINES; i++) {
    macjr_tty_window_text(s_mon, &win, i, "97", false, s_help_lines[i]);
  }
  macjr_tty_window_text(s_mon, &win, HELP_LINES, "37", false, "* in the boot menu only");
  macjr_display_flush(s_mon);
  macjr_tty_set_front(s_mon);
  s_help = true;
}

static void help_hide(void) {
  if (s_help) {
    macjr_tty_set_front(s_tty);
    s_help = false;
  }
}

/* Between keys: up after F is held alone for HELP_HOLD_MS, down when it
 * is let go. */
static void help_poll(void) {
  bool f_down = keyboard_key_down(KEY_MK_F);
  if (!f_down) {
    help_hide();
    s_help_armed = false;
    s_help_down = 0;
    return;
  }
  if (!s_help_down) { /* F just went down */
    s_help_down = xTaskGetTickCount();
    s_help_armed = true;
  }
  if (s_help_armed && !s_help && !s_open && xTaskGetTickCount() - s_help_down >= pdMS_TO_TICKS(HELP_HOLD_MS)) {
    help_show();
  }
}

static void monitor_task(void *arg) {
  (void)arg;
  int fd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  if (fd < 0) {
    ESP_LOGE(TAG, "open %s failed: errno %d", KBD_DEV_PATH, errno);
    vTaskDelete(NULL);
    return;
  }
  for (;;) {
    uint8_t key;
    if (read(fd, &key, 1) != 1) {
      help_poll();
      vTaskDelay(pdMS_TO_TICKS(HELP_POLL_MS));
      continue;
    }
    /* any key, a chord included: the F window goes first (not in a
     * screenshot), and doesn't come back until F is pressed again */
    help_hide();
    s_help_armed = false;
    if (key == MONITOR_KEY && s_enabled) {
      run_monitor(fd);
    } else if (key == SCREENSHOT_KEY) {
      take_screenshot();
    } else if (key == USB_HOST_KEY) {
      toggle_usb_host();
    } else if (key == WIFI_KEY) {
      toggle_wifi();
    } else if (key == FIRMWARE_KEY) {
      choose_firmware(fd);
    }
  }
}

esp_err_t monitor_start(macjr_tty_t *tty, macjr_tty_t *own) {
  if (!tty || !own || own == tty) {
    return ESP_ERR_INVALID_ARG;
  }
  s_tty = tty;
  s_mon = own;

  temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
  if (temperature_sensor_install(&tcfg, &s_tsens) != ESP_OK || temperature_sensor_enable(s_tsens) != ESP_OK) {
    ESP_LOGW(TAG, "temperature sensor unavailable");
    s_tsens = NULL;
  }

  usb_host_set_cb(usb_badge);
  usb_badge(usb_host_device());

  if (xTaskCreate(monitor_task, "monitor", TASK_STACK, NULL, TASK_PRIO, NULL) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}
