/*
 * HOMEKIT.ELF -- the board as an Apple HomeKit accessory (esp-homekit-sdk,
 * the open, uncertified variant: the Home app asks "Add Anyway").
 *
 *   homekit       run the accessory while the program runs
 *   homekit -r    forget every pairing (the Home app then needs the code again)
 *
 * Needs Wi-Fi (F + БП, or the WIFI program). The accessory has
 *   - a lamp: on/off and brightness, drawn on the screen; the Home app and
 *     the keys both switch it, and each sees the other's changes
 *   - a button: С/П presses it (a "single press" for Home automations)
 *
 * Until it is paired the screen shows the setup QR code (Home app: Add
 * Accessory, scan it) and the setup code. The code and the setup ID are
 * made once per board and kept in NVS (SETUP_NS), as the pairings are
 * (the SDK's keystore); the Wi-Fi network stays the WIFI program's.
 *
 *   ════════════════[HomeKit]═══════════════
 *   █▀▀▀▀▀█ ▄▀ █▀▀▀▀▀█  MacJr A1B2C3
 *   █ ███ █ ▀█ █ ███ █
 *   ...                 Code 482-91-037
 *                       Not paired
 *                       Lamp off  50%
 *    В↑ lamp  П→x x→П dim  С/П button  Cx exit
 *
 * The HomeKit stack runs in tasks of its own (HTTP server, HAP loop, mDNS)
 * while main() draws and reads the keys; leaving the program stops them
 * (hap_stop() in an atexit handler, however the program ends).
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_random.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hap.h"
#include "hap_apple_chars.h"
#include "hap_apple_servs.h"
#include "homekit.h"
#include "keyboard.h"
#include "logdev.h"
#include "net.h"
#include "nvs.h"
#include "qrcodegen.h"

MACJR_PARAMS("\tRun the accessory\n"
             "-r\tForget the pairings");

static const char *TAG = "homekit";

#define KEY_TOGGLE KEY_MK_ENTER    /* В↑ */
#define KEY_DIM    KEY_MK_P_TO_X   /* П→x */
#define KEY_BRIGHT KEY_MK_X_TO_P   /* x→П */
#define KEY_BUTTON KEY_MK_SP       /* С/П */
#define KEY_BACK   KEY_ESC         /* Cx */

#define SETUP_NS   "macjr_hk" /* NVS namespace of the setup code and ID */
#define POLL_MS    100        /* how often the screen follows the state */
#define BRIGHT_STEP 10

/* the layout: the QR code on the left, when the tty is big enough */
#define ROW_TOP    2
#define ROW_HINT   macjr_tty_rows(s_tty)

static macjr_tty_t *s_tty;
static char s_name[32];        /* "MacJr A1B2C3" */
static char s_code[12];        /* "482-91-037" */
static char s_setup_id[5];     /* "7K2Q" */
static char *s_payload;        /* "X-HM://...": the QR code's text */
static hap_char_t *s_on, *s_bright, *s_button;

/* What the screen shows; written by the HomeKit tasks, read by main(). */
static volatile bool s_lamp;
static volatile int s_level = 50;
static volatile int s_conns;      /* controllers connected */
static volatile bool s_dirty = true;
static volatile bool s_restart;   /* the SDK asked for a restart (after a reset) */
static char s_status[40] = "Starting";

static void status(const char *s) {
  snprintf(s_status, sizeof(s_status), "%s", s);
  s_dirty = true;
}

/* The SDK's printf() (-Dprintf=hk_printf, apps/Makefile): its error
 * messages (CONFIG_MFI_DEBUG_LEVEL_INIT, hap_port.h), "\e[1;31mtext\e[0m\n",
 * become system log records (LOGVIEWER, LOG/ on the card) instead of
 * text over the screen. */
