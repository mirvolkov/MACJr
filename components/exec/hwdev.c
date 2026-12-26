/* The board's ports in /dev: brings the three devices of hwdev.h up. */
#include "hwdev.h"

#include <stddef.h>

#include "esp_log.h"

static const char *TAG = "hwdev";

esp_err_t hwdev_init(void) {
  static const struct {
    const char *name;
    esp_err_t (*init)(void);
  } devs[] = {
    {UART_DEV, uartdev_init},
    {I2C_DEV, i2cdev_init},
    {SPI_DEV, spidev_init},
  };
  esp_err_t first = ESP_OK;
  for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) {
    esp_err_t err = devs[i].init();
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "no %s: %s", devs[i].name, esp_err_to_name(err));
      first = first == ESP_OK ? err : first;
    }
  }
  return first;
}
