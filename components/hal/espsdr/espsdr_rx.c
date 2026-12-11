/* SPDX-License-Identifier: 0BSD
 *
 * espsdr receive: software-tuned LO and raw I/Q snapshots from the ADC
 * sample dump engine.
 *
 * Extracted from esp32-sdr-trx (github.com/jochenhammes/esp32-sdr-trx,
 * branch research/iq-tx), firmware/src/radio.c and capture.c. Kept: the RF
 * PLL tuning by software (sigma-delta word + VCO capacitor lock scan), the
 * receive path setup (Wi-Fi AGC off, forced gain, gain stages held through
 * the PBUS, width, RC filter) and the dump engine registers. Left out: the
 * bare-metal PHY calibration (IDF's esp_phy_enable() does it), the
 * two-core four-bank continuous streaming, the on-chip decimator, the USB
 * link, the polar-modulation transmitter and the manual DC/IQ/stage
 * overrides. Here one bank is a circular ring, and a capture runs it for
 * one full turn, stops it and copies the newest samples out.
 *
 * The radio-side registers are undocumented; names describe their use.
 */
#include "espsdr.h"
#include "espsdr_priv.h"
#include "lo_plan.h"

#include <string.h>

#include "esp_cpu.h"
#include "esp_private/regi2c_ctrl.h"
#include "esp_rom_sys.h"
#include "soc/soc.h"

#define REG(a) (*(volatile uint32_t *)(a))

/* Dump engine. */
#define DUMP_WRITE_INDEX_REG 0x60033d60u
#define DUMP_CONFIG_REG 0x60033d90u
#define DUMP_CTRL_RUN 0x80000000u
#define DUMP_CTRL_CIRCULAR 0x00024000u /* circular 16384-pair ring, IQ source 0 */
#define DUMP_CTRL_16MSPS 0x00010000u   /* dump clock 16 Msps instead of 80 */
#define DUMP_CONFIG_IQ 0x000c2040u
#define RING_PAIRS 16384u
#define RING_MASK (RING_PAIRS - 1u)
#define SENTINEL 0xa5c33c5au           /* bits 20+ set: never a sample */

/* Baseband, AGC and front end. */
#define BB_ENABLE_REG 0x6002600cu      /* bit 1 BB enable, bits 2..3 width, bit 28 MAC BB */
#define AGC_CTRL_REG 0x6001c01cu
#define AGC_GAIN_FORCE_REG 0x6001c02cu /* bits 24..30 gain selector, bit 23 force */
#define AGC_DISABLE_REG 0x6001c034u
#define AGC_RX_FORCE_REG 0x6001c080u
#define FE_WIDTH_REG 0x60006100u       /* bits 16..21 analog channel width */
#define PBUS_CTRL_REG 0x60006104u      /* bit 0 software owner, bit 1 write strobe */
#define PBUS_MODE_REG 0x6000610cu
#define PBUS_STATUS_REG 0x60006110u    /* bit 31 busy, bits 14..15 RX force */
#define PBUS_BB_GAIN_REG 0x60006118u   /* bits 9..17 current baseband gain */
#define PBUS_RF_GAIN_REG 0x6000611cu   /* bits 18..26 current RF gain */
#define RFPLL_OWNER_REG 0x6000e0c4u    /* bit 25 software RFPLL control */
#define PBUS_TIMEOUT_CYCLES 24000u

/* Analog (regi2c) blocks, host id 1. */
#define I2C_RFPLL 0x62
#define I2C_SDM 0x63
#define I2C_BB_FILTER 0x67

extern void rom_pbus_workmode(void);
extern void rom_pbus_xpd_rx_on(unsigned);
extern void rom_set_rxclk_en(unsigned);

static struct {
  uint32_t lo_hz;
  espsdr_rx_rate_t rate;
  unsigned width, filter, gain;
} settings = {
    .lo_hz = 2440000000u, .rate = ESPSDR_RX_16M, .width = 20, .filter = 0, .gain = 24,
};

static struct {
  bool ready;                    /* configured and tuned */
  bool owned;                    /* gain stages held through the PBUS */
  bool pll_owned;                /* RF PLL under software control (tune_pll) */
  uint32_t lo_hz;
  enum esp32s3_lo_mode lo_mode;
  unsigned pll_cap;
  uint32_t pbus_ctrl, pbus_mode; /* before taking them */
} rx;

