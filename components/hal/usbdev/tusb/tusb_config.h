/*
 * TinyUSB configuration for MACJr: the UAC audio class (settings from
 * usb_device_uac's tusb_config_uac.h, driven by the CONFIG_UAC_* options)
 * plus the mass-storage class. Both are compiled in; usb_descriptors.c
 * shows the host only the one chosen at runtime. Also the host side with
 * HID, for a USB keyboard or mouse, and mass storage, for a flash drive; a
 * camera has a driver of its own (usb_cam.c).
 */
#ifndef _TUSB_CONFIG_H_
#define _TUSB_CONFIG_H_

#include "sdkconfig.h"
#include "uac_config.h"
#include "uac_descriptors.h"
#include "tusb_config_uac.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CFG_TUSB_MCU
#error CFG_TUSB_MCU must be defined
#endif

#define CFG_TUSB_RHPORT0_MODE (OPT_MODE_DEVICE | OPT_MODE_FULL_SPEED)
#define CONFIG_USB_HS 0

#define CFG_TUSB_OS OPT_OS_FREERTOS
#define CFG_TUSB_OS_INC_PATH freertos/
#define CFG_TUSB_DEBUG 0
#define CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_ALIGN __attribute__((aligned(4)))

#define CFG_TUD_ENABLED 1
#define CFG_TUD_ENDPOINT0_SIZE 64

/* Host side (usb_host.c): one device, no hub, the HID class (a keyboard,
 * usb_kbd.c, or a mouse, usb_mouse.c) and mass storage (usb_flash.c). The role is picked at run
 * time (tusb_rhport_init in usbdev.c). The enumeration buffer holds a device's whole
 * configuration descriptor, which is what tells a flash drive or a camera:
 * a webcam's runs to two or three kilobytes (one bigger than this isn't
 * enumerated). DMA reads into it: internal memory. */
#define CFG_TUH_ENABLED 1
#define CFG_TUH_MAX_SPEED OPT_MODE_FULL_SPEED
/* The host moves its data by DMA. Without it (TinyUSB 0.19) an interrupt IN
 * channel is disabled again after the core has halted it, which can lose the
 * next report, and a data toggle error stops the endpoint for good. */
#define CFG_TUH_DWC2_DMA_ENABLE 1
#define CFG_TUH_DEVICE_MAX 1
#define CFG_TUH_ENUMERATION_BUFSIZE 4096
#define CFG_TUH_MSC 1
#define CFG_TUH_HID 4 /* interfaces: a keyboard may have several */
#define CFG_TUH_HID_EPIN_BUFSIZE 64
#define CFG_TUH_HID_EPOUT_BUFSIZE 64

/* Both roles on: the ESP32 DWC2 glue (dwc2_esp32.h) calls the device and
 * the host interrupt handlers, but dcd_dwc2.c sees only dcd.h and
 * hcd_dwc2.c only hcd.h. Declare both here (same prototypes). */
#include <stdbool.h>
#include <stdint.h>
void dcd_int_handler(uint8_t rhport);
void hcd_int_handler(uint8_t rhport, bool in_isr);

/* Mass storage: a multiple of the 512-byte SD sector, so every read10 /
 * write10 callback covers whole sectors. */
#define CFG_TUD_MSC 1
#define CFG_TUD_MSC_EP_BUFSIZE 4096

#ifdef __cplusplus
}
#endif

#endif
