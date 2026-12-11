/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * espsdr transmit: raw I/Q playback from SRAM, and the PHY bring-up.
 *
 * Extracted from esp32-iq-tx (github.com/whstudio123/esp32-iq-tx),
 * firmware/src/targets/esp32s3.c + iq_tx.c; the S31 backend and the
 * OFDM/modulation parts are left out. Vendor RF/PA preparation is kept as
 * is; the three explicit NCO clears after it are what make the playback,
 * not the test tone, reach the antenna.
 */
#include "espsdr.h"
#include "espsdr_priv.h"

#include "esp_check.h"
#include "esp_phy_cert_test.h"
#include "esp_phy_init.h"
#include "esp_private/periph_ctrl.h"
#include "esp_rom_sys.h"
#include "soc/periph_defs.h"
#include "soc/soc.h"
#include "soc/syscon_reg.h"

#define TX_ADC_REG 0x60033d5cu  /* the dump engine: kept off during TX */
#define TX_PLAY_REG 0x60033d64u /* count, count&255 << 20, bit 19 loop, 15 80M, 31 play */
#define NCO_EN_BIT BIT(18)      /* in 0x60006040 / 44 / 4c */

static const char *TAG = "espsdr";

/* Vendor PHY helpers: ROM (esp32s3.rom.ld), libphy and librftest. */
extern void rom_pbus_debugmode(void), rom_pbus_workmode(void);
extern void rom_pbus_xpd_tx_on(unsigned, unsigned), rom_pbus_xpd_tx_off(void);
extern void rom_pbus_xpd_rx_off(void);
extern void rom_set_txclk_en(unsigned), rom_set_rxclk_en(unsigned), rom_dac_rate_set(unsigned);
extern void rom_loopback_mode_en(unsigned), rom_set_loopback_gain(unsigned, unsigned, unsigned);
extern void force_txon_mode(unsigned, unsigned, unsigned), stop_tx_tone(unsigned);
extern void set_chanfreq(unsigned, unsigned);

static uint32_t s_owner_idle; /* bank-select register with our bits clear */
static size_t s_loaded;
static bool s_running;
static bool s_pll;         /* the PLL tuned off the channel grid by us */
static uint32_t s_control; /* TX_PLAY_REG word of the running loop, play bit clear */

static void tx_off(void) {
  REG_WRITE(TX_PLAY_REG, 0);
  REG_WRITE(TX_ADC_REG, 0);
  stop_tx_tone(0);
  force_txon_mode(0, 0, 0);
  rom_loopback_mode_en(0);
  rom_pbus_xpd_tx_off();
  rom_pbus_xpd_rx_off();
  rom_set_txclk_en(0);
  rom_set_rxclk_en(0);
  rom_pbus_workmode();
  REG_WRITE(ESPSDR_BANK_SELECT_REG, s_owner_idle);
  espsdr_fence();
}

esp_err_t espsdr_phy_up(void) {
  /* esp32-iq-tx did a full esp_wifi_init()/deinit() dance here to leave the
   * RF ready, but that needs tens of KB of internal/DMA RAM, which isn't
   * free once this firmware is up (an SDR app sees ~13 KB DMA). The Wi-Fi
   * driver is not what the RF test functions need -- only the PHY powered
   * and calibrated. esp_phy_enable() does exactly that, cheaply, so bring
   * the PHY up directly and skip the Wi-Fi driver entirely.
   *
   * esp_phy_enable() does not power the Wi-Fi/BT MAC+baseband domain: the
   * Wi-Fi driver does that in esp_wifi_init() (and net_wifi_down() turns it
   * off again). Without it the first PHY register access stalls forever --
   * so power it first, as IDF's own PHY test (test_phy_rtc.c) does. */
  espsdr_trace("power domain");
  esp_wifi_power_domain_on();
  espsdr_trace("wifi module");
  periph_module_enable(PERIPH_WIFI_MODULE); /* MAC/clock domain for the engines */
  espsdr_trace("phy enable");
  esp_phy_enable(PHY_MODEM_WIFI);
  espsdr_trace("rftest config");
  esp_phy_rftest_config(1);
  espsdr_trace("rftest init");
  esp_phy_rftest_init();
  esp_phy_tx_contin_en(false);
  esp_phy_cbw40m_en(false);
  /* The dump engine needs the Wi-Fi MAC clock (bit 6), which the public
   * clock-gate mask leaves out (from esp32-sdr-trx radio.c). */
  REG_SET_BIT(SYSCON_WIFI_CLK_EN_REG, BIT(6));
  s_owner_idle = REG_READ(ESPSDR_BANK_SELECT_REG) & ~15u;
  s_loaded = 0;
  s_running = false;
  espsdr_trace("tx off");
  tx_off();
  return ESP_OK;
}

void espsdr_phy_down(void) {
  tx_off();
  s_running = false;
  esp_phy_rftest_config(0);
  esp_phy_disable(PHY_MODEM_WIFI);
  periph_module_disable(PERIPH_WIFI_MODULE);
  esp_wifi_power_domain_off();
}

