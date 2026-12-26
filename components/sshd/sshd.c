/*
 * sshd: a small SSH-2 server (RFC 4253 transport, 4252 authentication,
 * 4254 connection), just what a terminal session needs, on the PSA crypto
 * API of the mbedTLS that comes with ESP-IDF.
 *
 *   key exchange   curve25519-sha256 (RFC 8731)
 *   host key       ecdsa-sha2-nistp256 (RFC 5656), kept in the db
 *   cipher         aes128-gcm@openssh.com, aes256-gcm@openssh.com
 *                  (RFC 5647: AEAD, so no MAC of its own)
 *   compression    none
 *   user auth      password
 *   channels       one "session": pty-req (the terminal's size), shell,
 *                  exec, window-change; env and the rest are declined
 *
 * Tasks: the listener accepts connections (MAX_SESSIONS at a time);
 * each connection has a session task of its own, on CPU0 with the Wi-Fi.
 * The session task does all the protocol work: it reads packets, turns
 * channel data into keys (keyboard_term_feed() to the session's key
 * source), and sends what the programs print as channel data. The
 * programs don't touch the socket: their tty is a stream tty whose sink
 * puts the terminal text into a stream buffer, and the session task sends
 * it as the client's window allows. A program that prints faster than
 * the client reads waits in the sink (at most SINK_GIVEUP_MS, and never
 * once it is being killed).
 *
 * The session's process is the shell, spawned by the kernel on the
 * session's tty, added as a remote terminal (exec_term_add()); everything
 * it starts inherits the tty and the keys. ^C from the client kills the
 * program in front (exec_term_interrupt()), never the shell. When the
 * shell ends the client gets its exit status and the channel closes; when
 * the client goes, the shell and its children are killed.
 *
 * Not done: rekeying (a client asks for it only after gigabytes), public
 * key authentication, more than one channel, port forwarding.
 */
#include "sshd.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>

#include "db.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "exec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "keyboard.h"
#include "psa/crypto.h"
#include "tty/tty.h"

static const char *TAG = "sshd";

#define SERVER_VERSION  "SSH-2.0-MacJr_sshd_0.1"
#define DB_KEY_HOSTKEY  "ssh.hostkey"
#define DB_KEY_USER     "ssh.user"
#define DB_KEY_PASS     "ssh.pass"

#define LISTEN_STACK    3072
#define SESSION_STACK   10240 /* ECDH and ECDSA in PSA want a few KB */
#define SESSION_PRIO    4
#define SESSION_CORE    0

#define RX_MAX          (16 * 1024 + 64) /* a packet from the client, at most */
#define TX_MAX          (4 * 1024 + 128) /* one we send */
#define CHAN_MAX_PACKET 4096             /* channel data in one packet, both ways */
#define CHAN_WINDOW     (32 * 1024)      /* what the client may send before we adjust */
#define OUT_BUF         (32 * 1024)      /* the programs' output, waiting for the client (PSRAM): a whole repaint fits */
#define SINK_GIVEUP_MS  3000             /* a program waits for the client this long at most */
#define POLL_MS         20               /* the session task's step */
#define MAX_SESSIONS    2                /* of the EXEC_MAX_REMOTE terminals: one is the USB port's */
#define ESC_IDLE_MS     60               /* a lone Esc counts after this much quiet */
#define AUTH_TIMEOUT_MS 60000
#define AUTH_TRIES      5

#define TTY_COLS_DEFAULT 80
#define TTY_ROWS_DEFAULT 24
#define TTY_COLS_MAX     160
#define TTY_ROWS_MAX     60

/* message numbers */
enum {
  MSG_DISCONNECT = 1, MSG_IGNORE = 2, MSG_UNIMPLEMENTED = 3, MSG_DEBUG = 4,
  MSG_SERVICE_REQUEST = 5, MSG_SERVICE_ACCEPT = 6,
  MSG_KEXINIT = 20, MSG_NEWKEYS = 21,
  MSG_KEX_ECDH_INIT = 30, MSG_KEX_ECDH_REPLY = 31,
  MSG_USERAUTH_REQUEST = 50, MSG_USERAUTH_FAILURE = 51, MSG_USERAUTH_SUCCESS = 52,
  MSG_GLOBAL_REQUEST = 80, MSG_REQUEST_FAILURE = 82,
  MSG_CHANNEL_OPEN = 90, MSG_CHANNEL_OPEN_CONFIRMATION = 91, MSG_CHANNEL_OPEN_FAILURE = 92,
  MSG_CHANNEL_WINDOW_ADJUST = 93, MSG_CHANNEL_DATA = 94, MSG_CHANNEL_EXTENDED_DATA = 95,
  MSG_CHANNEL_EOF = 96, MSG_CHANNEL_CLOSE = 97, MSG_CHANNEL_REQUEST = 98,
  MSG_CHANNEL_SUCCESS = 99, MSG_CHANNEL_FAILURE = 100,
};

#define DISCONNECT_PROTOCOL_ERROR    2
#define DISCONNECT_KEX_FAILED        3
#define DISCONNECT_BY_APPLICATION    11
#define DISCONNECT_TOO_MANY_CONNS    12
#define DISCONNECT_NO_AUTH           14

/* ---- server state -------------------------------------------------------- */

static volatile bool s_running;
static volatile int s_listen = -1;
static const char *s_shell; /* the program a session runs */
static psa_key_id_t s_hostkey;
static uint8_t s_hostkey_blob[128]; /* K_S: string "ecdsa-sha2-nistp256", string "nistp256", string Q */
static size_t s_hostkey_blob_len;
static int s_sessions;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* ---- buffers: SSH's wire types ------------------------------------------- */

typedef struct {
  uint8_t *p;
  size_t len, cap;
  bool bad; /* overflowed */
} wbuf_t;

static void w_bytes(wbuf_t *b, const void *d, size_t n) {
  if (b->bad || b->len + n > b->cap) {
    b->bad = true;
    return;
  }
  memcpy(b->p + b->len, d, n);
  b->len += n;
}

static void w_u8(wbuf_t *b, uint8_t v) {
  w_bytes(b, &v, 1);
}

