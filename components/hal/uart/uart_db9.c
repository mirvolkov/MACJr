/*
 * The external DB9 serial port on UART1 (uart_db9.h): opened at boot with
 * the saved inversion and RTS.
 */
#include "uart_db9.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "db.h"
#include "esp_log.h"

static const char *TAG = "uart_db9";

static bool s_up;

static unsigned load(const char *key) {
  char buf[12];
  if (db_read(key, buf, sizeof(buf)) != ESP_OK) {
    return 0;
  }
  char *end;
  unsigned long v = strtoul(buf, &end, 10);
  if (end == buf || *end) {
    ESP_LOGW(TAG, "bad %s=%s in the config, ignored", key, buf);
    return 0;
  }
  return (unsigned)v;
}

/* A write goes to the card and waits for it: only when the value changed. */
static void save(const char *key, unsigned v) {
  char buf[12], was[12];
  snprintf(buf, sizeof(buf), "%u", v);
  if (db_read(key, was, sizeof(was)) == ESP_OK && strcmp(was, buf) == 0) {
    return;
  }
  esp_err_t err = db_update(key, buf);
  if (err == ESP_ERR_NOT_FOUND) {
    err = db_create(key, buf);
  }
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "saving %s failed: %s", key, esp_err_to_name(err));
  }
}

void uart_db9_save(void) {
  save("db9_inv", uart_port_inverse(UART_DB9_NUM));
  save("db9_rts", uart_port_rts(UART_DB9_NUM));
}

esp_err_t uart_db9_init(void) {
  if (s_up) {
    return ESP_OK;
  }
  esp_err_t err = uart_port_init();
  if (err == ESP_OK) {
    err = uart_port_open(UART_DB9_NUM);
  }
  if (err == ESP_OK) {
    err = uart_port_set_inverse(UART_DB9_NUM, load("db9_inv") & UART_INV_ALL);
  }
  if (err == ESP_OK) {
    err = uart_port_set_rts(UART_DB9_NUM, load("db9_rts") != 0);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "DB9 port setup failed: %s", esp_err_to_name(err));
    return err;
  }
  s_up = true;
  ESP_LOGI(TAG, "DB9 port on UART%d: TXD %d, RXD %d, RTS %d, CTS %d; inverted 0x%x, RTS %s", UART_DB9_NUM,
           UART_DB9_GPIO_TXD, UART_DB9_GPIO_RXD, UART_DB9_GPIO_RTS, UART_DB9_GPIO_CTS,
           uart_port_inverse(UART_DB9_NUM), uart_port_rts(UART_DB9_NUM) ? "asserted" : "released");
  return ESP_OK;
}
