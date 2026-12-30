/*
 * JACK_VIEWER.ELF -- the two ADC inputs of the 3.5 mm jack, live: left on
 * GPIO6 (ADC1 channel 5), right on GPIO7 (ADC1 channel 6), each as the raw
 * 12-bit reading and in millivolts at the pin.
 *
 * Single readings, not averages: a steady voltage stands still, sound makes
 * the numbers jump around the bias. The range is 0 to about 3.1 V.
 *
 * Cx exits.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"
#include "keyboard.h"
#include "macjr.h"

#define POLL_MS 100 /* between two readings */

static const struct {
  const char *name;
  adc_channel_t channel;
} s_inputs[] = {
  {"Left  GPIO6", ADC_CHANNEL_5},
  {"Right GPIO7", ADC_CHANNEL_6},
};
#define INPUTS (int)(sizeof(s_inputs) / sizeof(s_inputs[0]))

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali[INPUTS]; /* NULL: no calibration, raw only */

static macjr_tty_t *s_tty;

static void out(const char *s) {
  macjr_tty_write(s_tty, s, strlen(s));
}

/* The firmware frees the unit and the calibrations when the program ends. */
static esp_err_t adc_setup(void) {
  adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
  esp_err_t err = adc_oneshot_new_unit(&unit, &s_adc);
  for (int i = 0; i < INPUTS && err == ESP_OK; i++) {
    adc_oneshot_chan_cfg_t chan = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    err = adc_oneshot_config_channel(s_adc, s_inputs[i].channel, &chan);
    adc_cali_curve_fitting_config_t cali = {
      .unit_id = ADC_UNIT_1,
      .chan = s_inputs[i].channel,
      .atten = ADC_ATTEN_DB_12,
      .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali, &s_cali[i]) != ESP_OK) {
      s_cali[i] = NULL;
    }
  }
  return err;
}

static void show(int i) {
  char value[32], buf[96];
  int raw, mv;
  esp_err_t err = adc_oneshot_read(s_adc, s_inputs[i].channel, &raw);
  if (err != ESP_OK) {
    snprintf(value, sizeof(value), "%s", esp_err_to_name(err));
  } else if (s_cali[i] && adc_cali_raw_to_voltage(s_cali[i], raw, &mv) == ESP_OK) {
    snprintf(value, sizeof(value), "%4d  %4d mV", raw, mv);
  } else {
    snprintf(value, sizeof(value), "%4d", raw);
  }
  snprintf(buf, sizeof(buf), "\x1b[%d;1H\x1b[0;97m %s  \x1b[93m%s\x1b[0m\x1b[K", 3 + 2 * i, s_inputs[i].name, value);
  out(buf);
}

/* Wait up to POLL_MS for a key: its code, or -1. */
static int poll_key(int fd) {
  fd_set keys;
  FD_ZERO(&keys);
  FD_SET(fd, &keys);
  struct timeval timeout = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
  unsigned char key;
  return select(fd + 1, &keys, NULL, NULL, &timeout) > 0 && read(fd, &key, 1) == 1 ? key : -1;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  s_tty = tty;
  esp_err_t err = adc_setup();
  if (err != ESP_OK) { /* something else has ADC1, e.g. the USB microphone */
    printf("jack_viewer: ADC: %s\n", esp_err_to_name(err));
    return 1;
  }
  int fd = open(KBD_DEV_PATH, O_RDONLY);
  if (fd < 0) {
    printf("jack_viewer: no keyboard\n");
    return 1;
  }
  char foot[40];
  out("\x1b[?25l\x1b[0m\x1b[2J");
  macjr_tty_header(tty, "Jack viewer");
  snprintf(foot, sizeof(foot), "\x1b[%d;1H\x1b[90m Cx: exit\x1b[0m", macjr_tty_rows(tty));
  out(foot);
  do {
    for (int i = 0; i < INPUTS; i++) {
      show(i);
    }
    macjr_display_flush(tty);
  } while (poll_key(fd) != SYS_KEY_ESC);
  close(fd);
  out("\x1b[0m\x1b[2J\x1b[H\x1b[?25h");
  return 0;
}