static void w_u32(wbuf_t *b, uint32_t v) {
  uint8_t x[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
  w_bytes(b, x, 4);
}

static void w_str(wbuf_t *b, const void *d, size_t n) {
  w_u32(b, (uint32_t)n);
  w_bytes(b, d, n);
}

static void w_cstr(wbuf_t *b, const char *s) {
  w_str(b, s, strlen(s));
}

/* An unsigned big-endian number as an mpint: no leading zeros, and a zero
 * byte first if the top bit is set. */
static void w_mpint(wbuf_t *b, const uint8_t *d, size_t n) {
  while (n > 0 && d[0] == 0) {
    d++;
    n--;
  }
  bool pad = n > 0 && (d[0] & 0x80);
  w_u32(b, (uint32_t)(n + pad));
  if (pad) {
    w_u8(b, 0);
  }
  w_bytes(b, d, n);
}

typedef struct {
  const uint8_t *p;
  size_t len;
  bool bad;
} rbuf_t;

static uint8_t r_u8(rbuf_t *b) {
  if (b->bad || b->len < 1) {
    b->bad = true;
    return 0;
  }
  b->len--;
  return *b->p++;
}

static uint32_t r_u32(rbuf_t *b) {
  if (b->bad || b->len < 4) {
    b->bad = true;
    return 0;
  }
  uint32_t v = (uint32_t)b->p[0] << 24 | (uint32_t)b->p[1] << 16 | (uint32_t)b->p[2] << 8 | b->p[3];
  b->p += 4;
  b->len -= 4;
  return v;
}

static const uint8_t *r_str(rbuf_t *b, size_t *n) {
  uint32_t len = r_u32(b);
  if (b->bad || b->len < len) {
    b->bad = true;
    *n = 0;
    return (const uint8_t *)"";
  }
  const uint8_t *d = b->p;
  b->p += len;
  b->len -= len;
  *n = len;
  return d;
}

static bool str_is(const uint8_t *s, size_t n, const char *c) {
  return n == strlen(c) && memcmp(s, c, n) == 0;
}

/* Copy a string field into a C string, cut to `size` - 1. */
static void r_cstr(rbuf_t *b, char *out, size_t size) {
  size_t n;
  const uint8_t *s = r_str(b, &n);
  if (n >= size) {
    n = size - 1;
  }
  memcpy(out, s, n);
  out[n] = '\0';
}

/* ---- hashing ------------------------------------------------------------- */

static void h_str(psa_hash_operation_t *op, const void *d, size_t n) {
  uint8_t len[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
  psa_hash_update(op, len, 4);
  psa_hash_update(op, d, n);
}

static void h_mpint(psa_hash_operation_t *op, const uint8_t *d, size_t n) {
  uint8_t tmp[40];
  wbuf_t b = {.p = tmp, .cap = sizeof(tmp)};
  w_mpint(&b, d, n);
  psa_hash_update(op, tmp, b.len);
}

/* ---- a session ----------------------------------------------------------- */

typedef struct {
  psa_key_id_t key; /* AES-GCM, 0 before NEWKEYS */
  uint8_t iv[12];   /* 4 fixed bytes, then the 64-bit invocation counter */
  uint32_t seq;
} dir_t;

typedef struct {
  int sock;
  TaskHandle_t task; /* the session task */
  char peer[48];
  dir_t in, out;
  bool newkeys_out; /* NEWKEYS sent: the next keys are ours (out.key set) */
  psa_key_id_t next_in;
  uint8_t next_in_iv[12];

  /* raw bytes from the socket, and the packet taken out of them */
  uint8_t *rx;
  size_t rx_len;
  uint8_t *pkt;
  /* the packet being sent, and its encryption */
  uint8_t *tx, *txc;

  /* key exchange */
  char v_c[256];
  uint8_t *i_c, *i_s;
  size_t i_c_len, i_s_len;
  int key_len_in, key_len_out; /* AES key bytes: 16 or 32 */
  uint8_t session_id[32];
  bool kex_done;

  /* authentication */
  bool authed;
  int auth_tries;
  char user[32];

  /* the channel */
  bool chan_open, chan_closed_sent, eof_sent;
  uint32_t peer_chan, peer_window, peer_max;
  uint32_t local_window;
  int cols, rows, new_cols, new_rows;
  bool pty, resize;

  /* the shell's process and its tty */
  macjr_tty_t *tty;
  int src;
  bool term_added;
  kbd_term_t term;
  int64_t last_rx_us;
  int pid;          /* 0: not started */
  bool exited;
  StreamBufferHandle_t outbuf;
  volatile bool closing; /* the sink drops everything from now on */
} sess_t;

/* ---- socket I/O ---------------------------------------------------------- */

static bool send_all(sess_t *s, const void *d, size_t n) {
  const uint8_t *p = d;
  while (n > 0) {
    ssize_t k = send(s->sock, p, n, 0);
    if (k < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false; /* gone, or SO_SNDTIMEO: the client stopped reading */
    }
    p += k;
    n -= (size_t)k;
  }
  return true;
}

/* Wait up to `ms` for bytes and append them to s->rx. 1 got some, 0
 * none, -1 the connection is gone. */
static int fill(sess_t *s, int ms) {
  if (s->rx_len >= RX_MAX) {
    return -1; /* a packet bigger than we take */
  }
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s->sock, &set);
  struct timeval tv = {.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
  int r = select(s->sock + 1, &set, NULL, NULL, &tv);
  if (r < 0) {
    return errno == EINTR ? 0 : -1;
  }
  if (r == 0) {
    return 0;
  }
  ssize_t n = recv(s->sock, s->rx + s->rx_len, RX_MAX - s->rx_len, 0);
  if (n <= 0) {
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
  }
  s->rx_len += (size_t)n;
  s->last_rx_us = esp_timer_get_time();
  return 1;
}

static void consume(sess_t *s, size_t n) {
  memmove(s->rx, s->rx + n, s->rx_len - n);
  s->rx_len -= n;
}

static void iv_next(uint8_t iv[12]) {
  for (int i = 11; i >= 4; i--) {
    if (++iv[i] != 0) {
      break;
    }
  }
}

/* A whole packet out of s->rx, if there is one: its payload (in s->pkt)
 * to `*payload`, `*len`. 1 got one, 0 not yet, -1 broken. */
static int take_packet(sess_t *s, const uint8_t **payload, size_t *len) {
  if (s->rx_len < 4) {
    return 0;
  }
  uint32_t plen = (uint32_t)s->rx[0] << 24 | (uint32_t)s->rx[1] << 16 | (uint32_t)s->rx[2] << 8 | s->rx[3];
  bool enc = s->in.key != 0;
  size_t whole = 4 + plen + (enc ? 16 : 0);
  if (plen < 5 || whole > RX_MAX || (enc && plen % 16 != 0)) {
    ESP_LOGW(TAG, "%s: bad packet length %u", s->peer, (unsigned)plen);
    return -1;
  }
  if (s->rx_len < whole) {
    return 0;
  }
  const uint8_t *body;
  if (enc) {
    size_t out_len = 0;
    psa_status_t st = psa_aead_decrypt(s->in.key, PSA_ALG_GCM, s->in.iv, 12, s->rx, 4, s->rx + 4, plen + 16,
                                       s->pkt, RX_MAX, &out_len);
    if (st != PSA_SUCCESS || out_len != plen) {
      ESP_LOGW(TAG, "%s: packet doesn't decrypt (%d)", s->peer, (int)st);
      return -1;
    }
    iv_next(s->in.iv);
    body = s->pkt;
  } else {
    memcpy(s->pkt, s->rx + 4, plen);
    body = s->pkt;
  }
  uint8_t pad = body[0];
  if ((size_t)pad + 1 > plen) {
    return -1;
  }
  *payload = body + 1;
  *len = plen - pad - 1;
  s->in.seq++;
  consume(s, whole);
  return 1;
}

/* Send `payload` as one packet: padded, encrypted once NEWKEYS is out. */
static bool send_packet(sess_t *s, const uint8_t *payload, size_t len) {
  bool enc = s->out.key != 0;
  size_t block = enc ? 16 : 8;
  size_t head = enc ? 1 : 5; /* what counts toward the block: GCM leaves the length out */
  size_t pad = block - ((head + len) % block);
  if (pad < 4) {
    pad += block;
  }
  size_t plen = 1 + len + pad;
  if (4 + plen + 16 > TX_MAX) {
    ESP_LOGE(TAG, "%s: packet too big (%u)", s->peer, (unsigned)len);
    return false;
  }
  uint8_t *t = s->tx;
  t[0] = (uint8_t)(plen >> 24);
  t[1] = (uint8_t)(plen >> 16);
  t[2] = (uint8_t)(plen >> 8);
  t[3] = (uint8_t)plen;
  t[4] = (uint8_t)pad;
  if (payload != t + 5) {
    memmove(t + 5, payload, len);
  }
  esp_fill_random(t + 5 + len, pad);
  s->out.seq++;
  if (!enc) {
    return send_all(s, t, 4 + plen);
  }
  size_t out_len = 0;
  memcpy(s->txc, t, 4);
  psa_status_t st =
    psa_aead_encrypt(s->out.key, PSA_ALG_GCM, s->out.iv, 12, t, 4, t + 4, plen, s->txc + 4, TX_MAX - 4, &out_len);
  if (st != PSA_SUCCESS) {
    ESP_LOGE(TAG, "%s: encrypt failed (%d)", s->peer, (int)st);
    return false;
  }
  iv_next(s->out.iv);
  return send_all(s, s->txc, 4 + out_len);
}

/* A packet built in place: the payload goes after the 5-byte header in
 * s->tx, so send_packet() needs no copy. */
static wbuf_t msg(sess_t *s, uint8_t type) {
  wbuf_t b = {.p = s->tx + 5, .cap = TX_MAX - 5 - 64 - 16};
  w_u8(&b, type);
  return b;
}

static bool msg_send(sess_t *s, wbuf_t *b) {
  return !b->bad && send_packet(s, b->p, b->len);
}

static void disconnect(sess_t *s, uint32_t reason, const char *why) {
  wbuf_t b = msg(s, MSG_DISCONNECT);
  w_u32(&b, reason);
  w_cstr(&b, why);
  w_cstr(&b, "");
  msg_send(s, &b);
  ESP_LOGI(TAG, "%s: disconnect: %s", s->peer, why);
}

/* ---- version and key exchange -------------------------------------------- */

/* The client's version line into s->v_c (no CR LF); lines before it that
 * don't start with "SSH-" are skipped, as RFC 4253 allows. */
static bool read_version(sess_t *s) {
  int64_t deadline = esp_timer_get_time() + 10 * 1000000LL;
  for (;;) {
    uint8_t *nl = memchr(s->rx, '\n', s->rx_len);
    if (nl) {
      size_t n = (size_t)(nl - s->rx);
      size_t line = n > 0 && s->rx[n - 1] == '\r' ? n - 1 : n;
      bool ssh = line >= 4 && memcmp(s->rx, "SSH-", 4) == 0;
      if (ssh) {
        if (line >= sizeof(s->v_c)) {
          return false;
        }
        memcpy(s->v_c, s->rx, line);
        s->v_c[line] = '\0';
      }
      consume(s, n + 1);
      if (ssh) {
        return strncmp(s->v_c, "SSH-2.0-", 8) == 0 || strncmp(s->v_c, "SSH-1.99-", 9) == 0;
      }
      continue;
    }
    if (s->rx_len > 1024 || esp_timer_get_time() > deadline || fill(s, 200) < 0) {
      return false;
    }
  }
}

static const char *const KEX_ALGS[] = {"curve25519-sha256", "curve25519-sha256@libssh.org", NULL};
static const char *const HOSTKEY_ALGS[] = {"ecdsa-sha2-nistp256", NULL};
static const char *const CIPHERS[] = {"aes128-gcm@openssh.com", "aes256-gcm@openssh.com", NULL};
static const char *const MACS[] = {"hmac-sha2-256", NULL}; /* not used with GCM, but must match */
static const char *const COMPS[] = {"none", NULL};

static void w_namelist(wbuf_t *b, const char *const *names) {
  char list[160];
  size_t n = 0;
  list[0] = '\0';
  for (int i = 0; names[i]; i++) {
    n += (size_t)snprintf(list + n, sizeof(list) - n, "%s%s", i ? "," : "", names[i]);
  }
  w_cstr(b, list);
}

static bool send_kexinit(sess_t *s) {
  wbuf_t b = msg(s, MSG_KEXINIT);
  uint8_t cookie[16];
  esp_fill_random(cookie, sizeof(cookie));
  w_bytes(&b, cookie, 16);
  w_namelist(&b, KEX_ALGS);
  w_namelist(&b, HOSTKEY_ALGS);
  w_namelist(&b, CIPHERS);
  w_namelist(&b, CIPHERS);
  w_namelist(&b, MACS);
  w_namelist(&b, MACS);
  w_namelist(&b, COMPS);
  w_namelist(&b, COMPS);
  w_cstr(&b, "");
  w_cstr(&b, "");
  w_u8(&b, 0);
  w_u32(&b, 0);
  if (b.bad) {
    return false;
  }
  free(s->i_s);
  s->i_s = malloc(b.len);
  if (!s->i_s) {
    return false;
  }
  memcpy(s->i_s, b.p, b.len);
  s->i_s_len = b.len;
  return msg_send(s, &b);
}

/* The first name of the client's list that we have too: its index in
 * `ours`, -1 if none. */
static int pick(const uint8_t *list, size_t n, const char *const *ours) {
  size_t at = 0;
  while (at < n) {
    size_t end = at;
    while (end < n && list[end] != ',') {
      end++;
    }
    for (int i = 0; ours[i]; i++) {
      if (str_is(list + at, end - at, ours[i])) {
        return i;
      }
    }
    at = end + 1;
  }
  return -1;
}

static bool on_kexinit(sess_t *s, const uint8_t *p, size_t n) {
  free(s->i_c);
  s->i_c = malloc(n);
  if (!s->i_c) {
    return false;
  }
  memcpy(s->i_c, p, n);
  s->i_c_len = n;
  rbuf_t r = {.p = p + 17, .len = n >= 17 ? n - 17 : 0, .bad = n < 17}; /* type, cookie */
  size_t l[10];
  const uint8_t *lists[10];
  for (int i = 0; i < 10; i++) {
    lists[i] = r_str(&r, &l[i]);
  }
  bool follows = r_u8(&r);
  if (r.bad) {
    return false;
  }
  int kex = pick(lists[0], l[0], KEX_ALGS);
  int hk = pick(lists[1], l[1], HOSTKEY_ALGS);
  int c_in = pick(lists[2], l[2], CIPHERS);
  int c_out = pick(lists[3], l[3], CIPHERS);
  int comp_in = pick(lists[6], l[6], COMPS), comp_out = pick(lists[7], l[7], COMPS);
  if (kex < 0 || hk < 0 || c_in < 0 || c_out < 0 || comp_in < 0 || comp_out < 0) {
    ESP_LOGW(TAG, "%s: no algorithms in common (kex %d, host key %d, cipher %d/%d)", s->peer, kex, hk, c_in, c_out);
    disconnect(s, DISCONNECT_KEX_FAILED, "no matching algorithms: curve25519-sha256, ecdsa-sha2-nistp256, aes-gcm");
    return false;
  }
  if (follows) {
    ESP_LOGW(TAG, "%s: guessed key exchange packet: not supported", s->peer);
    return false;
  }
  s->key_len_in = c_in == 0 ? 16 : 32;
  s->key_len_out = c_out == 0 ? 16 : 32;
  return true;
}

/* K1 = HASH(K || H || letter || session_id), the first `need` bytes of it
 * (32 at most: AES-256's key). */
static void derive(const uint8_t *kmp, size_t kmp_len, const uint8_t h[32], char letter, const uint8_t sid[32],
                   uint8_t *out, size_t need) {
  psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
  uint8_t d[32];
  size_t dl;
  psa_hash_setup(&op, PSA_ALG_SHA_256);
  psa_hash_update(&op, kmp, kmp_len);
  psa_hash_update(&op, h, 32);
  psa_hash_update(&op, (const uint8_t *)&letter, 1);
  psa_hash_update(&op, sid, 32);
  psa_hash_finish(&op, d, sizeof(d), &dl);
  memcpy(out, d, need);
}

static psa_key_id_t aes_key(const uint8_t *k, int len) {
  psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&a, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&a, (size_t)len * 8);
  psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
  psa_set_key_algorithm(&a, PSA_ALG_GCM);
  psa_key_id_t id = 0;
  if (psa_import_key(&a, k, (size_t)len, &id) != PSA_SUCCESS) {
    return 0;
  }
  return id;
}

/* KEX_ECDH_INIT: our half of X25519, the exchange hash signed with the
 * host key, then NEWKEYS with the keys made ready. */
static bool on_ecdh_init(sess_t *s, const uint8_t *p, size_t n) {
  rbuf_t r = {.p = p + 1, .len = n - 1};
  size_t qc_len;
  const uint8_t *qc = r_str(&r, &qc_len);
  if (r.bad || qc_len != 32) {
    return false;
  }
  bool ok = false;
  psa_key_id_t eph = 0;
  uint8_t qs[32], k[32], h[32], hh[32], sig[64];
  size_t qs_len, k_len, hl, sig_len;

  psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
  psa_set_key_bits(&a, 255);
  psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE);
  psa_set_key_algorithm(&a, PSA_ALG_ECDH);
  psa_status_t st = psa_generate_key(&a, &eph);
  if (st == PSA_SUCCESS) {
    st = psa_export_public_key(eph, qs, sizeof(qs), &qs_len);
  }
  if (st == PSA_SUCCESS) {
    st = psa_raw_key_agreement(PSA_ALG_ECDH, eph, qc, 32, k, sizeof(k), &k_len);
  }
  if (eph) {
    psa_destroy_key(eph);
  }
  if (st != PSA_SUCCESS || qs_len != 32 || k_len != 32) {
    ESP_LOGE(TAG, "%s: X25519 failed (%d)", s->peer, (int)st);
    return false;
  }

  /* H = hash(V_C, V_S, I_C, I_S, K_S, Q_C, Q_S, K) */
  psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
  psa_hash_setup(&op, PSA_ALG_SHA_256);
  h_str(&op, s->v_c, strlen(s->v_c));
  h_str(&op, SERVER_VERSION, strlen(SERVER_VERSION));
  h_str(&op, s->i_c, s->i_c_len);
  h_str(&op, s->i_s, s->i_s_len);
  h_str(&op, s_hostkey_blob, s_hostkey_blob_len);
  h_str(&op, qc, 32);
  h_str(&op, qs, 32);
  h_mpint(&op, k, 32);
  psa_hash_finish(&op, h, sizeof(h), &hl);
  if (!s->kex_done) {
    memcpy(s->session_id, h, 32);
  }

  /* ecdsa-sha2-nistp256 signs SHA-256(H) */
  psa_hash_compute(PSA_ALG_SHA_256, h, 32, hh, sizeof(hh), &hl);
  st = psa_sign_hash(s_hostkey, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hh, 32, sig, sizeof(sig), &sig_len);
  if (st != PSA_SUCCESS || sig_len != 64) {
    ESP_LOGE(TAG, "%s: signing failed (%d)", s->peer, (int)st);
    goto out;
  }
  uint8_t sblob[96];
  wbuf_t sb = {.p = sblob, .cap = sizeof(sblob)};
  w_mpint(&sb, sig, 32);
  w_mpint(&sb, sig + 32, 32);

  wbuf_t b = msg(s, MSG_KEX_ECDH_REPLY);
  w_str(&b, s_hostkey_blob, s_hostkey_blob_len);
  w_str(&b, qs, 32);
  uint8_t full[160];
  wbuf_t fb = {.p = full, .cap = sizeof(full)};
  w_cstr(&fb, "ecdsa-sha2-nistp256");
  w_str(&fb, sblob, sb.len);
  w_str(&b, full, fb.len);
  if (!msg_send(s, &b)) {
    goto out;
  }

  /* the keys: A/B the IVs, C/D the cipher keys (client to server first) */
  uint8_t kmp[40];
  wbuf_t kb = {.p = kmp, .cap = sizeof(kmp)};
  w_mpint(&kb, k, 32);
  uint8_t iv_in[12], iv_out[12], key_in[32], key_out[32];
  derive(kmp, kb.len, h, 'A', s->session_id, iv_in, 12);
  derive(kmp, kb.len, h, 'B', s->session_id, iv_out, 12);
  derive(kmp, kb.len, h, 'C', s->session_id, key_in, (size_t)s->key_len_in);
  derive(kmp, kb.len, h, 'D', s->session_id, key_out, (size_t)s->key_len_out);
  psa_key_id_t kin = aes_key(key_in, s->key_len_in), kout = aes_key(key_out, s->key_len_out);
  memset(key_in, 0, sizeof(key_in));
  memset(key_out, 0, sizeof(key_out));
  memset(kmp, 0, sizeof(kmp));
  if (!kin || !kout) {
    ESP_LOGE(TAG, "%s: AES-GCM keys not made", s->peer);
    if (kin) {
      psa_destroy_key(kin);
    }
    if (kout) {
      psa_destroy_key(kout);
    }
    goto out;
  }
  wbuf_t nk = msg(s, MSG_NEWKEYS);
  if (!msg_send(s, &nk)) {
    psa_destroy_key(kin);
    psa_destroy_key(kout);
    goto out;
  }
  if (s->out.key) {
    psa_destroy_key(s->out.key);
  }
  s->out.key = kout; /* from the next packet on */
  memcpy(s->out.iv, iv_out, 12);
  s->next_in = kin;
  memcpy(s->next_in_iv, iv_in, 12);
  s->kex_done = true;
  ok = true;
out:
  memset(k, 0, sizeof(k));
  return ok;
}

