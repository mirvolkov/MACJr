/*
 * Settings for the HomeKit SDK, libsodium and IDF's HTTP server as they
 * are compiled into HOMEKIT.ELF (apps/Makefile includes this file first in
 * each of their sources). In a firmware build these come from Kconfig;
 * the firmware's sdkconfig.h doesn't know them.
 */
#ifndef HOMEKIT_HAP_PORT_H
#define HOMEKIT_HAP_PORT_H

/* esp-homekit-sdk (its Kconfig defaults, fewer sockets: lwIP has 16 for
 * the whole board, and sshd needs some) */
#define CONFIG_HAP_HTTP_STACK_SIZE        12288
#define CONFIG_HAP_HTTP_SERVER_PORT       80
#define CONFIG_HAP_HTTP_CONTROL_PORT      32859
#define CONFIG_HAP_HTTP_MAX_OPEN_SOCKETS  4
#define CONFIG_HAP_HTTP_MAX_URI_HANDLERS  16
#define CONFIG_HAP_PLATFORM_DEF_NVS_RUNTIME_PARTITION "nvs"
#define CONFIG_HAP_PLATFORM_DEF_NVS_FACTORY_PARTITION "factory_nvs"
#define CONFIG_MFI_DEBUG_LEVEL_INIT       2 /* errors only (esp_mfi_debug.h) */
#define MFI_VER "4.0-613f0a7"               /* HAP_SDK_VER-commit, as its CMakeLists makes it */

/* libsodium: what its CMake build defines */
#define CONFIGURED 1
#define NATIVE_LITTLE_ENDIAN 1
#define HAVE_WEAK_SYMBOLS 1
#define __STDC_LIMIT_MACROS 1
#define __STDC_CONSTANT_MACROS 1

#endif
