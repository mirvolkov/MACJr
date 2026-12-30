/*
 * NTPDATE.ELF -- set the system clock over NTP, once, as Unix ntpdate.
 * Needs Wi-Fi (F + БП, or the WIFI program); the firmware no longer sets
 * the clock by itself when it connects.
 *
 *   ntpdate [-w] [server...]
 *
 * server  the NTP servers to ask, in turn, until one answers (default:
 *         the list in SERVERS below)
 * -w      wait for a key before exiting, so the result stays on the
 *         screen: what the navigator starts it with (MACJR_PARAMS);
 *         in sh it just prints and returns.
 *
 * Prints the time it set and how far the clock moved; exits 0 when the
 * clock was set, 1 otherwise.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "macjr.h"
#include "net.h"

MACJR_PARAMS("-w\tSet the clock");

/* How long to wait for each server's answer. The SNTP client itself waits
 * a random time of up to 5 s before it asks: keep this well above that. */
#define SYNC_MS 8000

static const char *const SERVERS[] = {
    NET_NTP_SERVER, "time.cloudflare.com", "time.google.com", "time.apple.com", "time.nist.gov",
};
#define SERVERS_N ((int)(sizeof(SERVERS) / sizeof(SERVERS[0])))

static void print_time(const char *label, time_t t) {
  struct tm *tm = localtime(&t);
  printf("%s%04d-%02d-%02d %02d:%02d:%02d\n", label, tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour,
         tm->tm_min, tm->tm_sec);
}

static int run(const char *const *servers, int n) {
  if (!net_wifi_status(NULL, NULL)) {
    printf("ntpdate: no Wi-Fi (F+\x81\x8f or WIFI)\n"); /* F+БП in CP866 */
    return 1;
  }
  time_t before = time(NULL);
  int64_t t0 = esp_timer_get_time();
  esp_err_t err = ESP_FAIL;
  for (int i = 0; i < n && err != ESP_OK; i++) {
    printf("asking %s...\n", servers[i]);
    err = net_ntp_sync(servers[i], SYNC_MS);
    if (err == ESP_ERR_INVALID_STATE) {
      printf("ntpdate: Wi-Fi is gone\n");
      return 1; /* no use asking the others */
    }
    if (err != ESP_OK) {
      printf("  %s\n", err == ESP_ERR_TIMEOUT ? "no answer" : esp_err_to_name(err));
    }
  }
  if (err != ESP_OK) {
    printf("ntpdate: clock not set\n");
    return 1;
  }
  time_t after = time(NULL);
  /* how far the clock moved: the change minus the time the query took */
  long long moved = (long long)(after - before) - (esp_timer_get_time() - t0) / 1000000;
  print_time("clock set: ", after);
  printf("moved by %lld s\n", moved);
  return 0;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
  (void)tty;
  bool wait = false;
  int n = 0; /* servers given, gathered at the start of argv */
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-w") == 0) {
      wait = true;
    } else if (argv[i][0] == '-') {
      printf("usage: ntpdate [-w] [server...]\n");
      return 2;
    } else {
      argv[n++] = argv[i]; /* n <= i: nothing unread is lost */
    }
  }
  int status = n ? run((const char *const *)argv, n) : run(SERVERS, SERVERS_N);
  if (wait) {
    printf("\x1b[90many key\x1b[0m");
    sys_getkey();
  }
  return status;
}