static void on_newkeys(sess_t *s) {
  if (s->in.key) {
    psa_destroy_key(s->in.key);
  }
  s->in.key = s->next_in;
  memcpy(s->in.iv, s->next_in_iv, 12);
  s->next_in = 0;
  free(s->i_c);
  free(s->i_s);
  s->i_c = s->i_s = NULL;
}

/* ---- authentication ------------------------------------------------------ */

static bool password_ok(const char *user, const char *pass) {
  char want_user[32], want_pass[64];
  if (db_read(DB_KEY_USER, want_user, sizeof(want_user)) == ESP_OK && want_user[0] && strcmp(user, want_user) != 0) {
    return false;
  }
  if (db_read(DB_KEY_PASS, want_pass, sizeof(want_pass)) != ESP_OK || !want_pass[0]) {
    snprintf(want_pass, sizeof(want_pass), "%s", SSHD_PASS_DEFAULT);
  }
  /* the same time however much matches */
  size_t a = strlen(pass), b = strlen(want_pass);
  unsigned diff = (unsigned)(a ^ b);
  for (size_t i = 0; i < b; i++) {
    diff |= (unsigned)(uint8_t)want_pass[i] ^ (unsigned)(uint8_t)(i < a ? pass[i] : 0);
  }
  return diff == 0;
}

