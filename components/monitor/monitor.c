/*
 * The board's system keys: a task that sits on /dev/kbrd waiting for the
 * F + key chords. MONITOR_KEY shows the system monitor over whatever runs:
 * the page itself is a program, /bin/monitor.elf (apps/monitor), started
 * on a tty of its own on the panel (monitor_set_page(): main.c gives it a
 * pty), which comes to the front; the next MONITOR_KEY, or the program's
 * end, puts the programs' tty back. The program under it goes on writing
 * to its tty meanwhile, in the background, so what it shows is up to date
 * when it comes back. This task types the keys for the page.
 *
 * The windows (a screenshot's outcome, Wi-Fi, the firmware selector, the F
 * + key list) are drawn here, on a tty of this task's own, over a copy of
 * the screen that was shown.
 *
 * Pressing F puts up a window with the F + key chords over the screen
 * at once, until F is let go or a key comes in.
 *
 * FIRMWARE_KEY puts up the firmware selector: MacJr or SDR, each in its
 * own flash slot; choosing one restarts the board into it.
 */
#include "monitor.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "driver/temperature_sensor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "keyboard.h"
#include "tty/window.h"
#include "usbdev.h"

#if !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
#error "apps/monitor needs CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS for CPU load"
#endif

#define POLL_MS 50      /* key polling while the monitor is shown */
#define TASK_STACK 6144 /* screenshots encode a PNG here */
#define TASK_PRIO 3

/* The window that shows a screenshot's outcome */
#define NOTICE_MS 1000
#define NOTICE_W  36 /* frame included; fits "SHOTS/SHOT-20261230-111451-2.PNG" */
#define NOTICE_H  5

static const char *TAG = "monitor";

static void take_screenshot(void);

static macjr_tty_t *s_tty;  /* the programs' tty: screenshots of the display */
static macjr_tty_t *s_mon;  /* this task's own: the windows */
static macjr_tty_t *s_page; /* the monitor program's, while it is open */
static volatile bool s_open;
static volatile bool s_enabled = true; /* MONITOR_KEY handled */
static temperature_sensor_handle_t s_tsens;

bool monitor_temperature(float *celsius) {
  return s_tsens && temperature_sensor_get_celsius(s_tsens, celsius) == ESP_OK;
}

/* ---- MONITOR_KEY: the monitor program ----------------------------------- */

static const monitor_page_t *s_page_ops;

void monitor_set_page(const monitor_page_t *page) {
  s_page_ops = page;
}

/* The tty the panel shows when no window is up. */
static macjr_tty_t *under(void) {
  return s_page ? s_page : s_tty;
}

static void notice(const char *title, const char *text, const char *fg);

/* Show the monitor until MONITOR_KEY comes in again on fd (non-blocking)
 * or the program ends (Cx). */
static void run_monitor(int fd) {
  if (!s_page_ops) {
    return;
  }
  s_open = true; /* keys are the monitor's now */
  macjr_tty_t *page = NULL;
  esp_err_t err = s_page_ops->open(&page);
  if (err != ESP_OK) {
    s_open = false;
    notice("System monitor", err == ESP_ERR_NOT_FOUND ? "No /bin/monitor.elf" : esp_err_to_name(err), "93");
    return;
  }
  s_page = page;
  macjr_tty_set_front(s_page);
  while (s_page_ops->running()) {
    uint8_t key;
    if (read(fd, &key, 1) != 1) {
      vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    } else if (key == MONITOR_KEY) {
      break;
    } else if (key == SCREENSHOT_KEY) {
      take_screenshot();
    } else if (!KBD_IS_CHORD(key)) {
      s_page_ops->key(key);
    }
  }
  s_page = NULL;
  macjr_tty_set_front(s_tty); /* before its tty goes */
  s_page_ops->close();
  s_open = false;
}

/* A centered window with a title in its top edge and a line of text, on
 * this task's tty over a copy of what was on screen: the program's
 * screen, or the monitor's page. What is under it goes on in the
 * background meanwhile. */
typedef struct {
  bool was_open; /* the monitor page is under it */
  macjr_tty_window_t win;
} notice_t;

/* (Re)draw the window's contents. */
static void notice_set(notice_t *n, const char *title, const char *text, const char *fg) {
  macjr_tty_window_draw(s_mon, &n->win, title);
  macjr_tty_window_text(s_mon, &n->win, (NOTICE_H - 2) / 2, fg, true, text);
  macjr_display_flush(s_mon);
}

/* Make room for a `w` x `h` window: the screen under it copied to this
 * task's tty; false if it can't be copied (nothing shown). The caller
 * draws the window and brings the tty to the front. */
static bool overlay_open(notice_t *n, int w, int h) {
  macjr_tty_screen_t *shown = macjr_tty_save_screen(under());
  if (!shown) {
    return false;
  }
  macjr_tty_restore_screen(s_mon, shown);
  n->was_open = s_open;
  s_open = true;
  macjr_tty_window_center(s_mon, &n->win, w, h);
  return true;
}

/* Put the window up; false if a screen can't be copied (nothing shown). */
static bool notice_open(notice_t *n, const char *title, const char *text, const char *fg) {
  if (!overlay_open(n, NOTICE_W, NOTICE_H)) {
    return false;
  }
  notice_set(n, title, text, fg);
  macjr_tty_set_front(s_mon);
  return true;
}

/* Take the window down: what was under it back. */
static void notice_close(notice_t *n) {
  macjr_tty_set_front(under());
  s_open = n->was_open;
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
 * nothing is plugged in, [usb/kbrd] [usb/mouse] [usb/flash] [usb/cam] in green,
 * [usb/?] in yellow for a device we don't know; none while the host is off.
 * Called by the USB host (usb_host_set_cb) on every change. */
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
    case USB_HOST_MOUSE:
      macjr_tty_set_badge("usb/mouse", 10);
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
  macjr_tty_set_front(s_mon);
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

#define HELP_POLL_MS 10  /* the monitor task's key polling */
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
static bool s_help_f;         /* F was down at the previous poll */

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

/* Between keys: up as soon as F goes down, down when it is let go. */
static void help_poll(void) {
  bool f_down = keyboard_key_down(KEY_MK_F);
  if (!f_down) {
    help_hide();
    s_help_armed = false;
    s_help_f = false;
    return;
  }
  if (!s_help_f) { /* F just went down */
    s_help_f = true;
    s_help_armed = true;
  }
  if (s_help_armed && !s_help && !s_open) {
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
