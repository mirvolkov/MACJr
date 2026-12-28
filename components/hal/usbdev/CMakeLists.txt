# USB device HAL: owns TinyUSB on the USB OTG port. One firmware carries
# both the UAC microphone (via espressif/usb_device_uac built with
# CONFIG_USB_DEVICE_UAC_AS_PART) and a mass-storage (MSC) SD card drive;
# usbdev_start() picks which one the host sees. usb_host_start() turns the
# port into a USB host instead (a keyboard and a mouse work; a flash drive
# or a camera is recognised). Component name is "usbdev".
idf_component_register(
  SRCS "usb_host.c" "usbdev.c" "usb_descriptors.c" "usb_msc.c" "usb_kbd.c" "usb_mouse.c"
  INCLUDE_DIRS "."
  REQUIRES sdmmc
  PRIV_REQUIRES espressif__tinyusb espressif__usb_device_uac esp_hw_support keyboard
)

# Our tusb_config.h (AUDIO + MSC) replaces the one usb_device_uac would
# inject without AS_PART; its tusb_uac/ headers supply the audio settings.
idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
idf_component_get_property(uac_dir espressif__usb_device_uac COMPONENT_DIR)
target_include_directories(${tusb_lib} PUBLIC "${COMPONENT_DIR}/tusb" "${uac_dir}/tusb_uac")

# TinyUSB calls these callbacks but is linked after us, so make the linker
# keep the objects that define them.
target_link_libraries(${COMPONENT_LIB} INTERFACE
  "-u tud_descriptor_device_cb"
  "-u tud_descriptor_configuration_cb"
  "-u tud_descriptor_string_cb"
  "-u tud_msc_read10_cb")

# TinyUSB's host side (usbh, the DWC2 host driver, HID host) is in the
# package but not in its build: compile it into the TinyUSB library, with
# its flags. For the USB host (usb_host.c, usb_kbd.c, usb_mouse.c).
idf_component_get_property(tusb_dir espressif__tinyusb COMPONENT_DIR)
# hcd_dwc2.c goes in as a copy with one fix, in later TinyUSB versions too:
# the frame length of a low-speed port was counted for a 48 MHz clock, but it
# runs at 6 MHz. Frames took 8 ms instead of 1, and a mouse, hearing nothing
# for 3 ms, went to sleep after its first report.
set(hcd_src "${tusb_dir}/src/portable/synopsys/dwc2/hcd_dwc2.c")
set(hcd_fixed "${CMAKE_CURRENT_BINARY_DIR}/hcd_dwc2_fixed.c")
set(hcd_old "phy_clock = 48; // dedicated FS is 48Mhz")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hcd_src}")
file(READ "${hcd_src}" hcd_text)
string(FIND "${hcd_text}" "${hcd_old}" hcd_at)
if(hcd_at EQUAL -1)
  message(FATAL_ERROR "usbdev: hcd_dwc2.c has changed; is its low-speed frame length (port0_enable) right now?")
endif()
string(REPLACE "${hcd_old}" "phy_clock = (speed == TUSB_SPEED_LOW) ? 6 : 48;" hcd_text "${hcd_text}")
file(WRITE "${hcd_fixed}.new" "${hcd_text}")
configure_file("${hcd_fixed}.new" "${hcd_fixed}" COPYONLY)
set_source_files_properties("${hcd_fixed}" TARGET_DIRECTORY ${tusb_lib} PROPERTIES
  INCLUDE_DIRECTORIES "${tusb_dir}/src/portable/synopsys/dwc2")
target_sources(${tusb_lib} PRIVATE
  "${tusb_dir}/src/host/usbh.c"
  "${tusb_dir}/src/host/hub.c"
  "${hcd_fixed}"
  "${tusb_dir}/src/class/hid/hid_host.c")