static bool on_userauth(sess_t *s, const uint8_t *p, size_t n) {
  rbuf_t r = {.p = p + 1, .len = n - 1};
  char user[32], service[32], method[32];
  r_cstr(&r, user, sizeof(user));
  r_cstr(&r, service, sizeof(service));
  r_cstr(&r, method, sizeof(method));
  if (r.bad) {
    return false;
  }
  if (s->authed) {
    return true; /* ignored, as RFC 4252 says */
  }
  if (strcmp(method, "password") == 0) {
    bool change = r_u8(&r);
    char pass[64];
    r_cstr(&r, pass, sizeof(pass));
    bool ok = !r.bad && !change && strcmp(service, "ssh-connection") == 0 && password_ok(user, pass);
    memset(pass, 0, sizeof(pass));
    if (ok) {
      s->authed = true;
      snprintf(s->user, sizeof(s->user), "%s", user);
      ESP_LOGI(TAG, "%s: %s logged in", s->peer, user);
      wbuf_t b = msg(s, MSG_USERAUTH_SUCCESS);
      return msg_send(s, &b);
    }
    ESP_LOGW(TAG, "%s: wrong password for %s", s->peer, user);
    if (++s->auth_tries >= AUTH_TRIES) {
      disconnect(s, DISCONNECT_NO_AUTH, "too many tries");
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(500)); /* slows down guessing */
  }
  wbuf_t b = msg(s, MSG_USERAUTH_FAILURE);
  w_cstr(&b, "password");
  w_u8(&b, 0);
  return msg_send(s, &b);
}

