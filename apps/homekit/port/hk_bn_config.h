/*
 * mbedTLS's configuration for HomeKit's own copy of its bignum code
 * (apps/Makefile, HK_BN): ESP-IDF's, without the hardware MPI paths. The
 * firmware's bignum takes its memory from internal RAM, and SRP-3072 in
 * pair setup needs some 25 KB of it, more than the board has to spare
 * with Wi-Fi up; this copy is software only and allocates from PSRAM
 * (-Dmbedtls_calloc=hk_calloc, homekit/memory.c). SRP's exponents are
 * short (256-512 bits), so it's quick enough.
 */
#include "mbedtls/esp_config.h"

#undef MBEDTLS_MPI_EXP_MOD_ALT
#undef MBEDTLS_MPI_EXP_MOD_ALT_FALLBACK
#undef MBEDTLS_MPI_MUL_MPI_ALT
