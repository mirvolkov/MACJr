/*
 * USB host: the OTG port as a TinyUSB host, and what is plugged into it.
 * The kind of device comes from its configuration descriptor, read during
 * enumeration (tuh_enum_descriptor_configuration_cb): a video interface is
 * a camera, mass storage a flash drive, a boot-protocol HID keyboard a
 * keyboard. Only the keyboard has a driver so far (usb_kbd.c); the others
 * are recognised, not used. Whoever shows the state (the system monitor's
 * badge) hears of every change through usb_host_set_cb().
 */
#include "usbdev_priv.h"

#include <stddef.h>

#include "esp_log.h"
#include "tusb.h"

static const char *TAG = "usb_host";

static volatile usb_host_dev_t s_dev = USB_HOST_OFF;
static usb_host_dev_t s_pending; /* the kind found in the descriptor, until mounted */
static usb_host_cb_t s_cb;

static void set_dev(usb_host_dev_t dev) {
  if (s_dev == dev) {
    return;
  }
  s_dev = dev;
  usb_host_cb_t cb = s_cb;
  if (cb) {
    cb(dev);
  }
}

esp_err_t usb_host_start(void) {
  usb_kbd_reset();
  esp_err_t ret = usb_port_up(TUSB_ROLE_HOST);
  if (ret == ESP_OK) {
    ESP_LOGI(TAG, "USB host up");
    set_dev(USB_HOST_EMPTY);
  }
  return ret;
}

void usb_host_stop(void) {
  if (usb_port_role_is(TUSB_ROLE_HOST)) {
    usb_port_down();
    usb_kbd_reset();
    set_dev(USB_HOST_OFF);
  }
}

bool usb_host_active(void) {
  return usb_port_role_is(TUSB_ROLE_HOST);
}

usb_host_dev_t usb_host_device(void) {
  return s_dev;
}

void usb_host_set_cb(usb_host_cb_t cb) {
  s_cb = cb;
}

/* ---- TinyUSB host callbacks (the TinyUSB task) ---- */

/* How telling an interface is: a composite device shows as its best. */
static int rank(usb_host_dev_t dev) {
  switch (dev) {
    case USB_HOST_CAM:
      return 3;
    case USB_HOST_FLASH:
      return 2;
    case USB_HOST_KBRD:
      return 1;
    default:
      return 0;
  }
}

bool tuh_enum_descriptor_configuration_cb(uint8_t daddr, uint8_t cfg_index, const tusb_desc_configuration_t *cfg) {
  (void)daddr;
  (void)cfg_index;
  const uint8_t *p = (const uint8_t *)cfg;
  const uint8_t *end = p + tu_le16toh(tu_unaligned_read16(p + offsetof(tusb_desc_configuration_t, wTotalLength)));
  usb_host_dev_t kind = USB_HOST_OTHER;
  while (p + 2 <= end && p[0] >= 2) {
    if (p[1] == TUSB_DESC_INTERFACE && p + sizeof(tusb_desc_interface_t) <= end) {
      const tusb_desc_interface_t *itf = (const tusb_desc_interface_t *)p;
      usb_host_dev_t k = USB_HOST_OTHER;
      if (itf->bInterfaceClass == TUSB_CLASS_VIDEO) {
        k = USB_HOST_CAM;
      } else if (itf->bInterfaceClass == TUSB_CLASS_MSC) {
        k = USB_HOST_FLASH;
      } else if (itf->bInterfaceClass == TUSB_CLASS_HID && itf->bInterfaceProtocol == HID_ITF_PROTOCOL_KEYBOARD) {
        k = USB_HOST_KBRD;
      }
      if (rank(k) > rank(kind)) {
        kind = k;
      }
    }
    p += p[0];
  }
  s_pending = kind;
  return true; /* take this configuration */
}

void tuh_mount_cb(uint8_t daddr) {
  uint16_t vid = 0, pid = 0;
  tuh_vid_pid_get(daddr, &vid, &pid);
  static const char *const names[] = {"off", "nothing", "keyboard", "flash drive", "camera", "unknown device"};
  ESP_LOGI(TAG, "%04x:%04x connected: %s", vid, pid, names[s_pending]);
  set_dev(s_pending);
}

void tuh_umount_cb(uint8_t daddr) {
  (void)daddr;
  ESP_LOGI(TAG, "device disconnected");
  if (usb_port_role_is(TUSB_ROLE_HOST)) {
    set_dev(USB_HOST_EMPTY);
  }
}
