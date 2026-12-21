/*
 * NTPDATE.ELF -- set the system clock over NTP, once, as Unix ntpdate.
 * Needs Wi-Fi (F + БП, or the WIFI program); the firmware no longer sets
 * the clock by itself when it connects.
 *
 *   ntpdate [-w] [server]
 *
 * server  the NTP server (default pool.ntp.org, NET_NTP_SERVER)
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

#define SYNC_MS 10000 /* how long to wait for the server's answer */

static void print_time(const char *label, time_t t) {
  struct tm *tm = localtime(&t);
  printf("%s%04d-%02d-%02d %02d:%02d:%02d\n", label, tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour,
         tm->tm_min, tm->tm_sec);
}

static int run(const char *server) {
  if (!net_wifi_status(NULL, NULL)) {
    printf("ntpdate: no Wi-Fi (F+\x81\x8f or WIFI)\n"); /* F+БП in CP866 */
    return 1;
  }
  printf("ntpdate: asking %s...\n", server);
  time_t before = time(NULL);
  int64_t t0 = esp_timer_get_time();
  esp_err_t err = net_ntp_sync(server, SYNC_MS);
  if (err != ESP_OK) {
    printf("ntpdate: %s\n", err == ESP_ERR_TIMEOUT ? "no answer" : esp_err_to_name(err));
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
  const char *server = NET_NTP_SERVER;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-w") == 0) {
      wait = true;
    } else if (argv[i][0] == '-') {
      printf("usage: ntpdate [-w] [server]\n");
      return 2;
    } else {
      server = argv[i];
    }
  }
  int status = run(server);
  if (wait) {
    printf("\x1b[90many key\x1b[0m");
    sys_getkey();
  }
  return status;
}
