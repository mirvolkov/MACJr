/*
 * The firmware functions a program loaded from the SD card may call,
 * bound by name when the program is loaded. The loader's own libc table
 * (CONFIG_ELF_LOADER_LIBC_SYMBOLS: malloc, free, memcpy, memset, strlen,
 * strchr, strtod, printf, ...) comes on top of these.
 *
 * A program that needs something not listed here fails to load with
 * "Can't find symbol"; add the function to the right group below.
 * EXEC_EXPORT_AS() entries stand in for libc/FreeRTOS calls of the same
 * name (see exec_exports.h).
 */
#include "exec.h"
#include "exec_exports.h"

#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/termios.h>
#include <time.h>
#include <unistd.h>

#include "db.h"
#include "logdev.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_pthread.h"
#include "private/elf_symbol.h"

/* libgcc's 64-bit helpers (no header declares them) */
extern long long __divdi3(long long, long long);
extern long long __moddi3(long long, long long);
extern unsigned long long __udivdi3(unsigned long long, unsigned long long);
extern unsigned long long __umoddi3(unsigned long long, unsigned long long);
extern long long __ashldi3(long long, int);
extern long long __ashrdi3(long long, int);
extern long long __lshrdi3(long long, int);
#include "esp_flash.h"
#include "esp_log.h"
/* upython's machine module: Pin, PWM, ADC (MicroPython's esp32 port code) */
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_clk_tree.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "hal/ledc_periph.h"
#include "esp_system.h"
/* upython's numpy fast paths (apps/upython/ulab_fast.c) */
#include "dsps_dotprod.h"
#include "dspm_mult.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ir_rx.h"
#include "keyboard.h"
#include "mouse.h"
#include "ir_tx.h"
#include "uart_port.h"
#include "macjr.h"
#include "mic.h"
#include "monitor.h"
#include "net.h"

/* built-in font (components/hal/display/tty/src/font_builtin.c) */
extern const unsigned char macjr_font_builtin_8x16[256][16];
#include "png.h"
#include "sdcard.h"
#include "sdr.h"
#include "speaker.h"
#include "tty/list.h"
#include "tty/window.h"
#include "usbdev.h"
/* programs with a network stack of their own (HOMEKIT.ELF) */
#include <assert.h>
#include <strings.h>
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/queue.h"
#include "freertos/timers.h"
#include "lwip/inet.h"
#include "lwip/ip4_addr.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"