/* ---- analog register access ---- */

static uint8_t analog_read(uint8_t block, uint8_t reg) { return regi2c_ctrl_read_reg(block, 1, reg); }

static void analog_write(uint8_t block, uint8_t reg, uint8_t value) {
  regi2c_ctrl_write_reg(block, 1, reg, value);
}

static void analog_write_bits(uint8_t block, uint8_t reg, uint8_t mask, uint8_t value) {
  uint8_t old = analog_read(block, reg);
  analog_write(block, reg, (uint8_t)((old & ~mask) | (value & mask)));
}

/* ---- RF PLL ---- */

static void set_pll_capacitor(unsigned cap) {
  analog_write(I2C_RFPLL, 1, (uint8_t)cap);
  analog_write_bits(I2C_RFPLL, 2, 0x10, (uint8_t)((cap >> 8) << 4));
}

static void set_pll_manual_capacitor(bool manual) {
  analog_write_bits(I2C_RFPLL, 11, 0x40, manual ? 0x40 : 0);
}

/* Programs the sigma-delta word, waits for the PLL's own calibration, then
 * scans all 512 VCO capacitor codes and pins the capacitor to the middle of
 * the longest run the PLL reports as locked. ~12 ms. */
static bool tune_pll(uint32_t lo_hz) {
  struct esp32s3_lo_plan plan;
  if (!esp32s3_plan_lo(lo_hz, ESP32S3_LO_AUTO, &plan)) {
    return false;
  }
  uint32_t word = plan.sdm_word;
  rx.lo_hz = plan.lo_hz;
  rx.lo_mode = plan.mode;

  /* Calibrate in normal conversion; the 5/6 mode is applied afterwards. */
  analog_write_bits(ESP32S3_CKGEN_BLOCK, ESP32S3_CKGEN_REG, ESP32S3_CKGEN_5_6_BIT, 0);

  REG(RFPLL_OWNER_REG) |= 1u << 25;
  rx.pll_owned = true;
  set_pll_manual_capacitor(false);
  analog_write(I2C_SDM, 0, 0x07);
  analog_write(I2C_SDM, 3, (uint8_t)(word >> 16));
  analog_write(I2C_SDM, 4, (uint8_t)(word >> 8));
  analog_write(I2C_SDM, 5, (uint8_t)word);
  analog_write(I2C_SDM, 0, 0x17);

  analog_write_bits(I2C_RFPLL, 0, 0x40, 0x40);
  analog_write_bits(I2C_RFPLL, 0, 0x20, 0x00);
  analog_write_bits(I2C_RFPLL, 0, 0x20, 0x20);
  analog_write_bits(I2C_RFPLL, 0, 0x40, 0x00);
  bool calibrated = false;
  for (unsigned poll = 0; poll < 100 && !calibrated; poll++) {
    esp_rom_delay_us(20);
    calibrated = analog_read(I2C_RFPLL, 7) & 2;
  }
  if (!calibrated) {
    return false;
  }
  esp_rom_delay_us(5);

  uint8_t saved_low = analog_read(I2C_RFPLL, 1);
  uint8_t saved_high = analog_read(I2C_RFPLL, 2);
  uint8_t saved_mode = analog_read(I2C_RFPLL, 11);
  set_pll_manual_capacitor(true);
  unsigned run_start = 0, run_length = 0, best_start = 0, best_length = 0;
  for (unsigned cap = 0; cap < 512; cap++) {
    set_pll_capacitor(cap);
    esp_rom_delay_us(20);
    bool locked = ((analog_read(I2C_RFPLL, 12) >> 2) & 3) == 0;
    if (!locked) {
      run_length = 0;
      continue;
    }
    if (run_length++ == 0) {
      run_start = cap;
    }
    if (run_length > best_length) {
      best_start = run_start;
      best_length = run_length;
    }
  }
  analog_write(I2C_RFPLL, 1, saved_low);
  analog_write_bits(I2C_RFPLL, 2, 0x10, saved_high);
  analog_write_bits(I2C_RFPLL, 11, 0x40, saved_mode);
  if (!best_length) {
    return false;
  }
  rx.pll_cap = best_start + (best_length - 1) / 2;
  set_pll_capacitor(rx.pll_cap);
  set_pll_manual_capacitor(true);
  return true;
}