/* ---- the session's tty and process --------------------------------------- */

/* The stream tty's output (any program's task, the tty locked): into the
 * buffer the session task sends from. */
static void sink(void *ctx, const void *buf, size_t len) {
  sess_t *s = ctx;
  const uint8_t *p = buf;
  int waited = 0;
  /* the session task itself (a repaint after a resize) must not wait for
   * room only it makes */
  TickType_t wait = xTaskGetCurrentTaskHandle() == s->task ? 0 : pdMS_TO_TICKS(50);
  while (len > 0 && !s->closing) {
    size_t n = xStreamBufferSend(s->outbuf, p, len, wait);
    if (wait == 0) {
      break;
    }
    p += n;
    len -= n;
    if (n > 0) {
      waited = 0;
    } else if (exec_kill_pending() || (waited += 50) >= SINK_GIVEUP_MS) {
      break; /* dropped: the client isn't reading */
    }
  }
}

static bool start_shell(sess_t *s, const char *command) {
  if (s->pid) {
    return false;
  }
  int cols = s->pty ? s->cols : TTY_COLS_DEFAULT, rows = s->pty ? s->rows : TTY_ROWS_DEFAULT;
  s->outbuf = xStreamBufferCreateWithCaps(OUT_BUF, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s->src = keyboard_source_new();
  s->tty = s->outbuf ? macjr_tty_create_stream(cols, rows, sink, s) : NULL;
  if (!s->outbuf || s->src < 0 || !s->tty) {
    ESP_LOGE(TAG, "%s: no room for a session (tty, key source)", s->peer);
    return false;
  }
  if (exec_term_add(s->tty, s->src) != ESP_OK) {
    ESP_LOGE(TAG, "%s: no terminal for the session", s->peer);
    return false;
  }
  s->term_added = true;
  char *argv[] = {"sh", "-c", (char *)command, NULL};
  int pid = 0;
  esp_err_t err = exec_spawn(s->tty, s_shell, NULL, command ? 3 : 1, argv, &pid);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "%s: shell not started: %s", s->peer, esp_err_to_name(err));
    return false;
  }
  s->pid = pid;
  ESP_LOGI(TAG, "%s: shell pid %d on a %dx%d tty%s%s", s->peer, pid, cols, rows, command ? ": " : "",
           command ? command : "");
  return true;
}

/* ---- the channel --------------------------------------------------------- */

static bool chan_reply(sess_t *s, bool ok) {
  wbuf_t b = msg(s, ok ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE);
  w_u32(&b, s->peer_chan);
  return msg_send(s, &b);
}

static int clamp(uint32_t v, int dflt, int max) {
  return v == 0 ? dflt : v > (uint32_t)max ? max : (int)v;
}

