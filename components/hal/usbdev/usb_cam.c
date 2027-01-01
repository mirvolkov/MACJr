/*
 * A USB camera in the host port: the UVC driver. What it offers is read
 * from its descriptors while TinyUSB enumerates it (uvc.c); a stream is
 * agreed on with control requests, then its packets come from the host
 * controller's interrupt (tusb/hcd_iso.h) and are put together there, into
 * buffers in PSRAM.
 *
 * TinyUSB has no driver for it and needs none: it leaves the camera's
 * interfaces alone, and we ask for control transfers only.
 *
 * s_lock is held through usb_cam_start(), _stop() and _detach(). The
 * picture buffers belong to the task that started the stream, and only its
 * stop frees them: it may be copying out of them when the camera is
 * unplugged.
 */
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hcd_iso.h"
#include "tusb.h"
#include "host/usbh.h"
#include "usbdev_priv.h"
#include "uvc.h"

#define RHPORT 0
#define CONTROL_MS 2000
#define STOP_MS    1000
#define JPEG_MIN   (64 * 1024)
#define PROBE_MAX  48

static const char *TAG = "usb_cam";

static uvc_desc_t *s_desc; /* PSRAM, kept; written during enumeration */
static volatile uint8_t s_addr; /* the camera's, 0: none that we can use */

static StaticSemaphore_t s_lock_mem, s_done_mem, s_frame_mem;
static SemaphoreHandle_t s_lock, s_done, s_frame;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED; /* s_asm, against the interrupt */

static uvc_asm_t s_asm;
static uint8_t *s_dma;            /* two packets */
static void *volatile s_owner;    /* the task that started the stream, NULL: none */
static volatile bool s_streaming; /* pictures may still come */
static uint8_t s_ep;
static uint16_t s_mps;
static bool s_iso_ok;

/* The request under way, for the TinyUSB task */
static struct {
  volatile uint32_t seq;
  tusb_control_request_t setup;
  volatile bool ok;
  uint32_t got;
} s_req;
static DRAM_ATTR __attribute__((aligned(4))) uint8_t s_data[PROBE_MAX]; /* its data, for DMA */

/* Before the first use, by the task that brings the host up or by any
 * other: the same static semaphores either way. */
static void init_once(void) {
  static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  portENTER_CRITICAL(&mux);
  if (!s_lock) {
    s_done = xSemaphoreCreateBinaryStatic(&s_done_mem);
    s_frame = xSemaphoreCreateBinaryStatic(&s_frame_mem);
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_mem);
  }
  portEXIT_CRITICAL(&mux);
}

/* ---- control requests ------------------------------------------------------ */

static void on_control(tuh_xfer_t *xfer) { /* the TinyUSB task */
  if (xfer->user_data != s_req.seq) {
    return; /* given up on */
  }
  s_req.ok = xfer->result == XFER_RESULT_SUCCESS;
  s_req.got = xfer->actual_len;
  s_req.seq++;
  xSemaphoreGive(s_done);
}

static void start_control(void *arg) { /* the TinyUSB task */
  uint32_t seq = (uint32_t)(uintptr_t)arg;
  if (seq != s_req.seq) {
    return;
  }
  tuh_xfer_t xfer = {
    .daddr = s_addr,
    .ep_addr = 0,
    .setup = &s_req.setup,
    .buffer = s_data,
    .complete_cb = on_control,
    .user_data = seq,
  };
  if (!s_addr || !tuh_control_xfer(&xfer)) {
    s_req.ok = false;
    s_req.seq++;
    xSemaphoreGive(s_done);
  }
}

/* A request to the camera, its data in s_data. Under s_lock. */
static bool control(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t len) {
  s_req.setup = (tusb_control_request_t){
    .bmRequestType = type,
    .bRequest = request,
    .wValue = tu_htole16(value),
    .wIndex = tu_htole16(index),
    .wLength = tu_htole16(len),
  };
  s_req.ok = false;
  s_req.got = 0;
  xSemaphoreTake(s_done, 0);
  if (!usb_host_defer(start_control, (void *)(uintptr_t)s_req.seq)) {
    return false;
  }
  if (xSemaphoreTake(s_done, pdMS_TO_TICKS(CONTROL_MS)) != pdTRUE) {
    s_req.seq++;
    ESP_LOGW(TAG, "request %02x %04x: no answer", request, value);
    return false;
  }
  return s_req.ok;
}

