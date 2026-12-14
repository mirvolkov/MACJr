idf_component_register(SRCS "main.c" "ota.c" "netupd.c" "serterm.c"
                       INCLUDE_DIRS "."
                       REQUIRES display sdcard spi_flash matrix keyboard boot monitor speaker db logdev exec sshd ir net app_update esp_app_format esp_http_server esp_timer nvs_flash esp_driver_usb_serial_jtag)
