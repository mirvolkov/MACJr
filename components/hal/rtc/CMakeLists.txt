# ESP32-S3 HAL backend: DS1302 battery-backed clock, bit-banged (CLK 48,
# DAT 38, CE 39). Component name (derived from this directory) is "rtc".
idf_component_register(
  SRCS "ds1302.c"
  INCLUDE_DIRS "."
  REQUIRES esp_common
  PRIV_REQUIRES esp_driver_gpio esp_rom freertos
)
