#ifndef MACJR_MONITOR_H
#define MACJR_MONITOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "keyboard.h"
#include "tty/tty.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Key that opens / closes the monitor: MK-52 F and K pressed together
 * (a chord, see keyboard.h). */
#define MONITOR_KEY KEY_MK_F_K

/* Key that saves a screenshot: MK-52 F and ↑↓ pressed together. Works at
 * any time, on any screen, the monitor's too. */
#define SCREENSHOT_KEY KEY_MK_F_UPDOWN

/* Key that turns the USB host on or off: MK-52 F and А↑ together. On,
 * the USB OTG port is a host (usb_host_start, usbdev.h): a USB keyboard
 * plugged into it types into /dev/kbrd alongside the MK-52 keys, a
 * USB mouse moves the pointer (mouse.h). A badge
 * in the bottom-right corner shows the state: [usb/] in red with nothing
 * plugged in, [usb/kbrd] [usb/mouse] [usb/flash] [usb/cam] in green. */
#define USB_HOST_KEY KEY_MK_F_A_UP

/* Key that turns Wi-Fi on or off: MK-52 F and БП together. A notice window
 * shows the new state. The handler is supplied by the firmware via
 * monitor_set_wifi_cb (the radio/db policy lives there, not here). */
#define WIFI_KEY KEY_MK_F_BP

/* Key that picks the firmware to boot: MK-52 F and /-/ together. A window
 * lists the firmwares (MacJr, SDR) with the running one marked; П→x / x→П
 * or the digits choose, В↑ restarts into the chosen one, Cx closes it.
 * The choice sticks over resets until another is made. The firmwares and
 * the switch come from the firmware (monitor_set_firmware_cb). */
#define FIRMWARE_KEY KEY_MK_F_NEG

/* Start the monitor task. `tty` is the programs' tty, `own` a second one
 * on the same display that only this task draws on. From then on
 * MONITOR_KEY, pressed at any time, shows the monitor program
 * (monitor_set_page()) over `tty`; pressing it again, or Cx, brings `tty`
 * back (macjr_tty_set_front). Programs keep writing to `tty` meanwhile.
 * The notice windows (screenshot, USB keyboard, Wi-Fi) show on `own`,
 * over a copy of the screen, and so does the list of F + key chords while
 * F is held alone (0.15 s on, until F is let go or a key comes in). Call
 * after keyboard_init() and once both ttys exist. */
esp_err_t monitor_start(macjr_tty_t *tty, macjr_tty_t *own);

/* How MONITOR_KEY runs the monitor program (apps/monitor), as the firmware
 * gives it (exec depends on this component, so it can't be called from
 * here). All called from the monitor task: open() starts it on a tty of
 * its own on the panel's display, put in `*tty`; running() is false once
 * it has ended; key() types a key for it; close() ends it if it still
 * runs and frees the tty (no longer in front by then). Without one
 * MONITOR_KEY does nothing. */
typedef struct {
  esp_err_t (*open)(macjr_tty_t **tty);
  bool (*running)(void);
  void (*key)(uint8_t key);
  void (*close)(void);
} monitor_page_t;
void monitor_set_page(const monitor_page_t *page);

/* The chip's temperature; false if the sensor is unavailable. The driver
 * allows one user, so it is the firmware's and the monitor programs (there
 * may be several) ask here. */
bool monitor_temperature(float *celsius);

/* A screenshot in two steps, so that something can be shown on screen
 * between them without ending up in the picture. screenshot_grab() copies
 * what the panel shows (fast: from the screen's copy in PSRAM) and returns
 * the RGB888 image, or NULL with the reason in `msg`. screenshot_write()
 * saves it on the SD card as SHOTS/SHOT-YYYYMMDD-HHMMSS.PNG (SHOTnnnn.PNG
 * while the clock isn't set; slow: PNG encoding and the card) and frees
 * it; true with the file ("SHOTS/SHOT-20261230-111451.PNG") in
 * `msg`, false with the reason. SCREENSHOT_KEY does both, showing a
 * "Taking screenshot" window meanwhile and then the outcome for a second. */
uint8_t *screenshot_grab(macjr_tty_t *tty, char *msg, size_t len);
bool screenshot_write(macjr_tty_t *tty, uint8_t *rgb, char *msg, size_t len);

/* Switch MONITOR_KEY handling off (for an app that needs that key itself)
 * or back on. On by default. */
void monitor_set_enabled(bool on);

/* True while the monitor (or one of its notices) is on screen. The keys
 * are the monitor's then: programs reading /dev/kbrd themselves ignore
 * them. Drawing needs no care, it goes to the program's tty in the
 * background. A program that draws on the display HAL itself (the image
 * viewer) repaints when this goes back to false. */
bool monitor_is_open(void);

/* Toggle Wi-Fi: called (from the monitor task) when WIFI_KEY is pressed.
 * Returns the new state (true = Wi-Fi now on). The monitor shows a notice
 * with the result. Without a callback set, WIFI_KEY does nothing. */
typedef bool (*monitor_wifi_cb_t)(void);
void monitor_set_wifi_cb(monitor_wifi_cb_t cb);

/* The firmwares FIRMWARE_KEY offers, as the firmware lists them (its
 * flash slots): the list callback fills at most `max` and returns how
 * many; `present` false for an empty slot (shown, not choosable). The boot
 * callback makes number `i` the one that boots and restarts into it; it
 * returns only on failure, with the reason. Without callbacks the key
 * does nothing. */
typedef struct {
  char name[8];
  char version[24];
  bool present, running;
} monitor_fw_t;
typedef int (*monitor_fw_list_cb_t)(monitor_fw_t *out, int max);
typedef esp_err_t (*monitor_fw_boot_cb_t)(int i);
void monitor_set_firmware_cb(monitor_fw_list_cb_t list, monitor_fw_boot_cb_t boot);

#ifdef __cplusplus
}
#endif

#endif
