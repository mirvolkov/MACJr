#ifndef MACJR_NET_H
#define MACJR_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi.h" /* ESP_ERR_WIFI_* */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Wi-Fi station. The radio, the TCP/IP stack and NVS (where the PHY keeps
 * its calibration) are brought up by the first call that needs them, so
 * the firmware pays nothing for Wi-Fi until a program uses it. Wi-Fi then
 * stays on, connected or not, until power off. Calls are thread-safe and
 * block; the Wi-Fi tasks run on CPU0.
 *
 * Connecting doesn't set the clock: net_ntp_sync() does, once, when a
 * program asks (the NTPDATE program), and the battery-backed DS1302 too,
 * which sets the clock at the next boot.
 * The time zone is the TZ environment variable.
 *
 * Credentials are not stored here: Wi-Fi keeps its configuration in RAM
 * only, and saving a network is up to the caller (the WIFI program keeps
 * NET_DB_KEY_SSID / NET_DB_KEY_PASS in the db).
 */
#define NET_SSID_MAX 32 /* bytes, without the terminator */
#define NET_PASS_MAX 64

#define NET_NTP_SERVER "pool.ntp.org"

#define NET_DB_KEY_SSID "wifi.ssid"
#define NET_DB_KEY_PASS "wifi.pass"

typedef struct {
  char ssid[NET_SSID_MAX + 1];
  int8_t rssi; /* dBm */
  bool open;   /* no password needed */
} net_ap_t;

/* Scan all channels (takes a couple of seconds) and fill `aps` with up to
 * `max` networks, strongest first, one entry per name; hidden networks
 * are left out. The number of entries, or -1 on failure. */
int net_wifi_scan(net_ap_t *aps, int max);

/* Connect to `ssid` with `pass` ("" for an open network), dropping the
 * current connection first, and wait up to `timeout_ms` for an IP
 * address. ESP_OK once there is one; ESP_ERR_WIFI_PASSWORD when the
 * network refused the password, ESP_ERR_WIFI_SSID when it wasn't found,
 * ESP_ERR_TIMEOUT, or another error. */
esp_err_t net_wifi_connect(const char *ssid, const char *pass, uint32_t timeout_ms);

/* Drop the connection, if any. */
void net_wifi_disconnect(void);

/* Stop Wi-Fi and free its buffers; a later connect brings it back up. */
void net_wifi_down(void);

/* True while connected with an IP address; then the network's name goes
 * to `ssid` (NET_SSID_MAX + 1 bytes) and the address, as text, to `ip`
 * (16 bytes). Either may be NULL. */
void net_wifi_mac(uint8_t mac[6]);

bool net_wifi_status(char *ssid, char *ip);
/* True while connected (as net_wifi_status()); then the signal of the
 * network, in dBm, to `*rssi`. Doesn't bring Wi-Fi up. */
bool net_wifi_rssi(int8_t *rssi);

/* Set the system clock from the NTP server `server` (NULL or "":
 * NET_NTP_SERVER), waiting up to `timeout_ms` for its answer. Needs a
 * connection. Then sets the DS1302 from it, which takes up to a second
 * more and fails silently (a log line). ESP_OK once set; ESP_ERR_INVALID_STATE when not connected,
 * ESP_ERR_TIMEOUT when no answer came, or another error. */
esp_err_t net_ntp_sync(const char *server, uint32_t timeout_ms);

/*
 * Passive 802.11 monitor (for the pentest program). The radio listens on
 * one channel in promiscuous mode and the firmware queues every management
 * and data frame it hears; the program reads them with net_sniff_read().
 * Nothing is ever transmitted -- this only listens. Capture can't run
 * while connected: net_sniff_start() drops any connection and takes the
 * channel over, and scanning/connecting must wait until net_sniff_stop().
 * One capture at a time; read from a single task (a kill between reads is
 * safe). A program that captures should net_sniff_stop() in an atexit()
 * handler, so a kill turns the radio back off.
 */
#define NET_SNIFF_MAX_FRAME 512 /* bytes kept of a frame; a longer one is truncated (its full length is still reported) */

typedef struct {
  int8_t rssi;       /* dBm the frame was heard at */
  uint8_t channel;   /* channel it was heard on */
  uint16_t len;      /* its full length including FCS (may exceed the bytes returned) */
  uint32_t sec, usec;/* when it was captured (gettimeofday) */
} net_frame_meta_t;

/* Start capturing on `channel` (1..14). ESP_ERR_INVALID_ARG (bad channel),
 * ESP_ERR_INVALID_STATE (already capturing), ESP_ERR_NO_MEM, or a radio
 * error. */
esp_err_t net_sniff_start(uint8_t channel);

/* Move capture to `channel` (1..14): for hopping. ESP_ERR_INVALID_STATE if
 * not capturing. */
esp_err_t net_sniff_set_channel(uint8_t channel);

/* The next captured frame: up to `max` of its bytes into `buf`, its
 * metadata into `*meta` (may be NULL). Waits up to `timeout_ms` for one.
 * The bytes returned (>= 0; meta->len is the full length), 0 on a timeout,
 * -1 if not capturing. */
int net_sniff_read(void *buf, int max, net_frame_meta_t *meta, uint32_t timeout_ms);

/* Stop capturing, turn the radio's monitor mode off and free the queue.
 * Safe when not capturing. */
void net_sniff_stop(void);

#ifdef __cplusplus
}
#endif

#endif
