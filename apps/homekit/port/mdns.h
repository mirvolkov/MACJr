/*
 * The one type the HomeKit SDK takes from ESP-IDF's mdns component
 * (esp_hap_mdns.h). The responder itself is apps/homekit/mdns.c, which
 * implements the SDK's hap_mdns_* calls in place of esp_hap_mdns.c.
 */
#ifndef HOMEKIT_MDNS_H
#define HOMEKIT_MDNS_H

typedef struct {
  const char *key;
  const char *value;
} mdns_txt_item_t;

#endif
