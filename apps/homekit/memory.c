/*
 * The heap of the code HomeKit is made of (the SDK, libsodium, the JSON and
 * QR libraries, the HTTP server): its malloc(), calloc() and realloc() are
 * these (-Dmalloc=hk_malloc ..., apps/Makefile), and they take PSRAM. The
 * board's internal RAM is short with Wi-Fi up, and the kernel ends the
 * program when it's nearly gone (exec.c); the accessory database, the
 * sessions and their buffers don't need to be there. free() is the usual
 * one: it frees either kind. Internal RAM is the fallback.
 */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

#define PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

void *hk_realloc(void *p, size_t size) {
  void *r = heap_caps_realloc(p, size, PSRAM);
  return r ? r : heap_caps_realloc(p, size, MALLOC_CAP_8BIT);
}

void *hk_malloc(size_t size) {
  return hk_realloc(NULL, size ? size : 1);
}

void *hk_calloc(size_t n, size_t size) {
  if (size && n > (size_t)-1 / size) {
    return NULL;
  }
  void *p = hk_malloc(n * size);
  if (p) {
    memset(p, 0, n * size);
  }
  return p;
}

/* SRP's modular multiply (mu_srp.c is built with
 * -Desp_mpi_mul_mpi_mod=hk_mpi_mul_mod): the firmware's would use the MPI
 * hardware, and internal RAM; this is HomeKit's own bignum (hk_bn_config.h). */
#include "mbedtls/bignum.h"

int hk_mpi_mul_mod(mbedtls_mpi *z, const mbedtls_mpi *x, const mbedtls_mpi *y, const mbedtls_mpi *m) {
  mbedtls_mpi t;
  mbedtls_mpi_init(&t);
  int ret = mbedtls_mpi_mul_mpi(&t, x, y);
  if (ret == 0) {
    ret = mbedtls_mpi_mod_mpi(z, &t, m);
  }
  mbedtls_mpi_free(&t);
  return ret;
}

/* What the bignum copy needs of mbedTLS's platform_util.c. */
void mbedtls_platform_zeroize(void *buf, size_t len) {
  volatile unsigned char *p = buf;
  while (len--) {
    *p++ = 0;
  }
}

void mbedtls_zeroize_and_free(void *buf, size_t len) {
  if (buf) {
    mbedtls_platform_zeroize(buf, len);
    free(buf);
  }
}
