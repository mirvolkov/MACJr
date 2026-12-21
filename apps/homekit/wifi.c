/*
 * The SDK's Wi-Fi hooks (esp_hap_wifi.h), in place of esp_hap_wifi.c: on
 * MacJr the network is the WIFI program's business (the net HAL, the db),
 * HomeKit only runs while it is up. A HomeKit reset doesn't forget the
 * network, and the Home app can't move the board to another one (that is
 * MFi's Wi-Fi setup, not in the open SDK).
 */
#include <stdbool.h>

#include "esp_hap_bct_priv.h"
#include "esp_hap_wifi.h"

bool hap_is_network_configured(void) {
  return true;
}

void hap_wifi_restart(void) {
}

void hap_erase_network_info(void) {
}

esp_err_t hap_wifi_sta_switch(wifi_config_t *config) {
  (void)config;
  return ESP_ERR_NOT_SUPPORTED;
}

/* The Bonjour Conformance Test's hooks (esp_hap_bct.c, left out: it drives
 * Wi-Fi itself). Only Apple's certification tool calls for them. */
void hap_handle_bct_change_name(void) {
}

void hap_handle_hot_plug(void) {
}