/* ---- receive path ---- */

/* Write one analog register through the PBUS interface. */
static bool pbus_write(unsigned block, unsigned index, unsigned value) {
  uint32_t fields = ((value & 511u) << 6) | ((block & 15u) << 2) | ((index & 3u) << 15);
  REG(PBUS_CTRL_REG) = (REG(PBUS_CTRL_REG) & 0xfffe0001u) | (fields & 0x1fffcu) | 2u;
  uint32_t start = esp_cpu_get_cycle_count();
  while (REG(PBUS_STATUS_REG) & 0x80000000u) {
    if (esp_cpu_get_cycle_count() - start > PBUS_TIMEOUT_CYCLES) {
      REG(PBUS_CTRL_REG) &= ~2u;
      return false;
    }
  }
  REG(PBUS_CTRL_REG) &= ~2u;
  return true;
}

static void set_width(unsigned mhz) {
  bool wide = mhz == 40;
  REG(FE_WIDTH_REG) = (REG(FE_WIDTH_REG) & ~0x003f0000u) | (wide ? 0x00120000u : 0);
  REG(BB_ENABLE_REG) = (REG(BB_ENABLE_REG) & ~0xcu) | (wide ? 0x4u : 0);
}

static uint32_t dump_control(void) {
  return DUMP_CTRL_CIRCULAR | (settings.rate == ESPSDR_RX_16M ? DUMP_CTRL_16MSPS : 0);
}

/* Dump engine stopped, bank back to the CPU, RX forces and baseband off. */
static void park_receiver(void) {
  REG(ESPSDR_DUMP_CTRL_REG) &= ~DUMP_CTRL_RUN;
  REG(ESPSDR_BANK_SELECT_REG) &= ~15u;
  REG(AGC_RX_FORCE_REG) &= ~0xc1u;
  REG(PBUS_STATUS_REG) &= ~0xcf00u;
  REG(BB_ENABLE_REG) &= ~2u;
}

/* Parks the receiver and hands the gain stages back to the hardware. */
static bool release_receiver(void) {
  park_receiver();
  if (!rx.owned) {
    return true;
  }
  bool ok = pbus_write(0, 1, 0) && pbus_write(1, 1, 0) && pbus_write(1, 2, 0);
  REG(PBUS_CTRL_REG) = rx.pbus_ctrl;
  REG(PBUS_MODE_REG) = rx.pbus_mode;
  rx.owned = false;
  return ok;
}

static bool configure_receiver(void) {
  park_receiver();

  /* The width selects an analog RC bank on the baseband enable edge, so it
   * is programmed before that edge. */
  set_width(settings.width);

  /* Enable the baseband, disable the Wi-Fi AGC and force the RX gain. */
  REG(BB_ENABLE_REG) |= 0x10000000u;
  REG(BB_ENABLE_REG) &= ~2u;
  esp_rom_delay_us(1);
  REG(BB_ENABLE_REG) |= 2u;
  REG(AGC_CTRL_REG) = (REG(AGC_CTRL_REG) & 0xff00ffffu) | 0x007f0000u;
  REG(AGC_DISABLE_REG) |= 0x80u;
  REG(AGC_RX_FORCE_REG) |= 1u;
  REG(AGC_GAIN_FORCE_REG) = (REG(AGC_GAIN_FORCE_REG) & 0x007fffffu) | (settings.gain << 24) | 0x00800000u;
  REG(PBUS_STATUS_REG) |= 0xc000u;

  /* Baseband RC filter: registers 6/7 serve 40 MHz, 4/5 serve 20 MHz. */
  set_width(settings.width);
  unsigned filter = settings.width == 40 ? 6 : 4;
  analog_write(I2C_BB_FILTER, filter, settings.filter & 63);
  analog_write(I2C_BB_FILTER, filter + 1, (settings.filter >> 8) & 63);

  /* Let the forced gain settle, capture the stages it selected, then take
   * PBUS ownership and hold them there with the baseband disabled. */
  esp_rom_delay_us(100);
  unsigned bb = (REG(PBUS_BB_GAIN_REG) >> 9) & 511;
  unsigned rf = (REG(PBUS_RF_GAIN_REG) >> 18) & 511;
  rx.pbus_ctrl = REG(PBUS_CTRL_REG);
  rx.pbus_mode = REG(PBUS_MODE_REG);
  REG(PBUS_MODE_REG) &= ~0x08000000u;
  REG(PBUS_CTRL_REG) |= 1u;
  rx.owned = true;
  REG(BB_ENABLE_REG) &= ~2u;

  /* Receive-only power configuration: both TX groups stay off. */
  bool ok = pbus_write(4, 1, 0) && pbus_write(5, 1, 0) && pbus_write(0, 1, 0x184) &&
            pbus_write(1, 1, 0x189) && pbus_write(1, 2, rf) && pbus_write(0, 1, bb);
  if (!ok) {
    return false;
  }
  REG(DUMP_CONFIG_REG) = DUMP_CONFIG_IQ;
  esp_rom_delay_us(100);
  REG(ESPSDR_DUMP_CTRL_REG) = dump_control();
  return true;
}

