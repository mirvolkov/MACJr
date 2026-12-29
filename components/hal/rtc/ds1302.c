/*
 * DS1302 clock HAL (ds1302.h). Every transfer is a command byte and then
 * data, least significant bit first, while CE is high. The chip takes a bit
 * on the rising edge of CLK and gives one on the falling edge. The clock
 * registers are read and written in one burst, which the chip does on a
 * copy, so a second ticking over in between can't tear the time.
 */
#include "ds1302.h"

#include <stdbool.h>
#include <stdint.h>
#include <sys/time.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/gpio_ll.h"

#define DS1302_CLK GPIO_NUM_48
#define DS1302_DAT GPIO_NUM_38
#define DS1302_CE  GPIO_NUM_39

#define HALF_US 1 /* half a CLK period: the datasheet's limit at 2 V */
#define CE_US   4 /* CE to CLK, and CE low between transfers */

/* The dev board's RGB LED (a WS2812), see led_off(). */
#define LED_BITS     24
#define LED_HIGH_NS  300 /* a 0 bit: a short pulse */
#define LED_LOW_NS   900
#define LED_LATCH_US 300 /* low for this long ends a frame */

#define CMD_WRITE_PROTECT 0x8E
#define CMD_CHARGER       0x90
#define CMD_BURST_WRITE   0xBE
#define CMD_BURST_READ    0xBF

/* The clock burst, in the chip's order; all but the last are BCD. */
enum { R_SEC, R_MIN, R_HOUR, R_DAY, R_MONTH, R_WDAY, R_YEAR, R_PROTECT, R_COUNT };

#define SEC_HALT 0x80 /* oscillator stopped: set when the chip first powers up */
#define HOUR_12  0x80 /* 12-hour mode, which we never write */

#define TIME_MIN 1767225600 /* 2026-01-01: an earlier time was never set by us */
#define TIME_END 4102444800 /* 2100-01-01 */

static const char *TAG = "ds1302";

static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;

static void put_byte(uint8_t b) {
  for (int i = 0; i < 8; i++) {
    gpio_set_level(DS1302_CLK, 0);
    gpio_set_level(DS1302_DAT, (b >> i) & 1);
    esp_rom_delay_us(HALF_US);
    gpio_set_level(DS1302_CLK, 1);
    esp_rom_delay_us(HALF_US);
  }
}

static uint8_t get_byte(void) {
  uint8_t b = 0;
  for (int i = 0; i < 8; i++) {
    gpio_set_level(DS1302_CLK, 0);
    esp_rom_delay_us(HALF_US);
    b |= gpio_get_level(DS1302_DAT) << i;
    gpio_set_level(DS1302_CLK, 1);
    esp_rom_delay_us(HALF_US);
  }
  return b;
}

static void begin(uint8_t cmd) {
  gpio_set_level(DS1302_CLK, 0);
  gpio_set_direction(DS1302_DAT, GPIO_MODE_OUTPUT);
  gpio_set_level(DS1302_CE, 1);
  esp_rom_delay_us(CE_US);
  put_byte(cmd);
}

static void end(void) {
  gpio_set_level(DS1302_CE, 0);
  gpio_set_level(DS1302_CLK, 0);
  gpio_set_direction(DS1302_DAT, GPIO_MODE_INPUT);
  esp_rom_delay_us(CE_US);
}

static void write_reg(uint8_t cmd, uint8_t value) {
  begin(cmd);
  put_byte(value);
  end();
}

static void read_clock(uint8_t r[R_COUNT]) {
  begin(CMD_BURST_READ);
  gpio_set_direction(DS1302_DAT, GPIO_MODE_INPUT); /* CLK is still high: the chip drives from its fall */
  for (int i = 0; i < R_COUNT; i++) {
    r[i] = get_byte();
  }
  end();
}

static void write_clock(const uint8_t r[R_COUNT]) {
  begin(CMD_BURST_WRITE);
  for (int i = 0; i < R_COUNT; i++) { /* it takes all eight or nothing */
    put_byte(r[i]);
  }
  end();
}

