# The board's F + key chords: MONITOR_KEY shows the system monitor program
# (apps/monitor, started through monitor_set_page()) over the current tty,
# SCREENSHOT_KEY saves the screen as a PNG on the SD card, USB_HOST_KEY
# turns the USB host on / off (its state in a corner badge), WIFI_KEY
# Wi-Fi, FIRMWARE_KEY picks the firmware to boot.
idf_component_register(
  SRCS "monitor.c" "screenshot.c"
  INCLUDE_DIRS "."
  REQUIRES display keyboard sdcard png usbdev esp_driver_tsens heap
)
