#ifndef MACJR_SSHD_H
#define MACJR_SSHD_H

#include "esp_err.h"
#include "macjr.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * sshd: an SSH-2 server of our own on the board's Wi-Fi address (sshd.c),
 * port SSHD_PORT. A client logs in with a password and gets a session:
 * `shell` (a program's path, /bin/sh.elf) runs as a process on a tty of the session's own -- the
 * size of the client's terminal (80x24 without one), resized with its
 * window -- and every program it spawns draws there and reads the
 * client's keys. ^C kills the program in front; the session ends when the
 * shell does, or the client goes away (then the shell and its children
 * are killed).
 *
 *   ssh macjr@<board ip>          the shell
 *   ssh -t macjr@<board ip> snake  one command (sh -c), then out
 *
 * db keys: ssh.pass, the password (default SSHD_PASS_DEFAULT); ssh.user,
 * the only user name let in (any if unset); ssh.hostkey, the host's key
 * (P-256, made on the first start and kept there).
 */
#define SSHD_PORT 22
#define SSHD_PASS_DEFAULT "macjr"

/* Listen on SSHD_PORT, `shell` being the program a session runs (a path). ESP_OK if it
 * already does. Call once the network is up. */
esp_err_t sshd_start(const char *shell);

/* Stop listening and end every session. */
void sshd_stop(void);

#ifdef __cplusplus
}
#endif

#endif
