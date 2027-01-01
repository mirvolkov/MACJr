#ifndef MACJR_USBDEV_H
#define MACJR_USBDEV_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdmmc_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What the host sees on the USB OTG port. Fixed at usbdev_start(). */
typedef enum {
  USBDEV_MODE_UAC, /* 2-channel UAC 2.0 microphone (see mic_uac_start) */
  USBDEV_MODE_MSC, /* the SD card as a USB drive */
} usbdev_mode_t;

/* Interface number of the UAC microphone stream, for
 * uac_device_config_t.mic_itf_num. */
#define USBDEV_ITF_MIC 1

/* Bring up the USB PHY and TinyUSB in `mode`. Takes the native USB port
 * from USB-Serial-JTAG (flash and monitor through the other USB-C port
 * then). For USBDEV_MODE_MSC call usbdev_msc_set_card() first.
 * ESP_ERR_INVALID_STATE if USB is already up. */
esp_err_t usbdev_start(usbdev_mode_t mode);

/* Back to the default (device modes only): detach from the host, stop TinyUSB and give the
 * native USB port to USB-Serial-JTAG again, as after reset. Any mode can
 * start afterwards. A USB drive lets go of its card first, once a transfer
 * under way has ended; the host sees the drive pulled out, so what it
 * hadn't written yet is lost. Does nothing if USB isn't up. */
void usbdev_stop(void);

/* USB host: the OTG port as a host for one device (no hub). What is
 * plugged in is told by its descriptors; a USB keyboard types into
 * /dev/kbrd (keyboard_inject(); the mapping is in usb_kbd.c), a USB mouse
 * moves the pointer (mouse.h), a flash drive is mounted (usb_flash_*
 * below), a camera gives pictures (usb_cam_* below). The device needs 5 V on VBUS,
 * which the port doesn't supply by itself. */
typedef enum {
  USB_HOST_OFF,   /* host mode is down */
  USB_HOST_EMPTY, /* up, nothing plugged in (or not recognised yet) */
  USB_HOST_KBRD,  /* a keyboard */
  USB_HOST_MOUSE, /* a mouse */
  USB_HOST_FLASH, /* a mass-storage device: a flash drive, a card reader */
  USB_HOST_CAM,   /* a video device: a webcam */
  USB_HOST_OTHER, /* something else */
} usb_host_dev_t;

/* ESP_ERR_INVALID_STATE while the port is in use (a USB drive or
 * microphone). usbdev_stop() leaves the host alone. */
esp_err_t usb_host_start(void);

/* Back to USB-Serial-JTAG, as usbdev_stop() is for the device modes. */
void usb_host_stop(void);

bool usb_host_active(void);          /* host mode is up */
usb_host_dev_t usb_host_device(void); /* and what is plugged in */

/* `cb` hears of every change of usb_host_device(), from the task that made
 * it (the TinyUSB task for plugging in and out). One listener; NULL none. */
typedef void (*usb_host_cb_t)(usb_host_dev_t dev);
void usb_host_set_cb(usb_host_cb_t cb);

/* A USB flash drive in the host port: its FAT file system is mounted at
 * USB_FLASH_MOUNT_POINT while it is plugged in, for reading only so far.
 * FAT16 and FAT32, the first partition with one; not exFAT or NTFS.
 * Pulled out, its open files fail from then on and the directory can't be
 * opened; nothing has to be closed first. */
#define USB_FLASH_MOUNT_POINT "/usbflash"

typedef enum {
  USB_FLASH_NONE,     /* no drive */
  USB_FLASH_MOUNTING, /* plugged in, being read */
  USB_FLASH_MOUNTED,
  USB_FLASH_UNREADABLE, /* no FAT file system on it, or it doesn't answer */
} usb_flash_state_t;

usb_flash_state_t usb_flash_state(void);

/* Is the file at `path` (under USB_FLASH_MOUNT_POINT) marked hidden or
 * system? As sdcard_is_hidden() for the card. */
bool usb_flash_is_hidden(const char *path);

/* A USB camera in the host port (UVC: any webcam), full speed, over an
 * isochronous endpoint. Pictures come whole: one with a lost packet is
 * dropped. */
typedef enum { USB_CAM_MJPEG, USB_CAM_YUY2 } usb_cam_format_t;

typedef struct {
  usb_cam_format_t format;
  uint16_t width, height;
  uint8_t format_index, frame_index; /* the camera's numbers for it */
  uint32_t interval;                 /* between pictures, in 100 ns: the camera's default */
} usb_cam_mode_t;

/* What the plugged in camera offers, up to `max` modes into `out`: how
 * many, 0 without a camera or if it is one we can't stream from. */
int usb_cam_modes(usb_cam_mode_t *out, int max);

/* Start the pictures, ending this program's stream before, if any. ESP_ERR_NOT_FOUND
 * without a camera, ESP_ERR_INVALID_STATE while another program is taking
 * pictures, ESP_ERR_NOT_SUPPORTED when it needs more of the bus than we
 * have, ESP_ERR_NO_MEM, or ESP_FAIL if the camera refuses. Blocks up to some
 * seconds. */
esp_err_t usb_cam_start(const usb_cam_mode_t *mode);

/* The newest picture not taken yet, into `buf`: its bytes (a JPEG file, or
 * width * height * 2 bytes of YUY2); 0 if none came within `timeout_ms`;
 * -1 when the stream is over (the camera unplugged) or `size` is too
 * small. */
int usb_cam_frame(uint8_t *buf, size_t size, uint32_t timeout_ms);

/* The largest picture the started mode gives, in bytes. */
size_t usb_cam_frame_max(void);

/* End this program's stream and free its memory; nothing if it has none. */
void usb_cam_stop(void);

/* The same for the stream `task` started, if it did: for the loader, when
 * a program's task has been deleted. */
void usb_cam_release(void *task);

typedef struct {
  uint32_t frames;  /* whole pictures */
  uint32_t dropped; /* damaged ones */
  uint32_t packets; /* received, empty ones too */
  uint32_t lost;    /* packets that didn't come */
  uint16_t packet_size;
} usb_cam_stats_t;

void usb_cam_stats(usb_cam_stats_t *out); /* since the start of the stream */

/* The card the USB drive exposes, opened raw (sdcard_open_raw). */
void usbdev_msc_set_card(sdmmc_card_t *card);

typedef struct {
  bool mounted;           /* host has configured the device */
  bool ejected;           /* host ejected the drive */
  uint64_t bytes_read;    /* by the host, since start */
  uint64_t bytes_written;
} usbdev_msc_status_t;

void usbdev_msc_status(usbdev_msc_status_t *out);

#ifdef __cplusplus
}
#endif

#endif
