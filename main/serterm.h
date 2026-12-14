#ifndef MACJR_SERTERM_H
#define MACJR_SERTERM_H

#include "esp_err.h"

/*
 * A shell over the USB cable (the ESP32-S3's USB-Serial-JTAG port), as an
 * SSH session gets one but without the network: on the Mac
 * `screen /dev/cu.usbmodem* 115200`, then any key.
 *
 * The port becomes a remote terminal (exec_term_add()) with a stream tty
 * that sends its screen as ANSI text; what the terminal types becomes keys
 * (keyboard_term_feed()). The size is asked of the terminal (a cursor
 * report) at the start and again while the line is quiet, so a resized
 * window is followed. ^C kills the program in front, never the shell.
 * When the shell exits, the next key starts a new one.
 *
 * The firmware's log goes to the UART pins only from then on, so it
 * doesn't run into the shell.
 */

/* Start the port's task; `shell` is the program a session runs (a path). */
esp_err_t serterm_start(const char *shell);

#endif