int hk_printf(const char *fmt, ...) {
  char buf[LOG_BODY_MAX];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  int level = LOG_INFO;
  if (strstr(buf, "[1;31m")) {
    level = LOG_ERROR;
  } else if (strstr(buf, "[1;33m")) {
    level = LOG_WARN;
  }
  char out[LOG_BODY_MAX];
  size_t o = 0;
  for (const char *c = buf; *c && o + 1 < sizeof(out); c++) {
    if (*c == 0x1b) { /* ESC [ ... letter */
      while (c[1] && !((c[1] >= 'a' && c[1] <= 'z') || (c[1] >= 'A' && c[1] <= 'Z'))) {
        c++;
      }
      if (c[1]) {
        c++;
      }
    } else if (*c != '\n' && *c != '\r') {
      out[o++] = *c;
    }
  }
  out[o] = '\0';
  if (o) {
    log_write(level, "hap", "%s", out);
  }
  return n;
}

/* ---- the board ---------------------------------------------------------- */

void homekit_host_name(char *out, size_t max) {
  uint8_t mac[6];
  net_wifi_mac(mac);
  snprintf(out, max, "macjr-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

/* The SDK and IDF's HTTP server post their events to the default event
 * loop; this program has none (HAP's come through hap_event() below). */
esp_err_t esp_event_post(esp_event_base_t base, int32_t id, const void *data, size_t size, TickType_t wait) {
  return ESP_OK;
}

/* The SDK restarts the board after a reset (of the pairings, -r): here the
 * program ends instead. Its HAP task stays parked until then. */
void esp_restart(void) {
  s_restart = true;
  for (;;) {
    vTaskDelay(portMAX_DELAY);
  }
}

/* The setup code ("482-91-037") and setup ID ("7K2Q"), made once and kept
 * in NVS. Codes the HAP spec forbids (all digits the same, 12345678,
 * 87654321) are never made. */
static bool code_ok(const char *d) {
  bool same = true;
  for (int i = 1; i < 8; i++) {
    same &= d[i] == d[0];
  }
  return !same && strcmp(d, "12345678") != 0 && strcmp(d, "87654321") != 0;
}

static void load_setup(void) {
  nvs_handle_t h;
  size_t len;
  bool have = false;
  if (nvs_open_from_partition("nvs", SETUP_NS, NVS_READWRITE, &h) == ESP_OK) {
    len = sizeof(s_code);
    have = nvs_get_blob(h, "code", s_code, &len) == ESP_OK && len == sizeof(s_code);
    len = sizeof(s_setup_id);
    have = have && nvs_get_blob(h, "id", s_setup_id, &len) == ESP_OK && len == sizeof(s_setup_id);
    if (!have) {
      char d[9];
      do {
        for (int i = 0; i < 8; i++) {
          d[i] = (char)('0' + esp_random() % 10);
        }
        d[8] = '\0';
      } while (!code_ok(d));
      snprintf(s_code, sizeof(s_code), "%.3s-%.2s-%.3s", d, d + 3, d + 5);
      static const char alnum[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
      for (int i = 0; i < 4; i++) {
        s_setup_id[i] = alnum[esp_random() % 36];
      }
      s_setup_id[4] = '\0';
      nvs_set_blob(h, "code", s_code, sizeof(s_code));
      nvs_set_blob(h, "id", s_setup_id, sizeof(s_setup_id));
      nvs_commit(h);
    }
    nvs_close(h);
  }
  if (!have && !s_code[0]) { /* no NVS: a code for this run only */
    snprintf(s_code, sizeof(s_code), "%03u-%02u-%03u", (unsigned)(esp_random() % 1000), (unsigned)(esp_random() % 100),
             (unsigned)(esp_random() % 1000));
    snprintf(s_setup_id, sizeof(s_setup_id), "MJR1");
  }
}

/* ---- the accessory ------------------------------------------------------ */

static int identify(hap_acc_t *ha) {
  ESP_LOGI(TAG, "identify");
  status("Identify!");
  return HAP_SUCCESS;
}

/* The Home app sets the lamp. */
static int lamp_write(hap_write_data_t write_data[], int count, void *serv_priv, void *write_priv) {
  int ret = HAP_SUCCESS;
  for (int i = 0; i < count; i++) {
    hap_write_data_t *w = &write_data[i];
    const char *uuid = hap_char_get_type_uuid(w->hc);
    if (strcmp(uuid, HAP_CHAR_UUID_ON) == 0) {
      s_lamp = w->val.b;
      *w->status = HAP_STATUS_SUCCESS;
    } else if (strcmp(uuid, HAP_CHAR_UUID_BRIGHTNESS) == 0) {
      s_level = w->val.i;
      *w->status = HAP_STATUS_SUCCESS;
    } else {
      *w->status = HAP_STATUS_RES_ABSENT;
      ret = HAP_FAIL;
      continue;
    }
    hap_char_update_val(w->hc, &w->val);
  }
  s_dirty = true;
  return ret;
}

static void hap_event(hap_event_t event, void *data) {
  switch (event) {
  case HAP_EVENT_PAIRING_STARTED:
    status("Pairing...");
    break;
  case HAP_EVENT_PAIRING_ABORTED:
    status("Pairing failed");
    break;
  case HAP_EVENT_CTRL_PAIRED:
    status("Paired");
    break;
  case HAP_EVENT_CTRL_UNPAIRED:
    status(hap_get_paired_controller_count() ? "Paired" : "Not paired");
    break;
  case HAP_EVENT_CTRL_CONNECTED:
    s_conns++;
    s_dirty = true;
    break;
  case HAP_EVENT_CTRL_DISCONNECTED:
    if (s_conns > 0) {
      s_conns--;
    }
    s_dirty = true;
    break;
  default:
    break;
  }
}

static int make_accessory(void) {
  hap_cfg_t cfg;
  hap_get_config(&cfg);
  cfg.unique_param = UNIQUE_NONE; /* the name has the MAC already */
  hap_set_config(&cfg);
  if (hap_init(HAP_TRANSPORT_WIFI) != HAP_SUCCESS) {
    return -1;
  }
  uint8_t mac[6];
  net_wifi_mac(mac);
  static char serial[16];
  snprintf(s_name, sizeof(s_name), "MacJr %02X%02X%02X", mac[3], mac[4], mac[5]);
  snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  hap_acc_cfg_t acc = {
      .name = s_name,
      .manufacturer = "MacJr",
      .model = "MacJr ESP32-S3",
      .serial_num = serial,
      .fw_rev = "0.1.0",
      .hw_rev = "1.0",
      .pv = "1.1.0",
      .identify_routine = identify,
      .cid = HAP_CID_LIGHTING,
  };
  hap_acc_t *a = hap_acc_create(&acc);
  if (!a) {
    return -1;
  }
  hap_acc_add_wifi_transport_service(a, 0);

  hap_serv_t *lamp = hap_serv_lightbulb_create(false);
  hap_serv_add_char(lamp, hap_char_name_create("Lamp"));
  hap_serv_add_char(lamp, hap_char_brightness_create(s_level));
  hap_serv_set_write_cb(lamp, lamp_write);
  hap_serv_mark_primary(lamp);
  hap_acc_add_serv(a, lamp);
  s_on = hap_serv_get_char_by_uuid(lamp, HAP_CHAR_UUID_ON);
  s_bright = hap_serv_get_char_by_uuid(lamp, HAP_CHAR_UUID_BRIGHTNESS);

  hap_serv_t *button = hap_serv_stateless_programmable_switch_create(0);
  hap_serv_add_char(button, hap_char_name_create("Button"));
  hap_acc_add_serv(a, button);
  s_button = hap_serv_get_char_by_uuid(button, HAP_CHAR_UUID_PROGRAMMABLE_SWITCH_EVENT);

  hap_add_accessory(a);
  hap_register_event_handler(hap_event);
  load_setup();
  hap_set_setup_code(s_code);
  hap_set_setup_id(s_setup_id);
  s_payload = esp_hap_get_setup_payload(s_code, s_setup_id, false, acc.cid);
  return 0;
}

/* At the program's end, however it ends: the HTTP server, mDNS and the HAP
 * loop stop (the kernel would delete what is left, wherever it stands).
 * The HAP loop ends a moment after it is told to. */
static void stop_hap(void) {
  hap_stop();
  vTaskDelay(pdMS_TO_TICKS(300));
  homekit_flash_stop();
}

/* The keys change the lamp: tell the Home app too. */
static void lamp_set(bool on, int level) {
  s_lamp = on;
  s_level = level;
  hap_val_t v = {.b = on};
  hap_char_update_val(s_on, &v);
  hap_val_t l = {.i = level};
  hap_char_update_val(s_bright, &l);
  s_dirty = true;
}

/* ---- the screen ----------------------------------------------------------- */

static void at(int row, int col, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void at(int row, int col, const char *fmt, ...) {
  char buf[160];
  int n = snprintf(buf, sizeof(buf), "\x1b[%d;%dH", row, col);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  macjr_tty_write(s_tty, buf, strlen(buf));
}

/* The setup QR code at (row, col), within cols x rows cells: two modules a
 * cell, the upper and lower halves of a glyph (CP866 ▀ ▄ █ and a space),
 * dark on bright white, so a module is a square (glyphs are twice as tall
 * as wide). The quiet zone around it is 2 modules where that fits, 1
 * where only that does (the Home app reads it so too). Its width in
 * cells, 0 when it doesn't fit. */
static int draw_qr(int row, int col, int cols, int rows) {
  static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(3)];
  static uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(3)];
  if (!s_payload || !qrcodegen_encodeText(s_payload, tmp, qr, qrcodegen_Ecc_LOW, 1, 3, qrcodegen_Mask_AUTO, true)) {
    return 0;
  }
  int size = qrcodegen_getSize(qr), quiet = 2, w, h;
  for (;; quiet--) {
    w = size + 2 * quiet;
    h = (w + 1) / 2;
    if (w <= cols && h <= rows) {
      break;
    }
    if (quiet == 1) {
      return 0;
    }
  }
  for (int r = 0; r < h; r++) {
    char line[64 * 2 + 32];
    int n = snprintf(line, sizeof(line), "\x1b[%d;%dH\x1b[30;107m", row + r, col);
    for (int c = 0; c < w; c++) {
      int x = c - quiet, y0 = 2 * r - quiet, y1 = y0 + 1;
      /* qrcodegen_getModule() is light outside the code: the quiet zone */
      bool top = qrcodegen_getModule(qr, x, y0), bot = qrcodegen_getModule(qr, x, y1);
      line[n++] = top && bot ? '\xdb' : top ? '\xdf' : bot ? '\xdc' : ' ';
    }
    n += snprintf(line + n, sizeof(line) - n, "\x1b[0m");
    macjr_tty_write(s_tty, line, n);
  }
  return w;
}

#define TEXT_MIN 16 /* columns the text beside the QR code needs */

static void draw(void) {
  int cols = macjr_tty_cols(s_tty), rows = macjr_tty_rows(s_tty);
  macjr_tty_write(s_tty, "\x1b[0m\x1b[2J", 8);
  macjr_tty_header(s_tty, "HomeKit");
  bool paired = hap_get_paired_controller_count() > 0;
  /* not paired: the code on the left, from the header to the hint line */
  int qr_w = paired ? 0 : draw_qr(ROW_TOP, 1, cols - 1 - TEXT_MIN, ROW_HINT - ROW_TOP);
  int col = qr_w ? qr_w + 2 : 2, row = ROW_TOP, width = cols - col + 1;
  at(row++, col, "\x1b[1m%.*s\x1b[0m", width, s_name);
  row++;
  if (!paired) {
    at(row++, col, "\x1b[90mSetup code\x1b[0m");
    at(row++, col, "\x1b[1;33m%s\x1b[0m", s_code);
    at(row++, col, "\x1b[90mID\x1b[0m %s", s_setup_id);
    row++;
  }
  at(row++, col, "%.*s", width, s_status);
  if (s_conns) {
    at(row++, col, "\x1b[90m%d connected\x1b[0m", s_conns);
  }
  row++;
  if (row < ROW_HINT) {
    at(row++, col, "Lamp %s\x1b[0m %d%%", s_lamp ? "\x1b[1;33mon " : "\x1b[90moff", s_level);
  }
  if (!qr_w && !paired && row + 2 < rows) {
    row++;
    at(row++, col, "\x1b[90mHome app: Add Accessory,\x1b[0m");
    at(row++, col, "\x1b[90mMore options, %s\x1b[0m", s_name);
  }
  /* В↑ lamp  П→x x→П dim  С/П button  Cx exit, in CP866 */
  at(ROW_HINT, 1, "\x1b[90m \x82^ lamp  \x8Fx x\x8F dim  \x91/\x8F btn  Cx exit\x1b[0m");
  macjr_display_flush(s_tty);
}

/* ---- main ------------------------------------------------------------------- */

static int message(const char *text) {
  macjr_tty_write(s_tty, "\x1b[0m\x1b[2J", 8);
  macjr_tty_header(s_tty, "HomeKit");
  at(ROW_TOP + 1, 2, "%s", text);
  at(ROW_HINT, 1, "\x1b[90m any key\x1b[0m");
  macjr_display_flush(s_tty);
  sys_getkey();
  return 1;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  s_tty = tty;
  bool forget = argc > 1 && strcmp(argv[1], "-r") == 0;
  if (!net_wifi_status(NULL, NULL)) {
    return message("No Wi-Fi: F+\x81\x8f or WIFI");
  }
  if (make_accessory() != 0) {
    return message("HomeKit didn't start");
  }
  atexit(stop_hap);
  if (hap_start() != HAP_SUCCESS) {
    return message("HomeKit didn't start");
  }
  if (forget) {
    status("Forgetting pairings");
    draw();
    hap_reset_pairings();
    for (int i = 0; !s_restart && i < 100; i++) {
      sys_delay(POLL_MS);
    }
    return message(s_restart ? "Pairings forgotten" : "Not done, try again");
  }
  status(hap_get_paired_controller_count() ? "Paired" : "Not paired");

  for (;;) {
    if (s_dirty) {
      s_dirty = false;
      draw();
    }
    if (s_restart) {
      return message("HomeKit was reset");
    }
    /* a key, or POLL_MS of none (the screen follows the Home app) */
    fd_set r;
    FD_ZERO(&r);
    FD_SET(0, &r);
    struct timeval tv = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
    if (select(1, &r, NULL, NULL, &tv) <= 0) {
      continue;
    }
    uint8_t key;
    if (read(0, &key, 1) != 1) {
      continue;
    }
    switch (key) {
    case KEY_BACK:
      return 0;
    case KEY_TOGGLE:
      lamp_set(!s_lamp, s_level);
      break;
    case KEY_DIM:
      lamp_set(s_lamp, s_level > BRIGHT_STEP ? s_level - BRIGHT_STEP : 1);
      break;
    case KEY_BRIGHT:
      lamp_set(s_lamp, s_level + BRIGHT_STEP < 100 ? s_level + BRIGHT_STEP : 100);
      break;
    case KEY_BUTTON: {
      hap_val_t v = {.u = 0}; /* single press */
      hap_char_update_val(s_button, &v);
      status("Button pressed");
      break;
    }
    default:
      break;
    }
  }
}
