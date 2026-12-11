/*
 * ESP32-S3 Wi-Fi radio as a raw I/Q SDR: receive and transmit, no modem.
 *
 * Both directions go through one reserved 64 KB internal SRAM bank at
 * 0x3fcd0000 that the radio reads or writes directly:
 *
 *  - RX: the PHY's ADC sample dump engine writes complex baseband pairs
 *    into the bank as a circular ring; the CPU takes a snapshot. The LO is
 *    tuned by software over 1.84..2.79 GHz (not just Wi-Fi channels).
 *    From esp32-sdr-trx (jochenhammes, branch research/iq-tx), 0BSD.
 *  - TX: the DAC playback engine loops a preloaded waveform from the bank
 *    at 40 or 80 Msps on a 2.4 GHz channel.
 *    From esp32-iq-tx (whstudio123), GPL-3.0-or-later.
 *
 * Snapshot/loop only: no continuous streaming, no modulation. A sample word
 * is I in bits 0..9 and Q in bits 10..19, both 10-bit two's complement.
 *
 * Exclusive: espsdr_open() stops the Wi-Fi station (net_wifi_down()) and
 * puts the PHY in RF test mode. One task owns it. Transmitting needs a
 * licence for the band you use, or a shielded setup.
 */
#ifndef MACJR_ESPSDR_H
#define MACJR_ESPSDR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPSDR_RX_MAX_SAMPLES 16000u /* per snapshot (ring is 16384) */
#define ESPSDR_TX_MAX_SAMPLES 16128u
#define ESPSDR_TX_ALIGN 256u         /* TX sample count must be a multiple */
#define ESPSDR_RX_MIN_HZ 1841666667u
#define ESPSDR_RX_MAX_HZ 2790000000u

typedef enum {
  ESPSDR_RX_80M = 0, /* 80 Msps, 40 MHz analog width by default */
  ESPSDR_RX_16M = 1, /* 16 Msps, 20 MHz analog width by default */
} espsdr_rx_rate_t;

typedef struct {
  uint32_t lo_hz;          /* effective LO after rounding to the PLL grid */
  espsdr_rx_rate_t rate;
  unsigned width_mhz;      /* analog channel width: 20 or 40 */
  unsigned gain;           /* AGC table index 0..127 (not dB) */
  unsigned pll_cap;        /* VCO capacitor code chosen by the lock scan */
  bool lo_5_6;             /* LO below 2.21 GHz: 5/6 conversion mode */
} espsdr_rx_info_t;

static inline uint32_t espsdr_pack(int i, int q) {
  return ((uint32_t)i & 1023u) | (((uint32_t)q & 1023u) << 10);
}
static inline int espsdr_i(uint32_t w) { return (int32_t)(w << 22) >> 22; }
static inline int espsdr_q(uint32_t w) { return (int32_t)(w << 12) >> 22; }

/* Take the radio: PHY up and calibrated, RF test mode. Idempotent. The
 * receiver (2.44 GHz / 16 Msps / gain 24 until changed) is set up on its
 * first use, so a transmit-only program never runs that part. */
esp_err_t espsdr_open(void);
/* Stop TX/RX and power the PHY down. Wi-Fi can be started again afterwards
 * (net_wifi_connect), though a reboot is the safest way back. */
void espsdr_close(void);

/* Debugging: `fn` gets the name of each bring-up step (open, receiver
 * setup, transmit start) before it runs, so a hang shows where it stopped.
 * NULL turns it off. The steps also go to the log. */
typedef void (*espsdr_trace_fn)(const char *step);
void espsdr_set_trace(espsdr_trace_fn fn);

/* ---- receive ---- */

/* Each setter reconfigures the whole receive path (a few to ~15 ms with a
 * retune); TX must be stopped. ESP_FAIL leaves the previous settings. */
esp_err_t espsdr_rx_tune(uint32_t hz);       /* ESPSDR_RX_MIN_HZ..MAX_HZ */
esp_err_t espsdr_rx_rate(espsdr_rx_rate_t rate);
esp_err_t espsdr_rx_width(unsigned mhz);      /* 20 or 40 */
esp_err_t espsdr_rx_gain(unsigned gain);      /* 0..127 */
void espsdr_rx_info(espsdr_rx_info_t *info);

/* Capture the latest `n` (<= ESPSDR_RX_MAX_SAMPLES) contiguous samples
 * into `out`. Runs the engine for one full ring (~0.2 ms at 80 Msps,
 * ~1 ms at 16 Msps) so every word is fresh. Returns n, or -1. */
int espsdr_rx_capture(uint32_t *out, unsigned n);

/* ---- transmit ---- */

/* Copy a waveform into the radio's bank (TX stopped). n <= ESPSDR_TX_MAX
 * and a multiple of ESPSDR_TX_ALIGN; words must have bits 20..31 clear. */
esp_err_t espsdr_tx_load(const uint32_t *samples, size_t n);
/* Loop the loaded waveform on 2.4 GHz channel 1..13 (2412 + 5*(ch-1) MHz)
 * at 40 or 80 Msps. backoff_qdb 0..120 is the vendor CW preparation
 * argument in 1/4 dB, not a calibrated output power. A short CW burst is
 * sent while the PA is prepared. The receiver is parked meanwhile. */
esp_err_t espsdr_tx_start(unsigned channel, uint32_t rate_hz, unsigned backoff_qdb);
/* The same at any LO the PLL reaches, 1.84..2.79 GHz (ESPSDR_RX_MIN_HZ..
 * MAX_HZ), on its ~458 Hz grid (~381 Hz below 2.21 GHz, the 5/6 mode):
 * the PA is prepared on the nearest channel, then the PLL is retuned with
 * the loop paused (~15 ms). Experimental: off 2.4 GHz the RF filters and
 * the PA lose power, and nominal frequencies carry the crystal's error. */
esp_err_t espsdr_tx_start_hz(uint32_t lo_hz, uint32_t rate_hz, unsigned backoff_qdb);
/* The LO espsdr_tx_start_hz() really gets for `hz`, or 0 out of range. */
uint32_t espsdr_tx_lo_grid(uint32_t hz);
/* Stop playback. The receiver is set up again on its next use. */
esp_err_t espsdr_tx_stop(void);
/* Keying while running: pause (false) or resume (true) the loop without
 * the PA preparation espsdr_tx_start() does, in microseconds. Paused, the
 * DAC idles and only the LO leakage at the channel centre stays. */
esp_err_t espsdr_tx_key(bool on);
bool espsdr_tx_running(void);

#ifdef __cplusplus
}
#endif

#endif