#define CLASS_SET     0x21
#define CLASS_GET     0xA1
#define SET_CUR       0x01
#define GET_CUR       0x81
#define SET_INTERFACE 0x0B
#define VS_PROBE      0x0100
#define VS_COMMIT     0x0200

static bool set_alt(uint8_t alt) {
  return control(0x01, SET_INTERFACE, alt, s_desc->itf, 0);
}

static void put32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++) {
    p[i] = (uint8_t)(v >> (8 * i));
  }
}

static uint32_t get32(const uint8_t *p) {
  return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Propose a mode at `interval`; the camera's answer stays in s_data, ready
 * to be committed: the largest picture and packet it will send. */
static bool probe(const uvc_mode_t *m, uint32_t interval, uint16_t len, uint32_t *frame_size, uint32_t *payload) {
  memset(s_data, 0, sizeof(s_data));
  s_data[0] = 1; /* keep to the interval, the rest is the camera's choice */
  s_data[2] = m->format;
  s_data[3] = m->frame;
  put32(s_data + 4, interval);
  if (!control(CLASS_SET, SET_CUR, VS_PROBE, s_desc->itf, len) ||
      !control(CLASS_GET, GET_CUR, VS_PROBE, s_desc->itf, len) || s_req.got < 26) {
    return false;
  }
  *frame_size = get32(s_data + 18);
  *payload = get32(s_data + 22);
  return s_data[2] == m->format && s_data[3] == m->frame;
}

/* ---- the stream --------------------------------------------------------------- */

static void on_packet(const uint8_t *data, int len) { /* the USB interrupt */
  portENTER_CRITICAL_ISR(&s_mux);
  bool ready = uvc_packet(&s_asm, data, len);
  portEXIT_CRITICAL_ISR(&s_mux);
  if (ready) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_frame, &woken);
    portYIELD_FROM_ISR(woken);
  }
}

static void start_iso(void *arg) { /* the TinyUSB task, on the interrupt's core */
  (void)arg;
  s_iso_ok = s_addr && hcd_iso_start(RHPORT, s_addr, s_ep, s_mps, s_dma, s_dma + HCD_ISO_MPS_MAX, on_packet);
  xSemaphoreGive(s_done);
}

static void stop_iso(void *arg) { /* the TinyUSB task */
  (void)arg;
  hcd_iso_stop(RHPORT);
  s_streaming = false;
  xSemaphoreGive(s_done);
}

/* No more packets. Under s_lock. False if the DMA may still be at work. */
static bool halt(void) {
  bool ok = true;
  if (s_streaming) {
    xSemaphoreTake(s_done, 0);
    ok = usb_host_defer(stop_iso, NULL) && xSemaphoreTake(s_done, pdMS_TO_TICKS(STOP_MS)) == pdTRUE;
    ok = ok || !s_streaming;
  }
  if (s_frame) {
    xSemaphoreGive(s_frame); /* who waits for a picture sees that it is over */
  }
  return ok;
}

static void stop_locked(void) {
  if (!s_owner) {
    return;
  }
  bool idle = halt();
  if (s_addr) {
    set_alt(0); /* the camera may rest */
  }
  if (idle) {
    for (int i = 0; i < 3; i++) {
      heap_caps_free(s_asm.buf[i]);
    }
    heap_caps_free(s_dma);
  } else {
    ESP_LOGE(TAG, "the stream doesn't stop: its memory stays taken");
  }
  portENTER_CRITICAL(&s_mux);
  memset(s_asm.buf, 0, sizeof(s_asm.buf));
  s_asm.ready = -1;
  portEXIT_CRITICAL(&s_mux);
  s_dma = NULL;
  s_streaming = false;
  s_owner = NULL;
}

/* The smallest packet setting that carries `payload` bytes a frame; with
 * `any`, else the largest we can take. */
static const uvc_alt_t *pick_alt(uint32_t payload, bool any) {
  const uvc_alt_t *fit = NULL, *largest = NULL;
  for (int i = 0; i < s_desc->n_alts; i++) {
    const uvc_alt_t *a = &s_desc->alts[i];
    if (a->mps > HCD_ISO_MPS_MAX) {
      continue;
    }
    if (a->mps >= payload && (!fit || a->mps < fit->mps)) {
      fit = a;
    }
    if (!largest || a->mps > largest->mps) {
      largest = a;
    }
  }
  return fit ? fit : any ? largest : NULL;
}

