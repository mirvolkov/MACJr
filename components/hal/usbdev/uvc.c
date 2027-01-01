/* uvc.h */
#include "uvc.h"

#include <string.h>

/* ---- descriptors --------------------------------------------------------- */

#define DESC_INTERFACE 0x04
#define DESC_ENDPOINT  0x05
#define DESC_CS_ITF    0x24
#define CLASS_VIDEO    0x0E
#define SUB_CONTROL    1
#define SUB_STREAMING  2
/* class-specific subtypes of a streaming interface (UVC 1.5, A.6) */
#define VS_FORMAT_UNCOMPRESSED 0x04
#define VS_FRAME_UNCOMPRESSED  0x05
#define VS_FORMAT_MJPEG        0x06
#define VS_FRAME_MJPEG         0x07
#define VC_HEADER              0x01

static uint16_t le16(const uint8_t *p) {
  return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p) {
  return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void parse_frame(uvc_desc_t *d, const uint8_t *p, uint8_t format, bool mjpeg) {
  if (p[0] < 26 || d->n_modes >= UVC_MODES_MAX) {
    return;
  }
  uvc_mode_t m = {
    .mjpeg = mjpeg,
    .format = format,
    .frame = p[3],
    .w = le16(p + 5),
    .h = le16(p + 7),
    .max_size = le32(p + 17),
    .interval = le32(p + 21),
  };
  if (m.w == 0 || m.h == 0) {
    return;
  }
  m.slowest = m.interval;
  /* [25] 0: shortest, longest and step follow; n: n intervals do */
  int n = p[25] == 0 ? 2 : p[25];
  for (int i = 0; i < n && 26 + (i + 1) * 4 <= p[0]; i++) {
    uint32_t t = le32(p + 26 + i * 4);
    if (t > m.slowest) {
      m.slowest = t;
    }
  }
  d->modes[d->n_modes++] = m;
}

void uvc_parse(uvc_desc_t *d, const uint8_t *cfg, size_t len) {
  static const uint8_t yuy2[4] = {'Y', 'U', 'Y', '2'};
  memset(d, 0, sizeof(*d));
  const uint8_t *p = cfg, *end = cfg + len;
  bool in_control = false, in_stream = false, known = false, mjpeg = false;
  uint8_t alt = 0, format = 0;
  for (; end - p >= 2 && p[0] >= 2 && p[0] <= end - p; p += p[0]) {
    if (p[1] == DESC_INTERFACE && p[0] >= 9) {
      bool video = p[5] == CLASS_VIDEO;
      in_control = video && p[6] == SUB_CONTROL;
      in_stream = video && p[6] == SUB_STREAMING;
      known = false;
      if (in_stream && (!d->found || (d->itf != p[2] && d->n_modes == 0))) {
        d->found = true; /* the first, or the next if that had nothing for us */
        d->itf = p[2];
        d->n_alts = 0;
      }
      in_stream = in_stream && d->itf == p[2];
      alt = p[3];
    } else if (p[1] == DESC_CS_ITF && in_control && p[0] >= 5 && p[2] == VC_HEADER) {
      d->bcd_uvc = le16(p + 3);
    } else if (p[1] == DESC_CS_ITF && in_stream && p[0] >= 4) {
      switch (p[2]) {
      case VS_FORMAT_MJPEG:
        known = mjpeg = true;
        format = p[3];
        break;
      case VS_FORMAT_UNCOMPRESSED:
        mjpeg = false;
        format = p[3];
        known = p[0] >= 21 && memcmp(p + 5, yuy2, sizeof(yuy2)) == 0;
        break;
      case VS_FRAME_MJPEG:
      case VS_FRAME_UNCOMPRESSED:
        if (known && mjpeg == (p[2] == VS_FRAME_MJPEG)) {
          parse_frame(d, p, format, mjpeg);
        }
        break;
      default: /* another format: its frames aren't for us; a header, a still picture: no matter */
        if (p[2] >= 0x0A && p[2] != 0x0D) {
          known = false;
        }
        break;
      }
    } else if (p[1] == DESC_ENDPOINT && in_stream && p[0] >= 7 && alt != 0) {
      uint16_t mps = le16(p + 4) & 0x7FF;
      if ((p[2] & 0x80) && (p[3] & 3) == 1 && mps && d->n_alts < UVC_ALTS_MAX) {
        d->alts[d->n_alts++] = (uvc_alt_t){.alt = alt, .ep = p[2], .mps = mps};
      }
    }
  }
}

/* ---- pictures ------------------------------------------------------------- */

#define HDR_FID 0x01 /* changes with every picture */
#define HDR_EOF 0x02 /* a picture's last packet */
#define HDR_ERR 0x40

void uvc_asm_init(uvc_asm_t *a, uint8_t *b0, uint8_t *b1, uint8_t *b2, size_t size, size_t exact) {
  memset(a, 0, sizeof(*a));
  a->buf[0] = b0;
  a->buf[1] = b1;
  a->buf[2] = b2;
  a->size = size;
  a->exact = exact;
  a->ready = a->taken = -1;
  a->ended = true;
}

/* The picture is over. True if it is whole. */
static bool finish(uvc_asm_t *a) {
  int f = a->fill;
  const uint8_t *b = a->buf[f];
  size_t n = a->len[f];
  bool ok = !a->bad && (a->exact ? n == a->exact : n > 4 && b[0] == 0xFF && b[1] == 0xD8);
  if (!ok) {
    a->dropped++;
    return false;
  }
  a->frames++;
  a->ready = (int8_t)f;
  for (int8_t i = 0; i < 3; i++) { /* the old ready one, if nobody took it */
    if (i != a->ready && i != a->taken) {
      a->fill = i;
      break;
    }
  }
  return true;
}

bool uvc_packet(uvc_asm_t *a, const uint8_t *data, int len) {
  if (len < 0) {
    a->lost++;
    a->bad = true; /* cleared where the next picture begins */
    return false;
  }
  a->packets++;
  if (len < 2 || data[0] < 2 || data[0] > len) {
    if (len) {
      a->bad = true;
    }
    return false;
  }
  bool done = false;
  uint8_t fid = data[1] & HDR_FID;
  if (!a->started) {
    a->started = true; /* in the middle of some picture: wait for the next */
    a->fid = fid;
  } else if (fid != a->fid) {
    if (!a->ended) {
      done = finish(a); /* its last packet wasn't marked, or got lost */
    }
    a->fid = fid;
    a->ended = false;
    a->bad = false;
    a->len[a->fill] = 0;
  }
  if (a->ended) {
    return done;
  }
  if (data[1] & HDR_ERR) {
    a->bad = true;
  }
  size_t n = (size_t)(len - data[0]), at = a->len[a->fill];
  if (n > a->size - at) {
    a->bad = true;
  } else if (n && !a->bad) {
    memcpy(a->buf[a->fill] + at, data + data[0], n);
    a->len[a->fill] = at + n;
  }
  if (data[1] & HDR_EOF) {
    a->ended = true;
    done = finish(a) || done;
  }
  return done;
}

const uint8_t *uvc_take(uvc_asm_t *a, size_t *len) {
  if (a->ready < 0) {
    return NULL;
  }
  a->taken = a->ready;
  a->ready = -1;
  *len = a->len[a->taken];
  return a->buf[a->taken];
}

void uvc_release(uvc_asm_t *a) {
  a->taken = -1;
}