static bool on_channel_open(sess_t *s, const uint8_t *p, size_t n) {
  rbuf_t r = {.p = p + 1, .len = n - 1};
  size_t tl;
  const uint8_t *type = r_str(&r, &tl);
  uint32_t chan = r_u32(&r), window = r_u32(&r), max = r_u32(&r);
  if (r.bad) {
    return false;
  }
  if (!str_is(type, tl, "session") || s->chan_open || s->pid) {
    wbuf_t b = msg(s, MSG_CHANNEL_OPEN_FAILURE);
    w_u32(&b, chan);
    w_u32(&b, s->chan_open ? 1 : 3); /* administratively prohibited / unknown channel type */
    w_cstr(&b, s->chan_open ? "one session per connection" : "only sessions");
    w_cstr(&b, "");
    return msg_send(s, &b);
  }
  s->chan_open = true;
  s->peer_chan = chan;
  s->peer_window = window;
  s->peer_max = max;
  s->local_window = CHAN_WINDOW;
  wbuf_t b = msg(s, MSG_CHANNEL_OPEN_CONFIRMATION);
  w_u32(&b, chan);
  w_u32(&b, 0); /* ours */
  w_u32(&b, CHAN_WINDOW);
  w_u32(&b, CHAN_MAX_PACKET);
  return msg_send(s, &b);
}

static bool on_channel_request(sess_t *s, const uint8_t *p, size_t n) {
  rbuf_t r = {.p = p + 1, .len = n - 1};
  r_u32(&r);
  char type[32];
  r_cstr(&r, type, sizeof(type));
  bool want = r_u8(&r);
  if (r.bad) {
    return false;
  }
  bool ok = false;
  if (strcmp(type, "pty-req") == 0) {
    size_t tl;
    r_str(&r, &tl); /* TERM */
    uint32_t cols = r_u32(&r), rows = r_u32(&r);
    if (!r.bad && !s->pid) {
      s->pty = true;
      s->cols = clamp(cols, TTY_COLS_DEFAULT, TTY_COLS_MAX);
      s->rows = clamp(rows, TTY_ROWS_DEFAULT, TTY_ROWS_MAX);
      ok = true;
    }
  } else if (strcmp(type, "shell") == 0) {
    ok = start_shell(s, NULL);
  } else if (strcmp(type, "exec") == 0) {
    char cmd[160];
    r_cstr(&r, cmd, sizeof(cmd));
    ok = !r.bad && start_shell(s, cmd);
  } else if (strcmp(type, "window-change") == 0) {
    uint32_t cols = r_u32(&r), rows = r_u32(&r);
    if (!r.bad) {
      s->new_cols = clamp(cols, TTY_COLS_DEFAULT, TTY_COLS_MAX);
      s->new_rows = clamp(rows, TTY_ROWS_DEFAULT, TTY_ROWS_MAX);
      s->resize = true;
      ok = true;
    }
  } /* env, x11-req, auth-agent-req@openssh.com, signal...: declined */
  if (want && !chan_reply(s, ok)) {
    return false;
  }
  if ((strcmp(type, "shell") == 0 || strcmp(type, "exec") == 0) && !ok) {
    disconnect(s, DISCONNECT_BY_APPLICATION, "no shell: the board is busy");
    return false;
  }
  return true;
}

static void on_channel_data(sess_t *s, const uint8_t *p, size_t n) {
  rbuf_t r = {.p = p + 1, .len = n - 1};
  r_u32(&r);
  size_t dl;
  const uint8_t *d = r_str(&r, &dl);
  if (r.bad) {
    return;
  }
  s->local_window = dl > s->local_window ? 0 : s->local_window - (uint32_t)dl;
  if (s->pid && s->src > 0) {
    size_t from = 0;
    for (size_t i = 0; i < dl; i++) {
      if (d[i] == 0x03) { /* ^C: kills the program in front; the shell gets it as a key */
        keyboard_term_feed(s->src, &s->term, d + from, i - from);
        from = i + 1;
        if (!exec_term_interrupt(s->tty, s->pid)) {
          keyboard_term_feed(s->src, &s->term, &d[i], 1); /* the shell is in front: its key */
        }
      }
    }
    keyboard_term_feed(s->src, &s->term, d + from, dl - from);
  }
  if (s->local_window < CHAN_WINDOW / 2) {
    wbuf_t b = msg(s, MSG_CHANNEL_WINDOW_ADJUST);
    w_u32(&b, s->peer_chan);
    w_u32(&b, CHAN_WINDOW - s->local_window);
    s->local_window = CHAN_WINDOW;
    msg_send(s, &b);
  }
}

/* Send what the programs printed, as far as the client's window goes:
 * straight from the stream buffer into the packet. */
static bool drain(sess_t *s) {
  while (s->chan_open && !s->chan_closed_sent && s->outbuf && s->peer_window > 0) {
    size_t room = s->peer_window;
    if (room > s->peer_max) {
      room = s->peer_max;
    }
    if (room > CHAN_MAX_PACKET) {
      room = CHAN_MAX_PACKET;
    }
    wbuf_t b = msg(s, MSG_CHANNEL_DATA);
    w_u32(&b, s->peer_chan);
    size_t at = b.len;
    w_u32(&b, 0); /* the length, filled in below */
    size_t n = xStreamBufferReceive(s->outbuf, b.p + b.len, room, 0);
    if (n == 0) {
      break;
    }
    b.p[at] = (uint8_t)(n >> 24);
    b.p[at + 1] = (uint8_t)(n >> 16);
    b.p[at + 2] = (uint8_t)(n >> 8);
    b.p[at + 3] = (uint8_t)n;
    b.len += n;
    if (!msg_send(s, &b)) {
      return false;
    }
    s->peer_window -= (uint32_t)n;
  }
  return true;
}

/* The shell has ended: its exit status, EOF and CLOSE to the client. */
static bool close_channel(sess_t *s, int status) {
  if (!s->chan_open || s->chan_closed_sent) {
    return true;
  }
  const char *bye = "\x1b[0m\x1b[?25h\r\n";
  xStreamBufferSend(s->outbuf, bye, strlen(bye), 0);
  if (!drain(s)) {
    return false;
  }
  wbuf_t b = msg(s, MSG_CHANNEL_REQUEST);
  w_u32(&b, s->peer_chan);
  w_cstr(&b, "exit-status");
  w_u8(&b, 0);
  w_u32(&b, (uint32_t)status);
  if (!msg_send(s, &b)) {
    return false;
  }
  wbuf_t e = msg(s, MSG_CHANNEL_EOF);
  w_u32(&e, s->peer_chan);
  if (!msg_send(s, &e)) {
    return false;
  }
  wbuf_t c = msg(s, MSG_CHANNEL_CLOSE); /* the same buffer: after EOF is out */
  w_u32(&c, s->peer_chan);
  s->chan_closed_sent = true;
  return msg_send(s, &c);
}

/* ---- the session task ---------------------------------------------------- */