static esp_err_t start_locked(const uvc_mode_t *m) {
  uint16_t len = s_desc->bcd_uvc < 0x0110 ? 26 : s_desc->bcd_uvc < 0x0150 ? 34 : 48;
  uint32_t frame_size = 0, payload = 0;

  set_alt(0);
  if (!probe(m, m->interval, len, &frame_size, &payload)) {
    return s_addr ? ESP_FAIL : ESP_ERR_NOT_FOUND;
  }
  const uvc_alt_t *alt = pick_alt(payload, false);
  if (!alt && m->slowest > m->interval) { /* fewer pictures a second may fit */
    if (!probe(m, m->slowest, len, &frame_size, &payload)) {
      return ESP_FAIL;
    }
    alt = pick_alt(payload, false);
  }
  if (!alt) {
    /* Many cameras name their largest packet whatever the mode, and fill
     * smaller ones just as well. One that doesn't gives damaged pictures,
     * which are dropped. */
    alt = pick_alt(payload, true);
    if (!alt) {
      return ESP_ERR_NOT_SUPPORTED;
    }
    ESP_LOGW(TAG, "the camera wants packets of %lu bytes, trying %u", (unsigned long)payload, alt->mps);
  }
  uint32_t interval = get32(s_data + 4);
  if (!control(CLASS_SET, SET_CUR, VS_COMMIT, s_desc->itf, len)) {
    return s_addr ? ESP_FAIL : ESP_ERR_NOT_FOUND;
  }

  size_t raw = (size_t)m->w * m->h * 2, size = raw;
  if (m->mjpeg) { /* its own figure is often that of the raw picture: a byte a pixel is plenty */
    size = raw / 2 < JPEG_MIN ? JPEG_MIN : raw / 2;
    if (frame_size > 1024 && frame_size < size) {
      size = frame_size;
    }
  }
  uint8_t *b[3];
  bool have = true;
  for (int i = 0; i < 3; i++) {
    b[i] = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    have = have && b[i];
  }
  s_dma = heap_caps_aligned_alloc(4, 2 * HCD_ISO_MPS_MAX, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!have || !s_dma) {
    for (int i = 0; i < 3; i++) {
      heap_caps_free(b[i]);
    }
    heap_caps_free(s_dma);
    s_dma = NULL;
    return ESP_ERR_NO_MEM;
  }
  portENTER_CRITICAL(&s_mux);
  uvc_asm_init(&s_asm, b[0], b[1], b[2], size, m->mjpeg ? 0 : raw);
  portEXIT_CRITICAL(&s_mux);
  s_owner = xTaskGetCurrentTaskHandle();
  s_ep = alt->ep;
  s_mps = alt->mps;
  xSemaphoreTake(s_frame, 0);

  esp_err_t err = ESP_FAIL;
  if (set_alt(alt->alt)) {
    xSemaphoreTake(s_done, 0);
    s_iso_ok = false;
    s_streaming = true;
    if (!usb_host_defer(start_iso, NULL)) {
      s_streaming = false;
    } else if (xSemaphoreTake(s_done, pdMS_TO_TICKS(STOP_MS)) == pdTRUE && s_iso_ok) {
      err = ESP_OK;
    }
  }
  if (err != ESP_OK) {
    stop_locked();
    return err;
  }
  ESP_LOGI(TAG, "%s %ux%u, a picture every %lu ms, packets of %u (setting %u)", m->mjpeg ? "MJPEG" : "YUY2", m->w, m->h,
           (unsigned long)(interval / 10000), alt->mps, alt->alt);
  return ESP_OK;
}

/* ---- for programs ---------------------------------------------------------------- */

int usb_cam_modes(usb_cam_mode_t *out, int max) {
  if (!s_addr) {
    return 0;
  }
  int n = s_desc->n_modes < max ? s_desc->n_modes : max;
  for (int i = 0; i < n; i++) {
    const uvc_mode_t *m = &s_desc->modes[i];
    out[i] = (usb_cam_mode_t){
      .format = m->mjpeg ? USB_CAM_MJPEG : USB_CAM_YUY2,
      .width = m->w,
      .height = m->h,
      .format_index = m->format,
      .frame_index = m->frame,
      .interval = m->interval,
    };
  }
  return n;
}

