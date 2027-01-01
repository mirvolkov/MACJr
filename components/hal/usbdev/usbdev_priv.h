#pragma once

#include "usbdev.h"
#include "tusb.h"

/* Mode chosen by usbdev_start(); usb_descriptors.c reports the matching
 * device / configuration descriptors. */
extern usbdev_mode_t g_usbdev_mode;

/* The OTG port in TinyUSB `role` (device or host), with its task.
 * ESP_ERR_INVALID_STATE if it is up already, in either role. */
esp_err_t usb_port_up(tusb_role_t role);

/* Stop the task and TinyUSB, give the port back to USB-Serial-JTAG. */
void usb_port_down(void);

bool usb_port_role_is(tusb_role_t role);

/* A keyboard's boot-protocol report (usb_kbd.c), and forget the last one:
 * no key is down. */
void usb_kbd_report(const uint8_t *report, uint16_t len);
void usb_kbd_reset(void);

/* The same for a mouse (usb_mouse.c): no button is down. */
void usb_mouse_report(const uint8_t *report, uint16_t len);
void usb_mouse_reset(void);

/* Have `func(param)` run in the TinyUSB task: everything that asks for a
 * transfer must (see HOST_CORE in usbdev.c). False if the host isn't up. */
bool usb_host_defer(void (*func)(void *), void *param);

/* The TinyUSB task, every TUSB_POLL_MS or so while it is the host's:
 * notices a device that went without TinyUSB seeing it. */
void usb_host_poll(void);

/* The host is about to stop: let go of the device, and wait until nothing
 * is under way (usb_flash.c, usb_cam.c). */
void usb_flash_detach(void);
void usb_cam_detach(void);

/* A device's configuration descriptor, during enumeration; then the device
 * is ready, or gone (the TinyUSB task). */
void usb_cam_config(const uint8_t *cfg, uint16_t len);
void usb_cam_mounted(uint8_t dev_addr);
void usb_cam_gone(void);
