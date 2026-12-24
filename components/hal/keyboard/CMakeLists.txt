# ESP32-S3 HAL backend: MCP23018 16-bit I2C GPIO expander used as the
# keyboard input chip (keyboard.c), and the pointer's event queue
# (mouse.c, mouse.h). Component name (derived from this directory) is
# "keyboard".
idf_component_register(
  SRCS "keyboard.c" "mouse.c"
  INCLUDE_DIRS "."
  REQUIRES esp_driver_i2c freertos vfs i2c_bus devfs esp_timer
)