/* One all-zero (black) WS2812 frame on `pin`. In IRAM with interrupts off:
 * a pulse made longer would be a 1. Takes about 30 us. */
static void IRAM_ATTR led_black(gpio_num_t pin) {
  static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  const uint32_t mhz = esp_rom_get_cpu_ticks_per_us();
  const uint32_t high = LED_HIGH_NS * mhz / 1000, low = LED_LOW_NS * mhz / 1000;
  portENTER_CRITICAL(&mux);
  for (int i = 0; i < LED_BITS; i++) {
    uint32_t t = esp_cpu_get_cycle_count();
    gpio_ll_set_level(&GPIO, pin, 1);
    while (esp_cpu_get_cycle_count() - t < high) {
    }
    gpio_ll_set_level(&GPIO, pin, 0);
    t = esp_cpu_get_cycle_count();
    while (esp_cpu_get_cycle_count() - t < low) {
    }
  }
  portEXIT_CRITICAL(&mux);
}

/* ESP32-S3 dev boards have an RGB LED on GPIO 48 or 38 (by revision), our
 * CLK or DAT: it takes a transfer for a colour and keeps it. Turn it off
 * again; the chip doesn't listen while CE is low, and leaves DAT alone. */
static void led_off(void) {
  gpio_set_level(DS1302_DAT, 0);
  gpio_set_direction(DS1302_DAT, GPIO_MODE_OUTPUT);
  esp_rom_delay_us(LED_LATCH_US); /* end what the transfer looked like */
  led_black(DS1302_CLK);
  led_black(DS1302_DAT);
  esp_rom_delay_us(LED_LATCH_US);
  gpio_set_direction(DS1302_DAT, GPIO_MODE_INPUT);
}

static uint8_t to_bcd(int v) {
  return (uint8_t)(v / 10 << 4 | v % 10);
}

/* BCD to `*v`; false unless it is BCD within lo..hi. */
static bool from_bcd(uint8_t b, int lo, int hi, int *v) {
  *v = (b >> 4) * 10 + (b & 15);
  return (b >> 4) < 10 && (b & 15) < 10 && *v >= lo && *v <= hi;
}

/* UTC date and time to seconds since 1970, for 2000-2099 (every fourth
 * year is a leap year there); the libc has mktime() only, for local time. */
static time_t utc_seconds(int year, int month, int day, int hour, int min, int sec) {
  static const uint16_t before[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  int y = year - 2000;
  int days = 10957 + y * 365 + (y + 3) / 4 + before[month - 1] + day - 1;
  if (month > 2 && y % 4 == 0) {
    days++;
  }
  return (time_t)days * 86400 + hour * 3600 + min * 60 + sec;
}

static esp_err_t decode(const uint8_t r[R_COUNT], time_t *t) {
  int sec, min, hour, day, month, wday, year;
  if (!from_bcd(r[R_SEC] & ~SEC_HALT, 0, 59, &sec) || !from_bcd(r[R_MIN], 0, 59, &min) ||
      !from_bcd(r[R_DAY], 1, 31, &day) || !from_bcd(r[R_MONTH], 1, 12, &month) ||
      !from_bcd(r[R_WDAY], 1, 7, &wday) || !from_bcd(r[R_YEAR], 0, 99, &year)) {
    return ESP_ERR_INVALID_RESPONSE; /* a dead line reads all 00 or all ff */
  }
  if (r[R_SEC] & SEC_HALT || r[R_HOUR] & HOUR_12) {
    return ESP_ERR_INVALID_STATE;
  }
  if (!from_bcd(r[R_HOUR], 0, 23, &hour)) {
    return ESP_ERR_INVALID_RESPONSE;
  }
  time_t v = utc_seconds(2000 + year, month, day, hour, min, sec);
  if (v < TIME_MIN) {
    return ESP_ERR_INVALID_STATE;
  }
  *t = v;
  return ESP_OK;
}

esp_err_t ds1302_init(void) {
  if (s_lock) {
    return ESP_OK;
  }
  gpio_set_level(DS1302_CE, 0); /* before it is an output: no stray transfer */
  gpio_set_level(DS1302_CLK, 0);
  gpio_config_t out = {
    .pin_bit_mask = 1ULL << DS1302_CE | 1ULL << DS1302_CLK,
    .mode = GPIO_MODE_OUTPUT,
  };
  gpio_config_t dat = {
    .pin_bit_mask = 1ULL << DS1302_DAT,
    .mode = GPIO_MODE_INPUT,
    .pull_down_en = GPIO_PULLDOWN_ENABLE, /* without a chip it reads 0, which is no date */
  };
  esp_err_t err = gpio_config(&out);
  if (err == ESP_OK) {
    err = gpio_config(&dat);
  }
  if (err == ESP_OK) {
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
  }
  return err;
}

esp_err_t ds1302_get(time_t *t) {
  if (!t) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_lock) {
    return ESP_ERR_NOT_ALLOWED;
  }
  uint8_t r[R_COUNT];
  xSemaphoreTake(s_lock, portMAX_DELAY);
  read_clock(r);
  led_off();
  xSemaphoreGive(s_lock);
  esp_err_t err = decode(r, t);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "no time: registers %02x %02x %02x %02x %02x %02x %02x %02x", r[0], r[1], r[2], r[3], r[4], r[5],
             r[6], r[7]);
  }
  return err;
}

