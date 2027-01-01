#ifndef MACJR_HCD_ISO_H
#define MACJR_HCD_ISO_H

#include <stdbool.h>
#include <stdint.h>

/*
 * An isochronous IN stream on the DWC2 host, one packet every 1 ms frame:
 * what a full-speed camera sends, and what TinyUSB's own transfers can't
 * follow (each goes through its task before the next one is asked for).
 * The code, hcd_iso.inc, is compiled inside our copy of hcd_dwc2.c
 * (components/hal/usbdev/CMakeLists.txt).
 */

/* The largest packet our receive FIFO takes (CMakeLists.txt sizes it) */
#define HCD_ISO_MPS_MAX 848

/* A frame's packet, from the USB interrupt: `len` bytes, 0 for an empty
 * one, -1 when the frame's packet was lost. */
typedef void (*hcd_iso_cb_t)(const uint8_t *data, int len);

/* Start and stop, both on the core of the USB interrupt. `buf0` and `buf1`
 * are for DMA: internal memory, word aligned, `mps` bytes rounded up to a
 * word each; they are ours until hcd_iso_stop(). One stream at a time. */
bool hcd_iso_start(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr, uint16_t mps, uint8_t *buf0, uint8_t *buf1,
                   hcd_iso_cb_t cb);
void hcd_iso_stop(uint8_t rhport);

#endif