static esp_err_t reconfigure(bool retune) {
  rx.ready = false;
  espsdr_trace("rx release");
  if (!release_receiver()) {
    return ESP_FAIL;
  }
  espsdr_trace("rx clocks");
  rom_pbus_workmode();
  rom_pbus_xpd_rx_on(1);
  rom_set_rxclk_en(1);
  espsdr_trace("rx pll tune");
  if (retune && !tune_pll(settings.lo_hz)) {
    return ESP_FAIL;
  }
  espsdr_trace("rx configure");
  if (!configure_receiver()) {
    return ESP_FAIL;
  }
  /* 5/6 conversion below 2.21 GHz; every other CKGEN bit is kept. */
  uint8_t mode = rx.lo_mode == ESP32S3_LO_5_6 ? ESP32S3_CKGEN_5_6_BIT : 0;
  analog_write_bits(ESP32S3_CKGEN_BLOCK, ESP32S3_CKGEN_REG, ESP32S3_CKGEN_5_6_BIT, mode);
  esp_rom_delay_us(3000);
  if ((analog_read(ESP32S3_CKGEN_BLOCK, ESP32S3_CKGEN_REG) & ESP32S3_CKGEN_5_6_BIT) != mode) {
    return ESP_FAIL;
  }
  rx.ready = true;
  return ESP_OK;
}

esp_err_t espsdr_rx_setup(void) { return reconfigure(true); }

void espsdr_rx_release(void) {
  if (!rx.ready && !rx.owned && !rx.pll_owned) {
    return; /* never set up: leave the analog registers alone */
  }
  release_receiver();
  rx.ready = false;
  /* Give the PLL back to the PHY (set_chanfreq) in normal conversion. */
  analog_write_bits(ESP32S3_CKGEN_BLOCK, ESP32S3_CKGEN_REG, ESP32S3_CKGEN_5_6_BIT, 0);
  set_pll_manual_capacitor(false);
  REG(RFPLL_OWNER_REG) &= ~(1u << 25);
  rx.pll_owned = false;
}

uint32_t espsdr_tx_lo_grid(uint32_t hz) {
  struct esp32s3_lo_plan plan;
  return esp32s3_plan_lo(hz, ESP32S3_LO_AUTO, &plan) ? plan.lo_hz : 0;
}

esp_err_t espsdr_pll_set(uint32_t hz) {
  rx.ready = false; /* the receiver retunes on its next use */
  if (!tune_pll(hz)) {
    return ESP_FAIL;
  }
  uint8_t mode = rx.lo_mode == ESP32S3_LO_5_6 ? ESP32S3_CKGEN_5_6_BIT : 0;
  analog_write_bits(ESP32S3_CKGEN_BLOCK, ESP32S3_CKGEN_REG, ESP32S3_CKGEN_5_6_BIT, mode);
  esp_rom_delay_us(3000);
  return (analog_read(ESP32S3_CKGEN_BLOCK, ESP32S3_CKGEN_REG) & ESP32S3_CKGEN_5_6_BIT) == mode ? ESP_OK : ESP_FAIL;
}

