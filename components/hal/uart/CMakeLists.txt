# ESP32-S3 HAL backend: the UARTs for programs (uart_port: UART0-2, given
# back when programs end) and the external DB9 serial port on UART1 at TTL
# levels (uart_db9: TXD GPIO17, RXD GPIO18, RTS GPIO15, CTS GPIO16).
# Component name (derived from this directory) is "uart".
idf_component_register(
  SRCS "uart_port.c" "uart_db9.c"
  INCLUDE_DIRS "."
  REQUIRES esp_driver_uart esp_driver_gpio freertos db
)
