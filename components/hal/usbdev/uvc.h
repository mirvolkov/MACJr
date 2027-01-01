#ifndef MACJR_UVC_H
#define MACJR_UVC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * USB Video Class, what needs no hardware: a camera's descriptors, and
 * putting its packets together into pictures. Used by usb_cam.c; plain C,
 * so it can be tried out on a computer.
 */

#define UVC_MODES_MAX 32
#define UVC_ALTS_MAX  16

typedef struct {
  bool mjpeg; /* else YUY2 */
  uint8_t format, frame; /* bFormatIndex, bFrameIndex */
  uint16_t w, h;
  uint32_t interval, slowest; /* the default time between pictures and the longest, 100 ns */
  uint32_t max_size;          /* dwMaxVideoFrameBufferSize */
} uvc_mode_t;

typedef struct {
  uint8_t alt, ep;
  uint16_t mps;
} uvc_alt_t;

typedef struct {
  bool found;      /* a video streaming interface, `itf` */
  uint8_t itf;
  uint16_t bcd_uvc; /* the class version: decides the size of the probe */
  int n_modes, n_alts;
  uvc_mode_t modes[UVC_MODES_MAX];
  uvc_alt_t alts[UVC_ALTS_MAX]; /* its isochronous endpoints, one a setting */
} uvc_desc_t;

/* Read a configuration descriptor: the first streaming interface that has
 * a format we know (MJPEG, YUY2). */
void uvc_parse(uvc_desc_t *d, const uint8_t *cfg, size_t len);

/* Three buffers: one being filled, the newest whole picture, and the one
 * the reader has. uvc_packet() runs in the interrupt; the caller locks
 * uvc_take()/uvc_release() against it. */
typedef struct {
  uint8_t *buf[3];
  size_t size;  /* of each */
  size_t exact; /* a picture's bytes, 0: a JPEG, any */
  size_t len[3];
  int8_t fill, ready, taken; /* -1: none */
  uint8_t fid;
  bool started; /* a packet has been seen */
  bool ended;   /* this picture is over: skip what comes until the next begins */
  bool bad;
  uint32_t frames, dropped, packets, lost;
} uvc_asm_t;

void uvc_asm_init(uvc_asm_t *a, uint8_t *b0, uint8_t *b1, uint8_t *b2, size_t size, size_t exact);

/* A packet (`len` 0: empty, -1: lost). True when a picture has become ready. */
bool uvc_packet(uvc_asm_t *a, const uint8_t *data, int len);

/* The newest picture not taken yet, or NULL; the reader's until released. */
const uint8_t *uvc_take(uvc_asm_t *a, size_t *len);
void uvc_release(uvc_asm_t *a);

#endif
