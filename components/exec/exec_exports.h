#ifndef MACJR_EXEC_EXPORTS_H
#define MACJR_EXEC_EXPORTS_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/select.h>
#include <sys/termios.h>
#include <sys/types.h>
#include "usbdev.h"

#include "esp_elf.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdcard.h"

/* Firmware functions programs may call (exports.c). The loader looks
 * them up here before its own libc table, so an entry here wins. */
extern const struct esp_elfsym g_exec_exports[];

/* Export `fn` to programs under the name `name`. */
#define EXEC_EXPORT_AS(name, fn) {#name, (void *)(fn)}

/* What programs get for these calls (exec.c): the same, plus they keep
 * track of the program's descriptors, which are closed when it ends, and
 * the blocking ones end the program when it is killed. */
int exec_open(const char *path, int flags, int mode);
int exec_close(int fd);
ssize_t exec_read(int fd, void *buf, size_t len);
ssize_t exec_write(int fd, const void *buf, size_t len);
off_t exec_lseek(int fd, off_t off, int whence);
int exec_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout);
int exec_ioctl(int fd, int request, ...);
int exec_tcgetattr(int fd, struct termios *t);
int exec_tcsetattr(int fd, int actions, const struct termios *t);
int exec_tcdrain(int fd);
int exec_tcflush(int fd, int which);
int exec_tcsendbreak(int fd, int duration);
bool exec_keyboard_key_down(uint8_t code); /* false while the process isn't the top of its terminal */
void exec_vTaskDelay(TickType_t ticks);

/* Tasks a program starts: the same calls, noting the task as the
 * process's; one still there when the process ends is deleted before
 * the program is unloaded (its code goes with it). */
BaseType_t exec_xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                        UBaseType_t prio, TaskHandle_t *out, BaseType_t core);
BaseType_t exec_xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                                UBaseType_t prio, TaskHandle_t *out, BaseType_t core,
                                                UBaseType_t mem_caps);
void exec_vTaskDelete(TaskHandle_t task);
void exec_vTaskDeleteWithCaps(TaskHandle_t task);
int exec_usleep(useconds_t us);
unsigned exec_sleep(unsigned s);
void exec_exit(int status) __attribute__((noreturn));
int exec_atexit(void (*fn)(void));

/* stdio for a program: to its descriptor 1, the tty (ttydev.h) */
int exec_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int exec_vprintf(const char *fmt, va_list ap);
int exec_puts(const char *s);
int exec_putchar(int c);

/* monitor_is_open() for a program: the monitor takes only the board's
 * keys, so false for a process on a remote terminal. */
bool exec_monitor_is_open(void);

/* sdcard_open_raw() for a program: closes the db first, and the card comes
 * back (filesystem, db) when the program ends, however it ends. */
esp_err_t exec_sdcard_open_raw(sdmmc_card_t **out);
/* No forced kill inside them: they hold the camera driver's lock. */
esp_err_t exec_usb_cam_start(const usb_cam_mode_t *mode);
void exec_usb_cam_stop(void);

/* Hardware a program takes (exec_hw.c): the same calls, noting the ADC
 * units, calibrations, PWM channels and UARTs, which are freed, stopped or
 * given back when the program ends, however it ends. */
#include "driver/ledc.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
esp_err_t exec_adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *cfg, adc_oneshot_unit_handle_t *ret);
esp_err_t exec_adc_oneshot_del_unit(adc_oneshot_unit_handle_t handle);
esp_err_t exec_adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *cfg,
                                                    adc_cali_handle_t *ret);
esp_err_t exec_ledc_channel_config(const ledc_channel_config_t *cfg);
/* uart_port_open(): the port is given back (uart_port_close()) at the end */
esp_err_t exec_uart_port_open(int port);

#endif