/* One packet: false ends the session. */
static bool dispatch(sess_t *s, const uint8_t *p, size_t n) {
  if (n == 0) {
    return false;
  }
  uint8_t type = p[0];
  switch (type) {
  case MSG_DISCONNECT:
    return false;
  case MSG_IGNORE:
  case MSG_DEBUG:
  case MSG_UNIMPLEMENTED:
    return true;
  case MSG_KEXINIT:
    if (s->kex_done) {
      disconnect(s, DISCONNECT_KEX_FAILED, "rekeying is not supported");
      return false;
    }
    return on_kexinit(s, p, n);
  case MSG_KEX_ECDH_INIT:
    return s->i_c && !s->kex_done && on_ecdh_init(s, p, n);
  case MSG_NEWKEYS:
    if (!s->next_in) {
      return false;
    }
    on_newkeys(s);
    return true;
  default:
    break;
  }
  if (!s->in.key) {
    return false; /* nothing else before the keys */
  }
  switch (type) {
  case MSG_SERVICE_REQUEST: {
    rbuf_t r = {.p = p + 1, .len = n - 1};
    char name[32];
    r_cstr(&r, name, sizeof(name));
    if (r.bad || strcmp(name, "ssh-userauth") != 0) {
      disconnect(s, DISCONNECT_PROTOCOL_ERROR, "no such service");
      return false;
    }
    wbuf_t b = msg(s, MSG_SERVICE_ACCEPT);
    w_cstr(&b, name);
    return msg_send(s, &b);
  }
  case MSG_USERAUTH_REQUEST:
    return on_userauth(s, p, n);
  default:
    break;
  }
  if (!s->authed) {
    return false;
  }
  switch (type) {
  case MSG_GLOBAL_REQUEST: {
    rbuf_t r = {.p = p + 1, .len = n - 1};
    size_t l;
    r_str(&r, &l);
    if (r_u8(&r)) {
      wbuf_t b = msg(s, MSG_REQUEST_FAILURE);
      return msg_send(s, &b);
    }
    return true;
  }
  case MSG_CHANNEL_OPEN:
    return on_channel_open(s, p, n);
  case MSG_CHANNEL_REQUEST:
    return on_channel_request(s, p, n);
  case MSG_CHANNEL_DATA:
    on_channel_data(s, p, n);
    return true;
  case MSG_CHANNEL_WINDOW_ADJUST: {
    rbuf_t r = {.p = p + 1, .len = n - 1};
    r_u32(&r);
    uint32_t add = r_u32(&r);
    s->peer_window = s->peer_window + add < s->peer_window ? UINT32_MAX : s->peer_window + add;
    return true;
  }
  case MSG_CHANNEL_EOF:
  case MSG_CHANNEL_EXTENDED_DATA:
    return true; /* the client's input ended: programs keep running */
  case MSG_CHANNEL_CLOSE:
    if (!s->chan_closed_sent) {
      wbuf_t b = msg(s, MSG_CHANNEL_CLOSE);
      w_u32(&b, s->peer_chan);
      msg_send(s, &b);
      s->chan_closed_sent = true;
    }
    return false;
  default: {
    wbuf_t b = msg(s, MSG_UNIMPLEMENTED);
    w_u32(&b, s->in.seq - 1);
    return msg_send(s, &b);
  }
  }
}

/* The shell and its children killed, the tty and the key source given
 * back. */
static void end_shell(sess_t *s) {
  if (s->pid) {
    if (!s->exited) {
      exec_kill(s->pid); /* returns once they are gone */
    }
    int st;
    exec_wait(s->pid, &st); /* reap it (ESP_ERR_NOT_FOUND if already) */
    s->pid = 0;
  }
  s->closing = true;
  if (s->term_added) {
    exec_term_remove(s->tty);
  }
  if (s->src > 0) {
    keyboard_source_free(s->src);
  }
  macjr_tty_destroy(s->tty);
  if (s->outbuf) {
    vStreamBufferDeleteWithCaps(s->outbuf);
  }
}

static void session_task(void *arg) {
  sess_t *s = arg;
  s->task = xTaskGetCurrentTaskHandle();
  s->rx = malloc(RX_MAX);
  s->pkt = malloc(RX_MAX);
  s->tx = malloc(TX_MAX);
  s->txc = malloc(TX_MAX);
  s->src = -1;
  s->last_rx_us = esp_timer_get_time();
  int64_t started = esp_timer_get_time();
  const char *version = SERVER_VERSION "\r\n";

  if (!s->rx || !s->pkt || !s->tx || !s->txc) {
    ESP_LOGE(TAG, "%s: out of memory", s->peer);
    goto done;
  }
  if (!send_all(s, version, strlen(version)) || !read_version(s)) {
    ESP_LOGW(TAG, "%s: no SSH-2 client", s->peer);
    goto done;
  }
  ESP_LOGI(TAG, "%s: %s", s->peer, s->v_c);
  if (!send_kexinit(s)) {
    goto done;
  }
  for (;;) {
    const uint8_t *p;
    size_t n;
    int got;
    while ((got = take_packet(s, &p, &n)) == 1) {
      if (!dispatch(s, p, n)) {
        goto done;
      }
    }
    if (got < 0) {
      goto done;
    }
    if (!s_running) {
      disconnect(s, DISCONNECT_BY_APPLICATION, "server stopped");
      goto done;
    }
    if (!s->authed && esp_timer_get_time() - started > AUTH_TIMEOUT_MS * 1000LL) {
      disconnect(s, DISCONNECT_NO_AUTH, "login timed out");
      goto done;
    }
    if (s->pid) {
      if (!drain(s)) {
        goto done;
      }
      if (s->resize && xStreamBufferIsEmpty(s->outbuf)) { /* no program is waiting in the sink */
        s->resize = false;
        macjr_tty_resize(s->tty, s->new_cols, s->new_rows);
        macjr_display_flush(s->tty);
      }
      if (s->term.len > 0 && esp_timer_get_time() - s->last_rx_us > ESC_IDLE_MS * 1000LL) {
        keyboard_term_idle(s->src, &s->term);
      }
      int st = 0;
      if (!s->exited && sys_waitpid(s->pid, &st, SYS_WNOHANG) == s->pid) {
        s->exited = true;
        s->pid = 0; /* reaped */
        ESP_LOGI(TAG, "%s: shell ended, exit code %d", s->peer, st);
        if (!close_channel(s, st)) {
          goto done;
        }
      }
    } /* exited: waits for the client's CLOSE */
    if (fill(s, POLL_MS) < 0) {
      goto done;
    }
  }
done:
  end_shell(s);
  if (s->sock >= 0) {
    shutdown(s->sock, SHUT_RDWR);
    close(s->sock);
  }
  if (s->in.key) {
    psa_destroy_key(s->in.key);
  }
  if (s->out.key) {
    psa_destroy_key(s->out.key);
  }
  if (s->next_in) {
    psa_destroy_key(s->next_in);
  }
  ESP_LOGI(TAG, "%s: session over", s->peer);
  free(s->i_c);
  free(s->i_s);
  free(s->rx);
  free(s->pkt);
  free(s->tx);
  free(s->txc);
  free(s);
  taskENTER_CRITICAL(&s_mux);
  s_sessions--;
  taskEXIT_CRITICAL(&s_mux);
  vTaskDelete(NULL);
}

