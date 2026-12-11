/* espsdr internals shared by the RX, TX and glue files. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* The 64 KB internal SRAM bank both engines use (reserved in espsdr.c). */
#define ESPSDR_BANK_BASE 0x3fcd0000u
#define ESPSDR_BANK_END 0x3fce0000u
#define ESPSDR_BANK ((volatile uint32_t *)ESPSDR_BANK_BASE)

/* Bits 0..3 hand one of the four 64 KB banks at 0x3fcb0000.. to the radio;
 * 4 (bank 2) is ours. 0 gives the CPU its memory back. */
#define ESPSDR_BANK_SELECT_REG 0x600c101cu
#define ESPSDR_BANK_SELECT 4u

/* ADC sample dump engine (RX). bit 31 run, bits 0..15 ring length. */
#define ESPSDR_DUMP_CTRL_REG 0x60033d5cu

static inline void espsdr_fence(void) { __asm__ volatile("memw" ::: "memory"); }

/* espsdr.c: report a step to the program's trace hook (and the log). */
void espsdr_trace(const char *step);

/* espsdr_tx.c: PHY bring-up in RF test mode, and its teardown. */
esp_err_t espsdr_phy_up(void);
void espsdr_phy_down(void);

/* espsdr_rx.c */
esp_err_t espsdr_rx_setup(void);  /* full receive configuration with a retune */
void espsdr_rx_release(void);     /* park, hand gain stages and PLL back */
/* Tune the RF PLL to `hz` (the 5/6 mode below 2.21 GHz) and keep it owned
 * by software, for the transmitter; espsdr_rx_release() gives it back. */
esp_err_t espsdr_pll_set(uint32_t hz);