const struct esp_elfsym g_exec_exports[] = {
  /* MacJr API (sdk/include/macjr.h) */
  ESP_ELFSYM_EXPORT(sys_getkey),
  EXEC_EXPORT_AS(keyboard_key_down, exec_keyboard_key_down),
  ESP_ELFSYM_EXPORT(sys_millis),
  ESP_ELFSYM_EXPORT(sys_delay),
  ESP_ELFSYM_EXPORT(sys_cpu),
  ESP_ELFSYM_EXPORT(sys_exit),
  ESP_ELFSYM_EXPORT(sys_spawn),
  ESP_ELFSYM_EXPORT(sys_wait),
  ESP_ELFSYM_EXPORT(sys_kill),
  ESP_ELFSYM_EXPORT(sys_getpid),
  ESP_ELFSYM_EXPORT(sys_getppid),
  ESP_ELFSYM_EXPORT(sys_spawn_ex),
  ESP_ELFSYM_EXPORT(sys_waitpid),
  ESP_ELFSYM_EXPORT(sys_pipe),
  ESP_ELFSYM_EXPORT(sys_dup),
  ESP_ELFSYM_EXPORT(sys_procs),
  ESP_ELFSYM_EXPORT(sys_onstate),
  EXEC_EXPORT_AS(sys_params, exec_params),
  ESP_ELFSYM_EXPORT(sys_pty_open),
  ESP_ELFSYM_EXPORT(sys_pty_spawn),
  ESP_ELFSYM_EXPORT(sys_pty_key),
  ESP_ELFSYM_EXPORT(sys_pty_close),

  /* tty (tty/tty.h) */
  ESP_ELFSYM_EXPORT(macjr_tty_write),
  ESP_ELFSYM_EXPORT(macjr_tty_header),
  ESP_ELFSYM_EXPORT(macjr_tty_winsize),
  ESP_ELFSYM_EXPORT(macjr_tty_vc),
  ESP_ELFSYM_EXPORT(macjr_font_builtin_8x16),
  ESP_ELFSYM_EXPORT(macjr_tty_display),
  ESP_ELFSYM_EXPORT(macjr_tty_front),
  ESP_ELFSYM_EXPORT(macjr_display_flush),
  ESP_ELFSYM_EXPORT(macjr_tty_list_init),
  ESP_ELFSYM_EXPORT(macjr_tty_list_set_count),
  ESP_ELFSYM_EXPORT(macjr_tty_list_move),
  ESP_ELFSYM_EXPORT(macjr_tty_list_draw),
  ESP_ELFSYM_EXPORT(macjr_tty_list_scroll),
  ESP_ELFSYM_EXPORT(macjr_tty_list_draw_view),
  ESP_ELFSYM_EXPORT(macjr_tty_window_center),
  ESP_ELFSYM_EXPORT(macjr_tty_window_draw),
  ESP_ELFSYM_EXPORT(macjr_tty_window_text),

  /* input: the pointer (mouse.h), keys typed for the board (keyboard.h) */
  ESP_ELFSYM_EXPORT(mouse_post),
  ESP_ELFSYM_EXPORT(mouse_get),
  ESP_ELFSYM_EXPORT(mouse_flush),
  ESP_ELFSYM_EXPORT(keyboard_inject),

  /* system monitor */
  EXEC_EXPORT_AS(monitor_is_open, exec_monitor_is_open), /* false on a remote terminal */
  ESP_ELFSYM_EXPORT(monitor_set_enabled),
  ESP_ELFSYM_EXPORT(monitor_temperature),
  ESP_ELFSYM_EXPORT(ulTaskGetIdleRunTimeCounterForCore), /* MONITOR's CPU load */
  ESP_ELFSYM_EXPORT(heap_caps_get_total_size),
  ESP_ELFSYM_EXPORT(sdcard_info),

  /* board HALs */
  ESP_ELFSYM_EXPORT(db_create),
  ESP_ELFSYM_EXPORT(db_read),
  ESP_ELFSYM_EXPORT(db_update),
  ESP_ELFSYM_EXPORT(db_list),
  ESP_ELFSYM_EXPORT(db_listen),

  /* the system log (/dev/log: open, read, write, select through the
   * calls below; log_open() and log_read() are inline) */
  ESP_ELFSYM_EXPORT(log_write),
  ESP_ELFSYM_EXPORT(log_vwrite),
  ESP_ELFSYM_EXPORT(log_level_char),
  ESP_ELFSYM_EXPORT(speaker_write),
  ESP_ELFSYM_EXPORT(speaker_beep),
  ESP_ELFSYM_EXPORT(speaker_set_sample_rate),
  ESP_ELFSYM_EXPORT(speaker_sample_rate),
  ESP_ELFSYM_EXPORT(speaker_channel_name),
  ESP_ELFSYM_EXPORT(speaker_set_volume),
  ESP_ELFSYM_EXPORT(speaker_volume),
  ESP_ELFSYM_EXPORT(speaker_set_mute),
  ESP_ELFSYM_EXPORT(speaker_muted),
  ESP_ELFSYM_EXPORT(speaker_save_volume),
  ESP_ELFSYM_EXPORT(ir_rx_read),
  ESP_ELFSYM_EXPORT(ir_rx_last_burst),
  ESP_ELFSYM_EXPORT(ir_proto_name),
  ESP_ELFSYM_EXPORT(ir_tx_send),
  ESP_ELFSYM_EXPORT(ir_tx_send_raw),
  /* the UARTs (components/hal/uart; upython's machine.UART,
   * DB9_CONTROL); a port a program opens is given back when it ends */
  EXEC_EXPORT_AS(uart_port_open, exec_uart_port_open),
  ESP_ELFSYM_EXPORT(uart_port_close), /* deinit(): given back now */
  ESP_ELFSYM_EXPORT(uart_port_is_open),
  ESP_ELFSYM_EXPORT(uart_port_set_pins),
  ESP_ELFSYM_EXPORT(uart_port_get_pins),
  ESP_ELFSYM_EXPORT(uart_port_set_format),
  ESP_ELFSYM_EXPORT(uart_port_get_format),
  ESP_ELFSYM_EXPORT(uart_port_set_inverse),
  ESP_ELFSYM_EXPORT(uart_port_inverse),
  ESP_ELFSYM_EXPORT(uart_port_set_flow),
  ESP_ELFSYM_EXPORT(uart_port_flow),
  ESP_ELFSYM_EXPORT(uart_port_set_rts),
  ESP_ELFSYM_EXPORT(uart_port_rts),
  ESP_ELFSYM_EXPORT(uart_port_cts),
  ESP_ELFSYM_EXPORT(uart_port_level),
  ESP_ELFSYM_EXPORT(uart_port_available),
  ESP_ELFSYM_EXPORT(uart_port_read),
  ESP_ELFSYM_EXPORT(uart_port_flush_input),
  ESP_ELFSYM_EXPORT(uart_port_write),
  ESP_ELFSYM_EXPORT(uart_port_tx_done),
  ESP_ELFSYM_EXPORT(net_wifi_scan),
  ESP_ELFSYM_EXPORT(net_wifi_connect),
  ESP_ELFSYM_EXPORT(net_wifi_disconnect),
  ESP_ELFSYM_EXPORT(net_wifi_status),
  ESP_ELFSYM_EXPORT(net_wifi_rssi),
  ESP_ELFSYM_EXPORT(net_ntp_sync),
  ESP_ELFSYM_EXPORT(net_wifi_mac),
  ESP_ELFSYM_EXPORT(net_sniff_start),
  ESP_ELFSYM_EXPORT(net_sniff_set_channel),
  ESP_ELFSYM_EXPORT(net_sniff_read),
  ESP_ELFSYM_EXPORT(net_sniff_stop),
  ESP_ELFSYM_EXPORT(mic_init),
  ESP_ELFSYM_EXPORT(mic_uac_start),
  ESP_ELFSYM_EXPORT(sdr_init),
  ESP_ELFSYM_EXPORT(sdr_set_freq),
  ESP_ELFSYM_EXPORT(sdr_gen_init),
  ESP_ELFSYM_EXPORT(sdr_gen_set_freq),
  ESP_ELFSYM_EXPORT(sdr_gen_enable),
  EXEC_EXPORT_AS(sdcard_open_raw, exec_sdcard_open_raw),
  ESP_ELFSYM_EXPORT(sdcard_is_hidden), /* the shell's (EXPLORER) Explorer window leaves them out, as the navigator */
  ESP_ELFSYM_EXPORT(usbdev_start),
  ESP_ELFSYM_EXPORT(usbdev_msc_set_card),
  ESP_ELFSYM_EXPORT(usbdev_msc_status),
  ESP_ELFSYM_EXPORT(png_decode_file),
  ESP_ELFSYM_EXPORT(jpeg_decode_file),
  ESP_ELFSYM_EXPORT(jpeg_decode_mem),
  ESP_ELFSYM_EXPORT(usb_host_active),
  ESP_ELFSYM_EXPORT(usb_host_device),
  ESP_ELFSYM_EXPORT(usb_flash_state),
  ESP_ELFSYM_EXPORT(usb_flash_is_hidden),
  ESP_ELFSYM_EXPORT(usb_cam_modes),
  EXEC_EXPORT_AS(usb_cam_start, exec_usb_cam_start),
  ESP_ELFSYM_EXPORT(usb_cam_frame),
  ESP_ELFSYM_EXPORT(usb_cam_frame_max),
  EXEC_EXPORT_AS(usb_cam_stop, exec_usb_cam_stop),
  ESP_ELFSYM_EXPORT(usb_cam_stats),

  /* ESP-IDF / FreeRTOS */
  ESP_ELFSYM_EXPORT(esp_log),
  ESP_ELFSYM_EXPORT(esp_log_timestamp),
  ESP_ELFSYM_EXPORT(esp_err_to_name),
  ESP_ELFSYM_EXPORT(esp_timer_get_time),
  EXEC_EXPORT_AS(vTaskDelay, exec_vTaskDelay),
  ESP_ELFSYM_EXPORT(esp_flash_get_size),
  ESP_ELFSYM_EXPORT(esp_get_free_heap_size),
  ESP_ELFSYM_EXPORT(heap_caps_get_free_size), /* free internal SRAM / PSRAM (upython macjr.mem()) */

  /* POSIX files (VFS) */
  EXEC_EXPORT_AS(open, exec_open),
  EXEC_EXPORT_AS(close, exec_close),
  EXEC_EXPORT_AS(read, exec_read),
  EXEC_EXPORT_AS(write, exec_write),
  ESP_ELFSYM_EXPORT(mkdir),
  ESP_ELFSYM_EXPORT(rmdir),
  ESP_ELFSYM_EXPORT(unlink),
  ESP_ELFSYM_EXPORT(rename),
  ESP_ELFSYM_EXPORT(fcntl),
  ESP_ELFSYM_EXPORT(stat),
  ESP_ELFSYM_EXPORT(fstat),
  ESP_ELFSYM_EXPORT(opendir),
  ESP_ELFSYM_EXPORT(readdir),
  ESP_ELFSYM_EXPORT(closedir),
  EXEC_EXPORT_AS(select, exec_select),
  /* devices as on Linux: /dev/uart, /dev/i2c, /dev/spi (hwdev.h) */
  EXEC_EXPORT_AS(ioctl, exec_ioctl),
  EXEC_EXPORT_AS(tcgetattr, exec_tcgetattr),
  EXEC_EXPORT_AS(tcsetattr, exec_tcsetattr),
  EXEC_EXPORT_AS(tcdrain, exec_tcdrain),
  EXEC_EXPORT_AS(tcflush, exec_tcflush),
  EXEC_EXPORT_AS(tcsendbreak, exec_tcsendbreak),
  ESP_ELFSYM_EXPORT(cfgetispeed),
  ESP_ELFSYM_EXPORT(cfgetospeed),
  ESP_ELFSYM_EXPORT(cfsetispeed),
  ESP_ELFSYM_EXPORT(cfsetospeed),

  /* process control */
  EXEC_EXPORT_AS(usleep, exec_usleep),
  EXEC_EXPORT_AS(sleep, exec_sleep),
  EXEC_EXPORT_AS(exit, exec_exit),
  EXEC_EXPORT_AS(atexit, exec_atexit), /* run at the process's end, however it ends */

  /* libgcc: 64-bit arithmetic for programs built on the board by CC.ELF
   * (programs built by GCC link their own copy) */
  ESP_ELFSYM_EXPORT(__divdi3),
  ESP_ELFSYM_EXPORT(__moddi3),
  ESP_ELFSYM_EXPORT(__udivdi3),
  ESP_ELFSYM_EXPORT(__umoddi3),
  ESP_ELFSYM_EXPORT(__ashldi3),
  ESP_ELFSYM_EXPORT(__ashrdi3),
  ESP_ELFSYM_EXPORT(__lshrdi3),

  /* for CC.ELF: its memory in PSRAM, the C library TinyCC uses, and the
   * firmware's symbol table to check a program's imports against */
  ESP_ELFSYM_EXPORT(heap_caps_realloc),
  ESP_ELFSYM_EXPORT(heap_caps_free),
  ESP_ELFSYM_EXPORT(elf_find_sym),
  ESP_ELFSYM_EXPORT(esp_pthread_get_default_config),
  ESP_ELFSYM_EXPORT(esp_pthread_set_cfg),
  EXEC_EXPORT_AS(lseek, exec_lseek),
  ESP_ELFSYM_EXPORT(qsort),
  ESP_ELFSYM_EXPORT(sprintf),
  ESP_ELFSYM_EXPORT(strstr),
  ESP_ELFSYM_EXPORT(strcat),
  ESP_ELFSYM_EXPORT(strtoull),
  ESP_ELFSYM_EXPORT(strtof),
  ESP_ELFSYM_EXPORT(strtold),
  ESP_ELFSYM_EXPORT(ldexpl),
  ESP_ELFSYM_EXPORT(time),
  ESP_ELFSYM_EXPORT(localtime),

  /* stdio on the program's tty (/dev/tty), not the serial console */
  EXEC_EXPORT_AS(printf, exec_printf),
  EXEC_EXPORT_AS(vprintf, exec_vprintf),
  EXEC_EXPORT_AS(puts, exec_puts),
  EXEC_EXPORT_AS(putchar, exec_putchar),

  /* C library missing from the loader's table */
  ESP_ELFSYM_EXPORT(snprintf),
  ESP_ELFSYM_EXPORT(vsnprintf),
  ESP_ELFSYM_EXPORT(atoi),
  ESP_ELFSYM_EXPORT(strtoul),
  ESP_ELFSYM_EXPORT(strcpy),
  ESP_ELFSYM_EXPORT(memmove),
  ESP_ELFSYM_EXPORT(memcmp),
  ESP_ELFSYM_EXPORT(strncmp),
  ESP_ELFSYM_EXPORT(strncpy),
  ESP_ELFSYM_EXPORT(strdup),
  ESP_ELFSYM_EXPORT(strspn),

  /* math — basic set (the MK-52) plus the full C99 libm needed by MicroPython */
  ESP_ELFSYM_EXPORT(sin),
  ESP_ELFSYM_EXPORT(cos),
  ESP_ELFSYM_EXPORT(tan),
  ESP_ELFSYM_EXPORT(asin),
  ESP_ELFSYM_EXPORT(acos),
  ESP_ELFSYM_EXPORT(atan),
  ESP_ELFSYM_EXPORT(atan2),
  ESP_ELFSYM_EXPORT(sinh),
  ESP_ELFSYM_EXPORT(cosh),
  ESP_ELFSYM_EXPORT(tanh),
  ESP_ELFSYM_EXPORT(asinh),
  ESP_ELFSYM_EXPORT(acosh),
  ESP_ELFSYM_EXPORT(atanh),
  ESP_ELFSYM_EXPORT(exp),
  ESP_ELFSYM_EXPORT(exp2),
  ESP_ELFSYM_EXPORT(expm1),
  ESP_ELFSYM_EXPORT(log),
  ESP_ELFSYM_EXPORT(log2),
  ESP_ELFSYM_EXPORT(log10),
  ESP_ELFSYM_EXPORT(log1p),
  ESP_ELFSYM_EXPORT(pow),
  ESP_ELFSYM_EXPORT(sqrt),
  ESP_ELFSYM_EXPORT(cbrt),
  ESP_ELFSYM_EXPORT(fabs),
  ESP_ELFSYM_EXPORT(ceil),
  ESP_ELFSYM_EXPORT(floor),
  ESP_ELFSYM_EXPORT(trunc),
  ESP_ELFSYM_EXPORT(round),
  ESP_ELFSYM_EXPORT(nearbyint),
  ESP_ELFSYM_EXPORT(fmod),
  ESP_ELFSYM_EXPORT(modf),
  ESP_ELFSYM_EXPORT(frexp),
  ESP_ELFSYM_EXPORT(ldexp),
  ESP_ELFSYM_EXPORT(copysign),
  ESP_ELFSYM_EXPORT(hypot),
  /* special functions: upython's math.erf/gamma/lgamma and scipy.special */
  ESP_ELFSYM_EXPORT(erf),
  ESP_ELFSYM_EXPORT(erfc),
  ESP_ELFSYM_EXPORT(lgamma),
  ESP_ELFSYM_EXPORT(tgamma),
  /* the float32 versions: upython's float is single precision (the FPU's) */
  ESP_ELFSYM_EXPORT(sinf),
  ESP_ELFSYM_EXPORT(cosf),
  ESP_ELFSYM_EXPORT(tanf),
  ESP_ELFSYM_EXPORT(asinf),
  ESP_ELFSYM_EXPORT(acosf),
  ESP_ELFSYM_EXPORT(atanf),
  ESP_ELFSYM_EXPORT(atan2f),
  ESP_ELFSYM_EXPORT(sinhf),
  ESP_ELFSYM_EXPORT(coshf),
  ESP_ELFSYM_EXPORT(tanhf),
  ESP_ELFSYM_EXPORT(asinhf),
  ESP_ELFSYM_EXPORT(acoshf),
  ESP_ELFSYM_EXPORT(atanhf),
  ESP_ELFSYM_EXPORT(expf),
  ESP_ELFSYM_EXPORT(expm1f),
  ESP_ELFSYM_EXPORT(logf),
  ESP_ELFSYM_EXPORT(log2f),
  ESP_ELFSYM_EXPORT(log10f),
  ESP_ELFSYM_EXPORT(powf),
  ESP_ELFSYM_EXPORT(sqrtf),
  ESP_ELFSYM_EXPORT(ceilf),
  ESP_ELFSYM_EXPORT(floorf),
  ESP_ELFSYM_EXPORT(truncf),
  ESP_ELFSYM_EXPORT(roundf),
  ESP_ELFSYM_EXPORT(nearbyintf),
  ESP_ELFSYM_EXPORT(fmodf),
  ESP_ELFSYM_EXPORT(modff),
  ESP_ELFSYM_EXPORT(frexpf),
  ESP_ELFSYM_EXPORT(ldexpf),
  ESP_ELFSYM_EXPORT(erff),
  ESP_ELFSYM_EXPORT(erfcf),
  ESP_ELFSYM_EXPORT(lgammaf),
  ESP_ELFSYM_EXPORT(tgammaf),

  /* esp-dsp, for upython's numpy fast paths (apps/upython/ulab_fast.c):
   * the ESP32-S3 versions, which fall back to plain FPU code themselves */
  ESP_ELFSYM_EXPORT(dspm_mult_f32_aes3),
  ESP_ELFSYM_EXPORT(dsps_dotprod_f32_aes3),

  /* the hardware for upython's machine module (Pin, PWM, ADC): the ESP-IDF
   * calls MicroPython's esp32 port makes, which it runs as written; what a
   * program takes (ADC units, PWM channels) through exec_hw.c, which gives
   * it back when the program ends */
  ESP_ELFSYM_EXPORT(gpio_get_io_config),
  ESP_ELFSYM_EXPORT(gpio_get_level),
  ESP_ELFSYM_EXPORT(gpio_set_level),
  ESP_ELFSYM_EXPORT(gpio_set_direction),
  ESP_ELFSYM_EXPORT(gpio_set_drive_capability),
  ESP_ELFSYM_EXPORT(gpio_pullup_en),
  ESP_ELFSYM_EXPORT(gpio_pullup_dis),
  ESP_ELFSYM_EXPORT(gpio_pulldown_en),
  ESP_ELFSYM_EXPORT(gpio_pulldown_dis),
  ESP_ELFSYM_EXPORT(gpio_hold_en),
  ESP_ELFSYM_EXPORT(gpio_hold_dis),
  ESP_ELFSYM_EXPORT(gpio_sleep_sel_en),
  ESP_ELFSYM_EXPORT(gpio_sleep_sel_dis),
  ESP_ELFSYM_EXPORT(rtc_gpio_is_valid_gpio),
  ESP_ELFSYM_EXPORT(rtc_gpio_deinit),
  ESP_ELFSYM_EXPORT(esp_rom_gpio_pad_select_gpio),
  ESP_ELFSYM_EXPORT(esp_rom_gpio_connect_out_signal),
  ESP_ELFSYM_EXPORT(esp_rom_delay_us),
  ESP_ELFSYM_EXPORT(esp_clk_tree_src_get_freq_hz),
  ESP_ELFSYM_EXPORT(ledc_timer_config),
  ESP_ELFSYM_EXPORT(ledc_timer_pause),
  ESP_ELFSYM_EXPORT(ledc_timer_rst),
  EXEC_EXPORT_AS(ledc_channel_config, exec_ledc_channel_config), /* stopped at the end */
  ESP_ELFSYM_EXPORT(ledc_find_suitable_duty_resolution),
  ESP_ELFSYM_EXPORT(ledc_get_duty),
  ESP_ELFSYM_EXPORT(ledc_set_duty),
  ESP_ELFSYM_EXPORT(ledc_update_duty),
  ESP_ELFSYM_EXPORT(ledc_get_freq),
  ESP_ELFSYM_EXPORT(ledc_set_freq),
  ESP_ELFSYM_EXPORT(ledc_stop),
  ESP_ELFSYM_EXPORT(ledc_periph_signal), /* data: the LEDC output signals */
  EXEC_EXPORT_AS(adc_oneshot_new_unit, exec_adc_oneshot_new_unit), /* freed at the end */
  EXEC_EXPORT_AS(adc_oneshot_del_unit, exec_adc_oneshot_del_unit),
  ESP_ELFSYM_EXPORT(adc_oneshot_config_channel),
  ESP_ELFSYM_EXPORT(adc_oneshot_read),
  EXEC_EXPORT_AS(adc_cali_create_scheme_curve_fitting, exec_adc_cali_create_scheme_curve_fitting),
  ESP_ELFSYM_EXPORT(adc_cali_raw_to_voltage),

  /* For programs that bring a network service of their own (HOMEKIT.ELF:
   * the HomeKit SDK, libsodium and ESP-IDF's HTTP server, compiled into the
   * program). Sockets come from the loader's table (lwip_socket, ...);
   * close() and select() are the ones above. Tasks a program starts are
   * its own (exec_xTaskCreatePinnedToCore()): deleted if still there
   * when it ends. */
  EXEC_EXPORT_AS(xTaskCreatePinnedToCore, exec_xTaskCreatePinnedToCore),
  EXEC_EXPORT_AS(xTaskCreatePinnedToCoreWithCaps, exec_xTaskCreatePinnedToCoreWithCaps),
  EXEC_EXPORT_AS(vTaskDelete, exec_vTaskDelete),
  EXEC_EXPORT_AS(vTaskDeleteWithCaps, exec_vTaskDeleteWithCaps),
  ESP_ELFSYM_EXPORT(xTaskGetCurrentTaskHandle),
  ESP_ELFSYM_EXPORT(xTaskGetTickCount),
  ESP_ELFSYM_EXPORT(xPortInIsrContext),
  ESP_ELFSYM_EXPORT(xQueueGenericCreate),
  ESP_ELFSYM_EXPORT(xQueueCreateMutex),
  ESP_ELFSYM_EXPORT(xQueueSemaphoreTake),
  ESP_ELFSYM_EXPORT(xQueueGenericSend),
  ESP_ELFSYM_EXPORT(xQueueGenericSendFromISR),
  ESP_ELFSYM_EXPORT(xQueueReceive),
  ESP_ELFSYM_EXPORT(vQueueDelete),
  ESP_ELFSYM_EXPORT(xTimerCreate),
  ESP_ELFSYM_EXPORT(xTimerGenericCommand),
  ESP_ELFSYM_EXPORT(pvTimerGetTimerID),
  ESP_ELFSYM_EXPORT(esp_random),
  ESP_ELFSYM_EXPORT(esp_fill_random),
  ESP_ELFSYM_EXPORT(esp_read_mac),
  ESP_ELFSYM_EXPORT(esp_rom_printf),
  ESP_ELFSYM_EXPORT(_esp_error_check_failed),
  ESP_ELFSYM_EXPORT(abort),
  ESP_ELFSYM_EXPORT(__assert_func),
  ESP_ELFSYM_EXPORT(memchr),
  ESP_ELFSYM_EXPORT(strncasecmp),
  ESP_ELFSYM_EXPORT(strsep),
  ESP_ELFSYM_EXPORT(strtoll),
  /* lwIP sockets: the loader's own table of these (its ESP-IDF symbols)
   * is off (CONFIG_ELF_LOADER_ESPIDF_SYMBOLS) */
  ESP_ELFSYM_EXPORT(lwip_socket),
  ESP_ELFSYM_EXPORT(lwip_bind),
  ESP_ELFSYM_EXPORT(lwip_listen),
  ESP_ELFSYM_EXPORT(lwip_accept),
  ESP_ELFSYM_EXPORT(lwip_connect),
  ESP_ELFSYM_EXPORT(lwip_recv),
  ESP_ELFSYM_EXPORT(lwip_recvfrom),
  ESP_ELFSYM_EXPORT(lwip_send),
  ESP_ELFSYM_EXPORT(lwip_sendto),
  ESP_ELFSYM_EXPORT(lwip_setsockopt),
  ESP_ELFSYM_EXPORT(lwip_getsockopt),
  ESP_ELFSYM_EXPORT(lwip_shutdown),
  ESP_ELFSYM_EXPORT(lwip_getpeername),
  ESP_ELFSYM_EXPORT(lwip_getsockname),
  ESP_ELFSYM_EXPORT(ipaddr_addr),
  ESP_ELFSYM_EXPORT(ip4addr_aton),
  ESP_ELFSYM_EXPORT(ip4addr_ntoa),
  /* NVS: the "nvs" partition (where HomeKit keeps its pairings) */
  ESP_ELFSYM_EXPORT(nvs_flash_init_partition),
  ESP_ELFSYM_EXPORT(nvs_flash_erase_partition),
  ESP_ELFSYM_EXPORT(nvs_open_from_partition),
  ESP_ELFSYM_EXPORT(nvs_get_blob),
  ESP_ELFSYM_EXPORT(nvs_set_blob),
  ESP_ELFSYM_EXPORT(nvs_erase_key),
  ESP_ELFSYM_EXPORT(nvs_erase_all),
  ESP_ELFSYM_EXPORT(nvs_commit),
  ESP_ELFSYM_EXPORT(nvs_close),
  /* mbedTLS: base64, PSA hashes */
  ESP_ELFSYM_EXPORT(mbedtls_base64_encode),
  ESP_ELFSYM_EXPORT(mbedtls_base64_decode),
  ESP_ELFSYM_EXPORT(psa_hash_setup),
  ESP_ELFSYM_EXPORT(psa_hash_update),
  ESP_ELFSYM_EXPORT(psa_hash_finish),
  ESP_ELFSYM_EXPORT(psa_hash_abort),

  ESP_ELFSYM_END,
};
