/*
 * HOMEKIT.ELF's own parts, shared between its files.
 */
#ifndef HOMEKIT_H
#define HOMEKIT_H

#include <stddef.h>

#include "macjr.h"

/* The board's host name for mDNS, without ".local": "macjr-a1b2c3", the
 * last three bytes of its Wi-Fi MAC. */
void homekit_host_name(char *out, size_t max);

/* Ends keystore.c's flash task, after hap_stop(). */
void homekit_flash_stop(void);

#endif
