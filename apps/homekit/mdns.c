/*
 * A small mDNS responder (RFC 6762, DNS-SD RFC 6763) for HomeKit, in place
 * of the SDK's esp_hap_mdns.c, which needs ESP-IDF's mdns component inside
 * the firmware. Just what HAP needs: one host name and one service, IPv4.
 *
 *   <host>.local                   A    the board's address
 *   _hap._tcp.local                PTR  <name>._hap._tcp.local
 *   <name>._hap._tcp.local         SRV  port, <host>.local
 *                                  TXT  c#, id, sf, ... (the SDK's records)
 *   _services._dns-sd._udp.local   PTR  _hap._tcp.local (for browsers)
 *
 * A query for any of these names gets all the records in one answer, sent
 * to the group (or straight back to a one-shot querier: source port not
 * 5353). The records are announced when the service starts and whenever
 * the SDK changes them (twice, a second apart), and withdrawn (TTL 0) when
 * it stops. No probing for name conflicts: the names carry the board's
 * MAC (homekit.c), so another board doesn't share them.
 *
 * One task reads the socket (a select() of POLL_MS slices, so it sees a
 * stop); the SDK's calls change the records under a mutex.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>

#include "esp_hap_mdns.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "homekit.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "net.h"

static const char *TAG = "mdns";

#define MDNS_PORT      5353
#define MDNS_GROUP     "224.0.0.251"
#define TTL_HOST       120  /* A: RFC 6762 10 */
#define TTL_SERVICE    4500 /* PTR, SRV, TXT */
#define POLL_MS        200
#define ANNOUNCE_GAP_MS 1000
#define PKT_MAX        1024
#define NAME_MAX_      64
#define TXT_MAX        256
#define TASK_STACK     4096

#define TYPE_A    1
#define TYPE_PTR  12
#define TYPE_TXT  16
#define TYPE_SRV  33
#define TYPE_ANY  255
#define CLASS_IN  1
#define CLASS_FLUSH 0x8000 /* cache-flush bit: unique records (A, SRV, TXT) */

static SemaphoreHandle_t s_lock;
static volatile bool s_run;
static TaskHandle_t s_task;
static int s_sock = -1;

static char s_host[NAME_MAX_];    /* "macjr-a1b2c3" (without .local) */
static bool s_serv;               /* a service is published */
static char s_inst[NAME_MAX_];    /* the instance name: "MacJr A1B2C3" */
static char s_type[32], s_proto[32]; /* "_hap", "_tcp" */
static uint16_t s_port;
static uint8_t s_txt[TXT_MAX];    /* TXT rdata: length-prefixed strings */
static size_t s_txt_len;
static int s_announce;            /* announcements still to send */
static int64_t s_next_announce;   /* ms */

/* ---- packets ------------------------------------------------------------ */

typedef struct {
  uint8_t b[PKT_MAX];
  size_t n;
  bool full;
} pkt_t;

static void put(pkt_t *p, const void *d, size_t len) {
  if (p->n + len > sizeof(p->b)) {
    p->full = true;
    return;
  }
  memcpy(p->b + p->n, d, len);
  p->n += len;
}

static void put16(pkt_t *p, uint16_t v) {
  uint8_t b[2] = {v >> 8, v & 0xff};
  put(p, b, 2);
}

static void put32(pkt_t *p, uint32_t v) {
  uint8_t b[4] = {v >> 24, v >> 16, v >> 8, v};
  put(p, b, 4);
}

/* A name from its labels, each one a string (it may hold dots: an
 * instance name is one label). NULL ends the list. */
static void put_name(pkt_t *p, const char *const *labels) {
  for (; *labels; labels++) {
    size_t len = strlen(*labels);
    uint8_t l = len > 63 ? 63 : (uint8_t)len;
    put(p, &l, 1);
    put(p, *labels, l);
  }
  put(p, "", 1);
}

/* A record's head: name, type, class, TTL; then its data, whose length
 * goes in front of it (rr_end()). */