esp_err_t espsdr_tx_load(const uint32_t *samples, size_t n) {
  if (s_running) {
    return ESP_ERR_INVALID_STATE;
  }
  if (!samples || !n || n > ESPSDR_TX_MAX_SAMPLES || n % ESPSDR_TX_ALIGN) {
    return ESP_ERR_INVALID_ARG;
  }
  for (size_t i = 0; i < n; i++) {
    if (samples[i] & 0xfff00000u) {
      return ESP_ERR_INVALID_ARG; /* rejected before SRAM is touched */
    }
  }
  REG_WRITE(ESPSDR_BANK_SELECT_REG, s_owner_idle);
  espsdr_fence();
  for (size_t i = 0; i < n; i++) {
    ESPSDR_BANK[i] = samples[i];
  }
  espsdr_fence();
  s_loaded = n;
  return ESP_OK;
}

esp_err_t espsdr_tx_start(unsigned channel, uint32_t rate_hz, unsigned backoff_qdb) {
  if (s_running || !s_loaded) {
    return ESP_ERR_INVALID_STATE;
  }
  if (channel < 1 || channel > 13 || backoff_qdb > 120 ||
      (rate_hz != 40000000 && rate_hz != 80000000)) {
    return ESP_ERR_INVALID_ARG;
  }
  espsdr_rx_release(); /* the receiver owns the PLL and gain stages */

  unsigned dac_clock = rate_hz == 40000000 ? 1 : 0; /* rom_dac_rate_set: 1 = 40M, 0 = 80M */
  espsdr_trace("tx chanfreq");
  set_chanfreq(2412 + 5 * (channel - 1), 0);
  stop_tx_tone(0);
  rom_pbus_debugmode();
  rom_set_txclk_en(1);
  rom_dac_rate_set(dac_clock);
  rom_pbus_xpd_tx_on(0, 128);
  rom_set_rxclk_en(1);
  rom_set_loopback_gain(0, 0x104, 128);
  rom_loopback_mode_en(1);
  espsdr_trace("tx force on");
  force_txon_mode(1, 0, 10);
  esp_rom_delay_us(20);
  rom_loopback_mode_en(0);
  espsdr_trace("tx tone prep");
  esp_phy_wifi_tx_tone(1, channel, backoff_qdb); /* PA prep; briefly CW */
  rom_set_txclk_en(1);
  rom_set_rxclk_en(0);
  rom_dac_rate_set(dac_clock);
  REG_CLR_BIT(0x60006040, NCO_EN_BIT);
  REG_CLR_BIT(0x60006044, NCO_EN_BIT);
  REG_CLR_BIT(0x6000604c, NCO_EN_BIT);
  REG_WRITE(TX_ADC_REG, 0);
  REG_WRITE(TX_PLAY_REG, 0);
  REG_WRITE(ESPSDR_BANK_SELECT_REG, s_owner_idle | ESPSDR_BANK_SELECT);
  uint32_t control = (uint32_t)s_loaded | (((uint32_t)s_loaded & 255u) << 20) | BIT(19);
  if (!dac_clock) {
    control |= BIT(15);
  }
  REG_WRITE(TX_PLAY_REG, control);
  espsdr_fence();
  espsdr_trace("tx play");
  REG_WRITE(TX_PLAY_REG, control | BIT(31));
  espsdr_fence();
  s_control = control;
  s_running = true;
  return ESP_OK;
}

esp_err_t espsdr_tx_start_hz(uint32_t lo_hz, uint32_t rate_hz, unsigned backoff_qdb) {
  if (s_running || !s_loaded) {
    return ESP_ERR_INVALID_STATE;
  }
  if (!espsdr_tx_lo_grid(lo_hz)) {
    return ESP_ERR_INVALID_ARG;
  }
  /* The PA is prepared on the nearest channel, as for a channel start;
   * then the PLL moves (the receiver's tuning: sigma-delta word and a VCO
   * capacitor scan, ~15 ms) with the loop paused, so only the LO leakage
   * sweeps meanwhile. */
  int ch = ((int)(lo_hz / 1000000u) - 2412 + 2) / 5 + 1;
  ch = ch < 1 ? 1 : ch > 13 ? 13 : ch;
  esp_err_t err = espsdr_tx_start((unsigned)ch, rate_hz, backoff_qdb);
  if (err != ESP_OK) {
    return err;
  }
  REG_WRITE(TX_PLAY_REG, s_control);
  espsdr_fence();
  espsdr_trace("tx pll tune");
  s_pll = true;
  if (espsdr_pll_set(lo_hz) != ESP_OK) {
    espsdr_tx_stop();
    return ESP_FAIL;
  }
  REG_WRITE(TX_PLAY_REG, s_control | BIT(31));
  espsdr_fence();
  return ESP_OK;
}

esp_err_t espsdr_tx_stop(void) {
  if (!s_running) {
    return ESP_OK;
  }
  tx_off();
  s_running = false;
  if (s_pll) { /* the PLL back to the PHY in normal conversion */
    espsdr_rx_release();
    s_pll = false;
  }
  return ESP_OK; /* the receiver comes back on its next use */
}

esp_err_t espsdr_tx_key(bool on) {
  if (!s_running) {
    return ESP_ERR_INVALID_STATE;
  }
  /* Only the play bit: the PA, the clocks and the bank stay as
   * espsdr_tx_start() left them, so this takes microseconds. */
  REG_WRITE(TX_PLAY_REG, on ? s_control | BIT(31) : s_control);
  espsdr_fence();
  return ESP_OK;
}

bool espsdr_tx_running(void) { return s_running; }
