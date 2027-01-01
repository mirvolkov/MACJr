# USB device HAL: owns TinyUSB on the USB OTG port. One firmware carries
# both the UAC microphone (via espressif/usb_device_uac built with
# CONFIG_USB_DEVICE_UAC_AS_PART) and a mass-storage (MSC) SD card drive;
# usbdev_start() picks which one the host sees. usb_host_start() turns the
# port into a USB host instead: a keyboard, a mouse, a flash drive
# (usb_flash.c) or a camera (usb_cam.c). Component name is "usbdev".
idf_component_register(
  SRCS "usb_host.c" "usbdev.c" "usb_descriptors.c" "usb_msc.c" "usb_kbd.c" "usb_mouse.c" "usb_flash.c" "usb_cam.c" "uvc.c"
  INCLUDE_DIRS "."
  REQUIRES sdmmc
  PRIV_REQUIRES espressif__tinyusb espressif__usb_device_uac esp_hw_support keyboard fatfs vfs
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

# TinyUSB's host side (usbh, the DWC2 host driver, HID and MSC hosts) is in the
# package but not in its build: compile it into the TinyUSB library, with
# its flags. For the USB host (usb_host.c, usb_kbd.c, usb_mouse.c).
idf_component_get_property(tusb_dir espressif__tinyusb COMPONENT_DIR)
# hcd_dwc2.c goes in as a copy with our changes. Each replaces a piece of
# its text, and the build stops if TinyUSB ever changes that piece.
set(hcd_src "${tusb_dir}/src/portable/synopsys/dwc2/hcd_dwc2.c")
set(hcd_fixed "${CMAKE_CURRENT_BINARY_DIR}/hcd_dwc2_fixed.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hcd_src}")
file(READ "${hcd_src}" hcd_text)
macro(hcd_change old new)
  string(FIND "${hcd_text}" "${old}" hcd_at)
  if(hcd_at EQUAL -1)
    message(FATAL_ERROR "usbdev: hcd_dwc2.c has changed, look at our change to: ${old}")
  endif()
  string(REPLACE "${old}" "${new}" hcd_text "${hcd_text}")
endmacro()
# The frame length of a low-speed port was counted for a 48 MHz clock, but it
# runs at 6 MHz (right in later TinyUSB versions). Frames took 8 ms instead
# of 1, and a mouse, hearing nothing for 3 ms, went to sleep after its first
# report.
hcd_change("phy_clock = 48; // dedicated FS is 48Mhz" "phy_clock = (speed == TUSB_SPEED_LOW) ? 6 : 48;")
# A camera's packets (up to HCD_ISO_MPS_MAX) have to fit the receive FIFO:
# it gets all but a 64-byte packet's room for each kind of sending.
hcd_change("uint16_t nptxfsiz = 2 * nptx_largest;" "uint16_t nptxfsiz = nptx_largest;")
hcd_change("uint16_t rxfsiz = 2 * (ptx_largest + 2) + ghwcfg2.num_host_ch;"
           "(void) ptx_largest; uint16_t rxfsiz = dfifo_top - nptxfsiz - 16;")
# The camera's stream (tusb/hcd_iso.h), from the start-of-frame interrupt.
hcd_change("void hcd_int_handler(uint8_t rhport, bool in_isr) {"
           "#include \"hcd_iso.inc\"\nvoid hcd_int_handler(uint8_t rhport, bool in_isr) {")
hcd_change("const bool more_sof = handle_sof_irq(rhport, in_isr);"
           "const bool more_sof = handle_sof_irq(rhport, in_isr) || _iso.on;\n    if (_iso.on) iso_sof(dwc2);")
file(WRITE "${hcd_fixed}.new" "${hcd_text}")
configure_file("${hcd_fixed}.new" "${hcd_fixed}" COPYONLY)
set_source_files_properties("${hcd_fixed}" TARGET_DIRECTORY ${tusb_lib} PROPERTIES
  INCLUDE_DIRECTORIES "${tusb_dir}/src/portable/synopsys/dwc2"
  OBJECT_DEPENDS "${COMPONENT_DIR}/tusb/hcd_iso.inc")
target_sources(${tusb_lib} PRIVATE
  "${tusb_dir}/src/host/usbh.c"
  "${tusb_dir}/src/host/hub.c"
  "${hcd_fixed}"
  "${tusb_dir}/src/class/hid/hid_host.c"
  "${tusb_dir}/src/class/msc/msc_host.c")