/* ---- host key ------------------------------------------------------------ */

static void base64(const uint8_t *d, size_t n, char *out) {
  static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
    out[o++] = a[(v >> 18) & 63];
    out[o++] = a[(v >> 12) & 63];
    if (i + 1 < n) {
      out[o++] = a[(v >> 6) & 63];
    }
    if (i + 2 < n) {
      out[o++] = a[v & 63];
    }
  }
  out[o] = '\0';
}

/* The host key: from the db, or a new one kept there. */
static esp_err_t hostkey_load(void) {
  if (s_hostkey) {
    return ESP_OK;
  }
  psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&a, 256);
  psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
  psa_set_key_algorithm(&a, PSA_ALG_ECDSA(PSA_ALG_SHA_256));

  char hex[65];
  uint8_t d[32];
  bool have = db_read(DB_KEY_HOSTKEY, hex, sizeof(hex)) == ESP_OK && strlen(hex) == 64;
  for (int i = 0; have && i < 32; i++) {
    unsigned v;
    have = sscanf(hex + 2 * i, "%2x", &v) == 1;
    d[i] = (uint8_t)v;
  }
  psa_status_t st = have ? psa_import_key(&a, d, 32, &s_hostkey) : PSA_ERROR_DOES_NOT_EXIST;
  if (st != PSA_SUCCESS) {
    st = psa_generate_key(&a, &s_hostkey);
    size_t dl = 0;
    if (st == PSA_SUCCESS && psa_export_key(s_hostkey, d, sizeof(d), &dl) == PSA_SUCCESS && dl == 32) {
      for (int i = 0; i < 32; i++) {
        snprintf(hex + 2 * i, 3, "%02x", d[i]);
      }
      esp_err_t err = db_update(DB_KEY_HOSTKEY, hex);
      if (err == ESP_ERR_NOT_FOUND) {
        err = db_create(DB_KEY_HOSTKEY, hex);
      }
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "host key not saved (%s): a new one each start", esp_err_to_name(err));
      } else {
        ESP_LOGI(TAG, "new host key saved");
      }
    }
  }
  memset(d, 0, sizeof(d));
  memset(hex, 0, sizeof(hex));
  if (st != PSA_SUCCESS) {
    ESP_LOGE(TAG, "no host key (%d)", (int)st);
    s_hostkey = 0;
    return ESP_FAIL;
  }
  uint8_t q[65];
  size_t ql;
  if (psa_export_public_key(s_hostkey, q, sizeof(q), &ql) != PSA_SUCCESS || ql != 65) {
    psa_destroy_key(s_hostkey);
    s_hostkey = 0;
    return ESP_FAIL;
  }
  wbuf_t b = {.p = s_hostkey_blob, .cap = sizeof(s_hostkey_blob)};
  w_cstr(&b, "ecdsa-sha2-nistp256");
  w_cstr(&b, "nistp256");
  w_str(&b, q, 65);
  s_hostkey_blob_len = b.len;

  uint8_t fp[32];
  size_t fl;
  char fp64[48];
  psa_hash_compute(PSA_ALG_SHA_256, s_hostkey_blob, s_hostkey_blob_len, fp, sizeof(fp), &fl);
  base64(fp, 32, fp64);
  ESP_LOGI(TAG, "host key ECDSA SHA256:%s", fp64);
  return ESP_OK;
}

/* ---- the listener -------------------------------------------------------- */

static void listen_task(void *arg) {
  (void)arg;
  int ls = s_listen;
  while (s_running) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(ls, &set);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200 * 1000};
    if (select(ls + 1, &set, NULL, NULL, &tv) <= 0) {
      continue;
    }
    struct sockaddr_in addr;
    socklen_t al = sizeof(addr);
    int c = accept(ls, (struct sockaddr *)&addr, &al);
    if (c < 0) {
      continue;
    }
    int one = 1;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval snd = {.tv_sec = 10};
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof(snd));

    sess_t *s = calloc(1, sizeof(*s));
    taskENTER_CRITICAL(&s_mux);
    bool room = s_sessions < MAX_SESSIONS;
    if (room && s) {
      s_sessions++;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (!s || !room) {
      const char *busy = SERVER_VERSION "\r\n";
      send(c, busy, strlen(busy), 0);
      close(c);
      free(s);
      ESP_LOGW(TAG, "connection refused: %d sessions already", MAX_SESSIONS);
      continue;
    }
    s->sock = c;
    uint32_t ip = ntohl(addr.sin_addr.s_addr);
    snprintf(s->peer, sizeof(s->peer), "%u.%u.%u.%u:%u", (unsigned)(ip >> 24), (unsigned)(ip >> 16) & 255,
             (unsigned)(ip >> 8) & 255, (unsigned)ip & 255, (unsigned)ntohs(addr.sin_port));
    ESP_LOGI(TAG, "connection from %s", s->peer);
    if (xTaskCreatePinnedToCore(session_task, "sshd_sess", SESSION_STACK, s, SESSION_PRIO, NULL, SESSION_CORE) !=
        pdPASS) {
      ESP_LOGE(TAG, "no task for %s", s->peer);
      close(c);
      free(s);
      taskENTER_CRITICAL(&s_mux);
      s_sessions--;
      taskEXIT_CRITICAL(&s_mux);
    }
  }
  close(ls);
  s_listen = -1;
  vTaskDelete(NULL);
}

esp_err_t sshd_start(const char *shell) {
  if (s_running) {
    return ESP_OK;
  }
  if (s_listen >= 0) {
    return ESP_ERR_INVALID_STATE; /* the last listener is still closing: try again */
  }
  if (!shell) {
    return ESP_ERR_INVALID_ARG;
  }
  if (psa_crypto_init() != PSA_SUCCESS) {
    ESP_LOGE(TAG, "PSA crypto not up");
    return ESP_FAIL;
  }
  esp_err_t err = hostkey_load();
  if (err != ESP_OK) {
    return err;
  }
  s_shell = shell;
  int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (ls < 0) {
    return ESP_FAIL;
  }
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(SSHD_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 2) != 0) {
    ESP_LOGE(TAG, "port %d: errno %d", SSHD_PORT, errno);
    close(ls);
    return ESP_FAIL;
  }
  s_listen = ls;
  s_running = true;
  if (xTaskCreatePinnedToCore(listen_task, "sshd", LISTEN_STACK, NULL, SESSION_PRIO, NULL, SESSION_CORE) != pdPASS) {
    s_running = false;
    close(ls);
    s_listen = -1;
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(TAG, "listening on port %d", SSHD_PORT);
  return ESP_OK;
}

void sshd_stop(void) {
  if (!s_running) {
    return;
  }
  s_running = false; /* the listener and the sessions see it within a step */
  ESP_LOGI(TAG, "stopped");
}
