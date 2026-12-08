/*
 * espsdr: open/close and the SRAM bank reservation -- see espsdr.h.
 * Receive is in espsdr_rx.c, transmit and the PHY bring-up in espsdr_tx.c.
 */
#include "espsdr.h"
#include "espsdr_priv.h"

#include "esp_log.h"
#include "heap_memory_layout.h"
#include "net.h"

/* Both radio engines read/write this bank directly, so neither the heap nor
 * anything else may live there. Costs 64 KB of internal SRAM from boot,
 * whether or not the SDR is used -- the reason it lives on a branch. */
SOC_RESERVE_MEMORY_REGION(ESPSDR_BANK_BASE, ESPSDR_BANK_END, espsdr_bank);

static const char *TAG = "espsdr";
static bool s_open;
static espsdr_trace_fn s_trace;

void espsdr_set_trace(espsdr_trace_fn fn) { s_trace = fn; }

void espsdr_trace(const char *step) {
  ESP_LOGI(TAG, "%s", step);
  if (s_trace) {
    s_trace(step);
  }
}

esp_err_t espsdr_open(void) {
  if (s_open) {
    return ESP_OK;
  }
  espsdr_trace("wifi down");
  net_wifi_down(); /* the station and the SDR can't share the radio */
  esp_err_t err = espsdr_phy_up();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "PHY: %s", esp_err_to_name(err));
    return err;
  }
  /* The receiver is set up on its first use (espsdr_rx_*), not here, so a
   * transmit-only program never runs the PLL scan and PBUS setup. */
  s_open = true;
  espsdr_trace("open");
  return ESP_OK;
}

void espsdr_close(void) {
  if (!s_open) {
    return;
  }
  espsdr_rx_release();
  espsdr_phy_down();
  s_open = false;
  ESP_LOGI(TAG, "radio closed");
}