esp_err_t usb_cam_start(const usb_cam_mode_t *mode) {
  init_once();
  esp_err_t err = ESP_ERR_NOT_FOUND;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_owner && s_owner != xTaskGetCurrentTaskHandle()) {
    err = ESP_ERR_INVALID_STATE;
  } else {
    stop_locked();
    for (int i = 0; s_addr && i < s_desc->n_modes; i++) {
      const uvc_mode_t *m = &s_desc->modes[i];
      if (m->format == mode->format_index && m->frame == mode->frame_index) {
        err = start_locked(m);
        break;
      }
    }
  }
  xSemaphoreGive(s_lock);
  return err;
}

int usb_cam_frame(uint8_t *buf, size_t size, uint32_t timeout_ms) {
  if (s_owner != xTaskGetCurrentTaskHandle()) {
    return -1;
  }
  TickType_t t0 = xTaskGetTickCount(), wait = pdMS_TO_TICKS(timeout_ms);
  for (;;) {
    size_t len = 0;
    portENTER_CRITICAL(&s_mux);
    const uint8_t *pic = s_streaming ? uvc_take(&s_asm, &len) : NULL;
    portEXIT_CRITICAL(&s_mux);
    if (pic) {
      bool fits = len <= size;
      if (fits) {
        memcpy(buf, pic, len);
      }
      portENTER_CRITICAL(&s_mux);
      uvc_release(&s_asm);
      portEXIT_CRITICAL(&s_mux);
      return fits ? (int)len : -1;
    }
    if (!s_streaming) {
      return -1;
    }
    TickType_t passed = xTaskGetTickCount() - t0;
    if (passed >= wait || xSemaphoreTake(s_frame, wait - passed) != pdTRUE) {
      return s_streaming ? 0 : -1;
    }
  }
}

size_t usb_cam_frame_max(void) {
  return s_owner ? s_asm.size : 0;
}

void usb_cam_stop(void) {
  usb_cam_release(xTaskGetCurrentTaskHandle());
}

void usb_cam_release(void *task) {
  if (!s_owner || s_owner != task) {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_owner == task) {
    stop_locked();
  }
  xSemaphoreGive(s_lock);
}

void usb_cam_stats(usb_cam_stats_t *out) {
  portENTER_CRITICAL(&s_mux);
  *out = (usb_cam_stats_t){
    .frames = s_asm.frames,
    .dropped = s_asm.dropped,
    .packets = s_asm.packets,
    .lost = s_asm.lost,
    .packet_size = s_mps,
  };
  portEXIT_CRITICAL(&s_mux);
}

/* ---- from the host's callbacks (usb_host.c) ----------------------------------------- */

void usb_cam_config(const uint8_t *cfg, uint16_t len) {
  if (!s_desc) {
    s_desc = heap_caps_calloc(1, sizeof(*s_desc), MALLOC_CAP_SPIRAM);
  }
  if (s_desc) {
    uvc_parse(s_desc, cfg, len);
  }
}

void usb_cam_mounted(uint8_t dev_addr) {
  if (!s_desc || !s_desc->found) {
    return;
  }
  init_once();
  ESP_LOGI(TAG, "UVC %x.%02x, %d modes, %d packet settings", s_desc->bcd_uvc >> 8, s_desc->bcd_uvc & 0xFF, s_desc->n_modes,
           s_desc->n_alts);
  for (int i = 0; i < s_desc->n_alts; i++) {
    ESP_LOGD(TAG, "setting %u: %u bytes", s_desc->alts[i].alt, s_desc->alts[i].mps);
  }
  if (s_desc->n_modes && s_desc->n_alts) {
    s_addr = dev_addr;
  } else {
    ESP_LOGW(TAG, "no MJPEG or YUY2 over an isochronous endpoint: can't be used");
  }
}

void usb_cam_gone(void) {
  if (!s_addr) {
    return;
  }
  s_addr = 0;
  hcd_iso_stop(RHPORT);
  s_streaming = false;
  /* whoever waits, for an answer or a picture, hears of it */
  s_req.ok = false;
  s_req.seq++;
  xSemaphoreGive(s_done);
  xSemaphoreGive(s_frame);
}

void usb_cam_detach(void) {
  init_once();
  xSemaphoreTake(s_lock, portMAX_DELAY);
  halt();
  s_addr = 0;
  xSemaphoreGive(s_lock);
}