static size_t rr_begin(pkt_t *p, const char *const *name, uint16_t type, bool unique, uint32_t ttl) {
  put_name(p, name);
  put16(p, type);
  put16(p, CLASS_IN | (unique ? CLASS_FLUSH : 0));
  put32(p, ttl);
  size_t at = p->n;
  put16(p, 0); /* rdlength, filled in by rr_end() */
  return at;
}

static void rr_end(pkt_t *p, size_t at) {
  if (p->full) {
    return;
  }
  size_t len = p->n - at - 2;
  p->b[at] = len >> 8;
  p->b[at + 1] = len & 0xff;
}

/* The answer with every record (`goodbye`: all with TTL 0). Under s_lock. */
static void build_answer(pkt_t *p, uint32_t ip, bool goodbye) {
  memset(p, 0, sizeof(*p));
  uint8_t head[12] = {0, 0, 0x84, 0}; /* id 0, response, authoritative */
  int n = 1 + (s_serv ? 4 : 0);
  head[7] = n; /* answers */
  put(p, head, sizeof(head));
  uint32_t th = goodbye ? 0 : TTL_HOST, ts = goodbye ? 0 : TTL_SERVICE;

  const char *host[] = {s_host, "local", NULL};
  size_t at = rr_begin(p, host, TYPE_A, true, th);
  put(p, &ip, 4); /* network order already */
  rr_end(p, at);
  if (!s_serv) {
    return;
  }
  const char *svc[] = {s_type, s_proto, "local", NULL};
  const char *inst[] = {s_inst, s_type, s_proto, "local", NULL};
  const char *meta[] = {"_services", "_dns-sd", "_udp", "local", NULL};

  at = rr_begin(p, svc, TYPE_PTR, false, ts);
  put_name(p, inst);
  rr_end(p, at);

  at = rr_begin(p, inst, TYPE_SRV, true, ts);
  put16(p, 0); /* priority */
  put16(p, 0); /* weight */
  put16(p, s_port);
  put_name(p, host);
  rr_end(p, at);

  at = rr_begin(p, inst, TYPE_TXT, true, ts);
  if (s_txt_len) {
    put(p, s_txt, s_txt_len);
  } else {
    put(p, "", 1); /* an empty TXT is one zero-length string */
  }
  rr_end(p, at);

  at = rr_begin(p, meta, TYPE_PTR, false, ts);
  put_name(p, svc);
  rr_end(p, at);
}

/* The name at `off` in `msg` as "a.b.c" (lower case), following
 * compression pointers. The offset after it in the message, or 0 if it
 * is broken. */
