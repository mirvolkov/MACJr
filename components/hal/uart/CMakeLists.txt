# ESP32-S3 HAL backend: the UARTs for programs (uart_port: UART0-2, given
# back when programs end). UART1 is on the DB9 connector at TTL levels: TX
# GPIO17, RX GPIO18.
# Component name (derived from this directory) is "uart".
idf_component_register(
  SRCS "uart_port.c"
  INCLUDE_DIRS "."
  REQUIRES esp_driver_uart esp_driver_gpio freertos
)
