/*
 * hcd_iso.h, included into our copy of hcd_dwc2.c, just before its
 * interrupt handler.
 *
 * Two channels take turns, one for the even frames and one for the odd
 * ones. At the start of frame f the channel that ran in f - 1 is read and
 * armed for f + 1, while the other, armed a frame ago, runs: the interrupt
 * has nearly a whole millisecond to come. Only the start-of-frame interrupt
 * is used; the channels' own stay masked, so TinyUSB never sees them.
 */
#include "hcd_iso.h"

#define ISO_STUCK 50 /* turns a channel may wait for its frame before it is halted */

static struct {
  volatile bool on;
  uint8_t ch[2]; /* for the even frames, for the odd ones */
  uint8_t late[2];
  bool armed[2];
  uint8_t *buf[2];
  uint32_t hcchar; /* of both, without the frame's parity and the enable bit */
  uint16_t mps;
  uint16_t frame; /* the last one seen */
  hcd_iso_cb_t cb;
} _iso;

static void iso_arm(dwc2_regs_t *dwc2, uint8_t i) {
  dwc2_channel_t *channel = &dwc2->channel[_iso.ch[i]];
  dwc2_channel_tsize_t hctsiz = {.value = 0};
  hctsiz.pid = HCTSIZ_PID_DATA0;
  hctsiz.packet_count = 1;
  hctsiz.xfer_size = _iso.mps;
  dwc2_channel_char_t hcchar = {.value = _iso.hcchar};
  hcchar.odd_frame = i;
  channel->hcchar = hcchar.value;
  channel->hcint = 0xFFFFFFFFU;
  channel->hctsiz = hctsiz.value;
  channel->hcdma = (uint32_t)_iso.buf[i];
  channel->hcchar = hcchar.value | HCCHAR_CHENA;
  _iso.armed[i] = true;
  _iso.late[i] = 0;
}

/* At the start of a frame. */
static void iso_sof(dwc2_regs_t *dwc2) {
  const uint16_t frame = (uint16_t)(dwc2->hfnum & 0x3FFF);
  const uint16_t passed = (uint16_t)((frame - _iso.frame) & 0x3FFF);
  if (passed == 0) {
    return;
  }
  _iso.frame = frame;
  if (passed > 1) {
    _iso.cb(NULL, -1); /* the interrupt was held up past a frame */
  }
  const uint8_t i = (frame + 1) & 1;
  dwc2_channel_t *channel = &dwc2->channel[_iso.ch[i]];
  if (_iso.armed[i]) {
    const uint32_t hcint = channel->hcint;
    if (!(hcint & HCINT_HALTED)) {
      /* it didn't get its frame: still armed for the next one like it */
      _iso.cb(NULL, -1);
      if (++_iso.late[i] >= ISO_STUCK) {
        _iso.late[i] = 0;
        channel->hcchar |= HCCHAR_CHDIS | HCCHAR_CHENA; /* halts, and is armed anew next time */
      }
      return;
    }
    if (hcint & HCINT_XFER_COMPLETE) {
      const dwc2_channel_tsize_t hctsiz = {.value = channel->hctsiz};
      const uint32_t left = hctsiz.xfer_size;
      _iso.cb(_iso.buf[i], left <= _iso.mps ? (int)(_iso.mps - left) : -1);
    } else {
      _iso.cb(NULL, -1);
    }
  }
  iso_arm(dwc2, i);
}

bool hcd_iso_start(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr, uint16_t mps, uint8_t *buf0, uint8_t *buf1,
                   hcd_iso_cb_t cb) {
  dwc2_regs_t *dwc2 = DWC2_REG(rhport);
  if (_iso.on || mps == 0 || mps > HCD_ISO_MPS_MAX || !dma_host_enabled(dwc2)) {
    return false;
  }
  hcd_int_disable(rhport);
  const uint8_t a = channel_alloc(dwc2);
  const uint8_t b = a < DWC2_CHANNEL_COUNT_MAX ? channel_alloc(dwc2) : TUSB_INDEX_INVALID_8;
  if (b >= DWC2_CHANNEL_COUNT_MAX) {
    if (a < DWC2_CHANNEL_COUNT_MAX) {
      channel_dealloc(dwc2, a);
    }
    hcd_int_enable(rhport);
    return false;
  }
  tu_memclr(&_iso, sizeof(_iso));
  _iso.ch[0] = a;
  _iso.ch[1] = b;
  _iso.buf[0] = buf0;
  _iso.buf[1] = buf1;
  _iso.mps = mps;
  _iso.cb = cb;
  dwc2_channel_char_t hcchar = {.value = 0};
  hcchar.ep_size = mps;
  hcchar.ep_num = tu_edpt_number(ep_addr);
  hcchar.ep_dir = TUSB_DIR_IN;
  hcchar.ep_type = HCCHAR_EPTYPE_ISOCHRONOUS;
  hcchar.err_multi_count = 1; /* transactions a frame */
  hcchar.dev_addr = dev_addr;
  _iso.hcchar = hcchar.value;
  for (uint8_t i = 0; i < 2; i++) {
    dwc2_channel_t *channel = &dwc2->channel[_iso.ch[i]];
    channel->hcintmsk = 0;
    channel->hcsplt = 0;
    dwc2->haintmsk &= ~TU_BIT(_iso.ch[i]);
  }
  _iso.frame = (uint16_t)(dwc2->hfnum & 0x3FFF);
  _iso.on = true;
  dwc2->gintsts = GINTSTS_SOF;
  dwc2->gintmsk |= GINTMSK_SOFM; /* handle_sof_irq() leaves it on while _iso.on */
  hcd_int_enable(rhport);
  return true;
}

void hcd_iso_stop(uint8_t rhport) {
  dwc2_regs_t *dwc2 = DWC2_REG(rhport);
  if (!_iso.on) {
    return;
  }
  hcd_int_disable(rhport);
  _iso.on = false;
  hcd_int_enable(rhport);
  /* the DMA must be through with the buffers: an armed channel halts by the
   * end of its next frame, or as it is told to */
  for (uint8_t i = 0; i < 2; i++) {
    dwc2_channel_t *channel = &dwc2->channel[_iso.ch[i]];
    if (_iso.armed[i] && !(channel->hcint & HCINT_HALTED)) {
      channel->hcchar |= HCCHAR_CHDIS | HCCHAR_CHENA;
      for (int ms = 0; ms < 5 && !(channel->hcint & HCINT_HALTED); ms++) {
        vTaskDelay(pdMS_TO_TICKS(1));
      }
    }
    channel->hcint = 0xFFFFFFFFU;
    hcd_int_disable(rhport);
    channel_dealloc(dwc2, _iso.ch[i]);
    hcd_int_enable(rhport);
  }
}