esp_err_t ds1302_set(time_t t) {
  if (t < TIME_MIN || t >= TIME_END) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_lock) {
    return ESP_ERR_NOT_ALLOWED;
  }
  struct tm tm;
  gmtime_r(&t, &tm);
  const uint8_t r[R_COUNT] = {
    [R_SEC] = to_bcd(tm.tm_sec), /* SEC_HALT clear: it runs */
    [R_MIN] = to_bcd(tm.tm_min),
    [R_HOUR] = to_bcd(tm.tm_hour),
    [R_DAY] = to_bcd(tm.tm_mday),
    [R_MONTH] = to_bcd(tm.tm_mon + 1),
    [R_WDAY] = (uint8_t)(tm.tm_wday + 1),
    [R_YEAR] = to_bcd(tm.tm_year - 100),
    [R_PROTECT] = 0,
  };
  uint8_t back[R_COUNT];
  xSemaphoreTake(s_lock, portMAX_DELAY);
  write_reg(CMD_WRITE_PROTECT, 0);
  write_clock(r); /* writing the seconds restarts the current one */
  write_reg(CMD_CHARGER, 0);
  read_clock(back);
  led_off();
  xSemaphoreGive(s_lock);
  time_t got;
  esp_err_t err = decode(back, &got);
  if (err != ESP_OK || got < t || got > t + 1) {
    return ESP_ERR_INVALID_RESPONSE;
  }
  return ESP_OK;
}

esp_err_t ds1302_to_system(void) {
  time_t t;
  esp_err_t err = ds1302_get(&t);
  if (err != ESP_OK) {
    return err;
  }
  /* somewhere within that second: the middle is at most half of one off */
  struct timeval tv = {.tv_sec = t, .tv_usec = 500000};
  if (settimeofday(&tv, NULL) != 0) {
    return ESP_FAIL;
  }
  ESP_LOGI(TAG, "system clock set: %lld", (long long)t);
  return ESP_OK;
}

esp_err_t ds1302_from_system(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  vTaskDelay(pdMS_TO_TICKS((1000000 - tv.tv_usec) / 1000));
  gettimeofday(&tv, NULL);
  esp_err_t err = ds1302_set(tv.tv_sec + (tv.tv_usec >= 500000)); /* the delay may end a tick early */
  if (err == ESP_OK) {
    ESP_LOGI(TAG, "set from the system clock");
  } else {
    ESP_LOGW(TAG, "not set: %s", esp_err_to_name(err));
  }
  return err;
}