/* Applies a settings change; on failure restores the previous settings. */
static esp_err_t apply(typeof(settings) previous) {
  if (espsdr_tx_running()) {
    settings = previous;
    return ESP_ERR_INVALID_STATE;
  }
  bool retune = settings.lo_hz != previous.lo_hz || !rx.ready;
  if (reconfigure(retune) == ESP_OK) {
    return ESP_OK;
  }
  settings = previous;
  reconfigure(true);
  return ESP_FAIL;
}

esp_err_t espsdr_rx_tune(uint32_t hz) {
  if (hz < ESPSDR_RX_MIN_HZ || hz > ESPSDR_RX_MAX_HZ) {
    return ESP_ERR_INVALID_ARG;
  }
  typeof(settings) previous = settings;
  settings.lo_hz = hz;
  return apply(previous);
}

esp_err_t espsdr_rx_rate(espsdr_rx_rate_t rate) {
  if (rate != ESPSDR_RX_80M && rate != ESPSDR_RX_16M) {
    return ESP_ERR_INVALID_ARG;
  }
  typeof(settings) previous = settings;
  settings.rate = rate;
  return apply(previous);
}

esp_err_t espsdr_rx_width(unsigned mhz) {
  if (mhz != 20 && mhz != 40) {
    return ESP_ERR_INVALID_ARG;
  }
  typeof(settings) previous = settings;
  settings.width = mhz;
  return apply(previous);
}

esp_err_t espsdr_rx_gain(unsigned gain) {
  if (gain > 127) {
    return ESP_ERR_INVALID_ARG;
  }
  typeof(settings) previous = settings;
  settings.gain = gain;
  return apply(previous);
}

void espsdr_rx_info(espsdr_rx_info_t *info) {
  info->lo_hz = rx.lo_hz;
  info->rate = settings.rate;
  info->width_mhz = settings.width;
  info->gain = settings.gain;
  info->pll_cap = rx.pll_cap;
  info->lo_5_6 = rx.lo_mode == ESP32S3_LO_5_6;
}

int espsdr_rx_capture(uint32_t *out, unsigned n) {
  if (espsdr_tx_running() || !out || !n || n > ESPSDR_RX_MAX_SAMPLES) {
    return -1;
  }
  if (!rx.ready && reconfigure(true) != ESP_OK) {
    return -1; /* first use, or the first after a transmit */
  }
  uint32_t ctrl = dump_control();
  uint32_t idle = REG(ESPSDR_BANK_SELECT_REG) & ~15u;

  /* Sentinels show a word the engine never wrote. */
  REG(ESPSDR_DUMP_CTRL_REG) = ctrl;
  REG(ESPSDR_BANK_SELECT_REG) = idle;
  espsdr_fence();
  for (unsigned i = 0; i < RING_PAIRS; i++) {
    ESPSDR_BANK[i] = SENTINEL;
  }
  espsdr_fence();

  /* Run one full ring (plus margin) so every word is from this capture. */
  REG(ESPSDR_BANK_SELECT_REG) = idle | ESPSDR_BANK_SELECT;
  espsdr_fence();
  REG(ESPSDR_DUMP_CTRL_REG) = ctrl | DUMP_CTRL_RUN;
  espsdr_fence();
  esp_rom_delay_us(settings.rate == ESPSDR_RX_16M ? RING_PAIRS / 16 + 50 : RING_PAIRS / 80 + 20);
  REG(ESPSDR_DUMP_CTRL_REG) = ctrl;
  espsdr_fence();
  esp_rom_delay_us(2); /* samples still in the ADC pipeline land */
  unsigned end = REG(DUMP_WRITE_INDEX_REG) & RING_MASK;
  REG(ESPSDR_BANK_SELECT_REG) = idle;
  espsdr_fence();

  /* The newest n pairs end at the write index; skip a few at the very end
   * (the engine can repeat its last burst). */
  unsigned first = (end - n - 16u) & RING_MASK;
  for (unsigned i = 0; i < n; i++) {
    uint32_t w = ESPSDR_BANK[(first + i) & RING_MASK];
    if (w == SENTINEL) {
      return -1;
    }
    out[i] = w & 0xfffffu;
  }
  return (int)n;
}
