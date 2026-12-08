# ESP32-S3 Wi-Fi radio as a raw I/Q SDR: RX snapshots from the ADC dump
# engine, TX loops from the DAC playback engine (see espsdr.h). Separate
# from the Si5351 HF radio in components/hal/sdr. Needs
# CONFIG_ESP_PHY_ENABLE_CERT_TEST=y (librftest: force_txon_mode, ...).
# Component name is "espsdr".
idf_component_register(
  SRCS "espsdr.c" "espsdr_rx.c" "espsdr_tx.c"
  INCLUDE_DIRS "."
  PRIV_INCLUDE_DIRS "private"
  REQUIRES esp_common
  PRIV_REQUIRES esp_wifi esp_phy esp_hw_support esp_rom soc heap log net nvs_flash esp_netif esp_event
)
