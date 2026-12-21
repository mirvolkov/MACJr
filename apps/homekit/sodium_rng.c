/*
 * libsodium's random numbers from the ESP32-S3's hardware RNG, as
 * Espressif's libsodium component does it (port/randombytes_internal.h
 * makes this the default implementation).
 */
#include <stdlib.h>

#include "esp_random.h"
#include "randombytes_internal.h"

static const char *rng_name(void) {
  return "esp32s3";
}

const struct randombytes_implementation randombytes_esp32_implementation = {
    .implementation_name = rng_name,
    .random = esp_random,
    .stir = NULL,
    .uniform = NULL,
    .buf = esp_fill_random,
    .close = NULL,
};

/* libsodium's sodium/core.c is left out (sodium_init() would pull in
 * every algorithm's implementation picker); this is the one call of it
 * the rest needs: a misuse of the API is a bug, stop there. */
void sodium_misuse(void) {
  abort();
}
