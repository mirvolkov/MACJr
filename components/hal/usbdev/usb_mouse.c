/*
 * USB mouse: the TinyUSB HID class on the USB host (usb_host.c). A mouse
 * plugged in is asked for the boot protocol, whose report starts the same
 * for every mouse: buttons, then the move as two signed bytes. Each report
 * goes to the pointer's queue (mouse.h mouse_post()), for the program that
 * draws a pointer. The boot protocol has no wheel.
 */
#include "usbdev_priv.h"

#include <stdlib.h>

#include "mouse.h"
#include "tusb.h"

/* Pixels to a mouse count, in 1/16: half a pixel when the mouse moves slowly,
 * for aiming, up to a whole one when it moves fast. The same for both axes,
 * so that the pointer keeps the hand's direction. */
#define GAIN_SLOW 8
#define GAIN_FAST 16
#define FAST      16 /* counts in a report (about 10 ms) that get GAIN_FAST */

static int s_x, s_y;      /* moves not yet a whole pixel, in 1/16 */
static uint8_t s_buttons; /* held down, as last posted */

void usb_mouse_reset(void) {
  s_x = s_y = 0;
  if (s_buttons) { /* unplugged with a button down: let go of it */
    s_buttons = 0;
    mouse_event_t ev = {0};
    mouse_post(&ev);
  }
}

void usb_mouse_report(const uint8_t *report, uint16_t len) {
  if (len < 3) {
    return;
  }
  uint8_t buttons = report[0] & (MOUSE_LEFT | MOUSE_RIGHT | MOUSE_MIDDLE); /* the same bits */
  int dx = (int8_t)report[1], dy = (int8_t)report[2];
  int speed = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
  int gain = speed >= FAST ? GAIN_FAST : GAIN_SLOW + (GAIN_FAST - GAIN_SLOW) * speed / FAST;
  s_x += dx * gain;
  s_y += dy * gain;
  int x = s_x / 16, y = s_y / 16;
  if (!x && !y && buttons == s_buttons) {
    return;
  }
  s_x -= x * 16;
  s_y -= y * 16;
  mouse_event_t ev = {.x = (int16_t)x, .y = (int16_t)y, .buttons = buttons};
  if (mouse_post(&ev)) {
    s_buttons = buttons; /* else the queue is full: the next report tells */
  }
}