static size_t read_name(const uint8_t *msg, size_t len, size_t off, char *out, size_t max) {
  size_t o = 0, next = 0;
  int jumps = 0;
  while (off < len) {
    uint8_t l = msg[off];
    if (l == 0) {
      out[o] = '\0';
      return next ? next : off + 1;
    }
    if ((l & 0xc0) == 0xc0) {
      if (off + 1 >= len || ++jumps > 8) {
        return 0;
      }
      if (!next) {
        next = off + 2;
      }
      off = ((l & 0x3f) << 8) | msg[off + 1];
      continue;
    }
    if (off + 1 + l > len || o + l + 2 > max) {
      return 0;
    }
    if (o) {
      out[o++] = '.';
    }
    for (int i = 0; i < l; i++) {
      char c = (char)msg[off + 1 + i];
      out[o++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    off += 1 + l;
  }
  return 0;
}

/* `a` and the labels of `labels` the same name, ignoring case. */
static bool name_is(const char *a, const char *const *labels) {
  char full[160];
  size_t o = 0;
  for (; *labels && o < sizeof(full) - 1; labels++) {
    if (o) {
      full[o++] = '.';
    }
    for (const char *c = *labels; *c && o < sizeof(full) - 1; c++) {
      full[o++] = (*c >= 'A' && *c <= 'Z') ? (char)(*c + 32) : *c;
    }
  }
  full[o] = '\0';
  return strcmp(a, full) == 0;
}

/* True if the query in `msg` asks for a name of ours. Under s_lock. */
static bool asks_for_us(const uint8_t *msg, size_t len) {
  if (len < 12 || (msg[2] & 0x80)) { /* too short, or a response */
    return false;
  }
  int qd = (msg[4] << 8) | msg[5];
  size_t off = 12;
  const char *host[] = {s_host, "local", NULL};
  const char *svc[] = {s_type, s_proto, "local", NULL};
  const char *inst[] = {s_inst, s_type, s_proto, "local", NULL};
  const char *meta[] = {"_services", "_dns-sd", "_udp", "local", NULL};
  for (int q = 0; q < qd; q++) {
    char name[160];
    off = read_name(msg, len, off, name, sizeof(name));
    if (!off || off + 4 > len) {
      return false;
    }
    uint16_t type = (msg[off] << 8) | msg[off + 1];
    off += 4;
    if (name_is(name, host) && (type == TYPE_A || type == TYPE_ANY)) {
      return true;
    }
    if (s_serv && (name_is(name, svc) || name_is(name, inst) || name_is(name, meta))) {
      return true;
    }
  }
  return false;
}

/* ---- the task ------------------------------------------------------------ */

static uint32_t my_ip(void) {
  char ip[16];
  if (!net_wifi_status(NULL, ip)) {
    return 0;
  }
  return inet_addr(ip);
}

static void send_to(const pkt_t *p, const struct sockaddr_in *to) {
  if (p->full) {
    ESP_LOGW(TAG, "answer too long");
    return;
  }
  sendto(s_sock, p->b, p->n, 0, (const struct sockaddr *)to, sizeof(*to));
}

static void send_group(const pkt_t *p) {
  struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(MDNS_PORT)};
  to.sin_addr.s_addr = inet_addr(MDNS_GROUP);
  send_to(p, &to);
}

static void mdns_task(void *arg) {
  static uint8_t rx[PKT_MAX];
  static pkt_t tx;
  while (s_run) {
    fd_set r;
    FD_ZERO(&r);
    FD_SET(s_sock, &r);
    struct timeval tv = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
    int n = select(s_sock + 1, &r, NULL, NULL, &tv);
    uint32_t ip = my_ip();
    if (n > 0 && FD_ISSET(s_sock, &r)) {
      struct sockaddr_in from;
      socklen_t fl = sizeof(from);
      int len = recvfrom(s_sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fl);
      if (len > 0 && ip) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool ours = asks_for_us(rx, (size_t)len);
        if (ours) {
          build_answer(&tx, ip, false);
        }
        xSemaphoreGive(s_lock);
        if (ours) {
          if (ntohs(from.sin_port) != MDNS_PORT) {
            /* a one-shot (legacy) query: back to it, with its id */
            tx.b[0] = rx[0];
            tx.b[1] = rx[1];
            send_to(&tx, &from);
          } else {
            send_group(&tx);
          }
        }
      }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t now = sys_millis();
    bool announce = ip && s_announce > 0 && now >= s_next_announce;
    if (announce) {
      s_announce--;
      s_next_announce = now + ANNOUNCE_GAP_MS;
      build_answer(&tx, ip, false);
    }
    xSemaphoreGive(s_lock);
    if (announce) {
      send_group(&tx);
    }
  }
  s_task = NULL;
  vTaskDeleteWithCaps(NULL);
}

/* Announce the records again, soon. Under s_lock. */
static void reannounce(void) {
  s_announce = 2;
  s_next_announce = 0;
}

/* Say the records are gone (TTL 0). */
static void goodbye(void) {
  static pkt_t tx;
  uint32_t ip = my_ip();
  if (!ip || s_sock < 0) {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  build_answer(&tx, ip, true);
  xSemaphoreGive(s_lock);
  send_group(&tx);
}

/* ---- the SDK's calls (esp_hap_mdns.h) --------------------------------- */

int hap_mdns_init(void) {
  if (s_run) {
    return 0;
  }
  if (!s_lock) {
    s_lock = xSemaphoreCreateMutex();
  }
  homekit_host_name(s_host, sizeof(s_host));
  s_sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (s_sock < 0) {
    ESP_LOGE(TAG, "socket failed");
    return -1;
  }
  int one = 1;
  setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(MDNS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
  struct ip_mreq mreq = {0};
  mreq.imr_multiaddr.s_addr = inet_addr(MDNS_GROUP);
  mreq.imr_interface.s_addr = my_ip();
  uint8_t ttl = 255;
  if (bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      setsockopt(s_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
    ESP_LOGE(TAG, "can't listen on %s:%d", MDNS_GROUP, MDNS_PORT);
    close(s_sock);
    s_sock = -1;
    return -1;
  }
  setsockopt(s_sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
  s_run = true;
  /* its stack in PSRAM: this task never writes flash (which needs an
   * internal one), and internal RAM is short with Wi-Fi up */
  if (xTaskCreatePinnedToCoreWithCaps(mdns_task, "mdns", TASK_STACK, NULL, 2, &s_task, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    s_run = false;
    close(s_sock);
    s_sock = -1;
    return -1;
  }
  ESP_LOGI(TAG, "responder up: %s.local", s_host);
  return 0;
}

int hap_mdns_deinit(void) {
  if (!s_run) {
    return 0;
  }
  goodbye();
  s_run = false;
  for (int i = 0; s_task && i < 50; i++) { /* it sees the flag within POLL_MS */
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  close(s_sock);
  s_sock = -1;
  s_serv = false;
  return 0;
}

/* TXT records as TXT rdata: "key=value" strings, each after its length. */
static void set_txt(mdns_txt_item_t *txt, size_t n) {
  s_txt_len = 0;
  for (size_t i = 0; i < n; i++) {
    char item[TXT_MAX];
    int l = snprintf(item, sizeof(item), "%s=%s", txt[i].key, txt[i].value ? txt[i].value : "");
    if (l <= 0 || l > 255 || s_txt_len + 1 + (size_t)l > sizeof(s_txt)) {
      ESP_LOGW(TAG, "TXT record %s left out", txt[i].key);
      continue;
    }
    s_txt[s_txt_len++] = (uint8_t)l;
    memcpy(s_txt + s_txt_len, item, (size_t)l);
    s_txt_len += (size_t)l;
  }
}

int hap_mdns_serv_start(hap_mdns_handle_t *handle, const char *name, const char *type, const char *protocol, int port,
                        mdns_txt_item_t *txt_records, size_t num_txt) {
  if (!s_run && hap_mdns_init() != 0) {
    return -1;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  snprintf(s_inst, sizeof(s_inst), "%s", name);
  snprintf(s_type, sizeof(s_type), "%s", type);
  snprintf(s_proto, sizeof(s_proto), "%s", protocol);
  s_port = (uint16_t)port;
  set_txt(txt_records, num_txt);
  s_serv = true;
  reannounce();
  xSemaphoreGive(s_lock);
  snprintf(handle->type, sizeof(handle->type), "%s", type);
  snprintf(handle->proto, sizeof(handle->proto), "%s", protocol);
  ESP_LOGI(TAG, "%s.%s.%s.local on port %d", name, type, protocol, port);
  return 0;
}

int hap_mdns_serv_update_txt(hap_mdns_handle_t *handle, mdns_txt_item_t *txt_records, size_t num_txt) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
  set_txt(txt_records, num_txt);
  reannounce();
  xSemaphoreGive(s_lock);
  return 0;
}

int hap_mdns_serv_name_change(hap_mdns_handle_t *handle, const char *instance_name) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
  snprintf(s_inst, sizeof(s_inst), "%s", instance_name);
  reannounce();
  xSemaphoreGive(s_lock);
  return 0;
}

int hap_mdns_serv_stop(hap_mdns_handle_t *handle) {
  goodbye();
  xSemaphoreTake(s_lock, portMAX_DELAY);
  s_serv = false;
  xSemaphoreGive(s_lock);
  return 0;
}
