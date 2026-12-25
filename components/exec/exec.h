#ifndef MACJR_EXEC_H
#define MACJR_EXEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdcard.h"
#include "macjr.h"
#include "tty/tty.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Programs live on flash: the "apps" partition, mounted as /bin
 * (appfs.c), written over the USB cable (apps/tools/flashapps.py). /bin/tetris.elf is a program: names are
 * lower case, as on Unix (FAT matches them in any case). */
#define EXEC_BIN_DIR "/bin"

/* Mount the apps partition at EXEC_BIN_DIR (formatting it the first time).
 * Call once at boot. */
esp_err_t exec_apps_init(void);

/* Size and free space of the apps partition. */
esp_err_t exec_apps_info(uint64_t *total, uint64_t *free_bytes);

/* Process tasks: CPU1, so a busy program leaves CPU0 to the kernel;
 * idle priority, so they share CPU1 round-robin with the idle task (which
 * keeps the task watchdog fed) and every system task preempts them. */
#define EXEC_CORE       1
#define EXEC_PRIORITY   0
#define EXEC_STACK_SIZE 16384 /* internal SRAM: MicroPython runs in 16 KB, as on its ESP32 port;
                               a program may declare more (MACJR_STACK), then in PSRAM */

/* Processes at a time, all of them together (the board's and the remote
 * sessions'). */
#define EXEC_MAX_PROCS 12

/* Remote terminals at a time (exec_term_add()): the USB shell's, SSH
 * sessions', ptys (sys_pty_open(): a graphic shell's windows, the system
 * monitor over the panel). */
#define EXEC_MAX_REMOTE 8

/* PID of the kernel: the parent of what the firmware spawns. Never killed. */
#define EXEC_PID_KERNEL 0

/* Exit code of a killed process: 128 + SIGKILL (9), as Unix shells show
 * it. */
#define EXEC_KILLED 137

/* Start a process: the program at `path` (loaded here, in the caller's
 * task), or `entry` (a program built into the firmware) if set, with
 * `argv` (copied; argc 0 / NULL: just its file name). It draws on `tty`,
 * or its parent's if NULL. Its parent is the calling process, or the
 * kernel when called from the firmware; its PID goes to `*pid` (exec.c:
 * 1, 2.. for the kernel's, parent * 10 + 1.. for a process's). It runs at
 * once and is the active process (it gets the keys) until it ends or a
 * newer one starts. Errors: ESP_ERR_NOT_FOUND (no file), ESP_ERR_NO_MEM,
 * ESP_ERR_INVALID_ARG (not a loadable ELF, or it needs a symbol the
 * firmware doesn't export), ESP_ERR_INVALID_STATE (EXEC_MAX_PROCS running,
 * or the parent has nine children). */
esp_err_t exec_spawn(macjr_tty_t *tty, const char *path, macjr_main_t entry, int argc, char **argv, int *pid);

/* Wait until the caller's child `pid` ends, put its exit code in
 * `*status` and free its slot. ESP_ERR_NOT_FOUND if `pid` isn't a child
 * of the caller. In a process, the wait ends it if it is killed. */
esp_err_t exec_wait(int pid, int *status);

/* Kill process `pid` and all its descendants, and return once they have
 * ended (the youngest first). They end at their next blocking call;
 * one that doesn't get to one within KILL_GRACE_MS (exec.c) is deleted
 * where it stands. A zombie is left for its parent to wait() for, with
 * exit code EXEC_KILLED. A process that kills itself or an ancestor
 * ends at once. ESP_ERR_INVALID_ARG for the kernel (pid 0),
 * ESP_ERR_NOT_FOUND if there is no such process. F and Cx pressed
 * together kill the active process. */
esp_err_t exec_kill(int pid);

/* A process as exec_procs() lists it. */
typedef struct {
  int pid, ppid;
  char state;       /* 'R' active (gets its terminal's keys), 'S' running, waiting
                       for them, 'T' suspended in the background (a newer
                       process covers it; EXEC_SUSPEND_BG builds only), 'Z' ended, not waited for yet */
  int term;         /* its terminal: 0 the board's, 1.. a remote one */
  uint32_t runtime; /* its task's run time so far, microseconds (wraps) */
  char name[16];
} exec_proc_info_t;

/* The processes there are, at most `max`, in spawn order; how many. */
int exec_procs(exec_proc_info_t *out, int max);

/*
 * Remote terminals: a session (sshd) has a tty of its own -- a stream tty,
 * macjr_tty_create_stream() -- and a key source (keyboard.h). Added as a
 * terminal, a process spawned on that tty runs on it, and so do its
 * children: they draw there, and their keys (sys_getkey(), /dev/tty, an
 * open() of KBD_DEV_PATH) come from the source, to the terminal's newest
 * foreground process. The monitor and the board's chords (F + Cx) don't
 * reach them.
 */

/* Add `tty` with key source `kbd_src` as a terminal. ESP_ERR_INVALID_STATE
 * if EXEC_MAX_REMOTE are in use. */
esp_err_t exec_term_add(macjr_tty_t *tty, int kbd_src);

/* The tty of pty `pty`: for the firmware to bring it to the front, when
 * the pty is on the panel's display (the system monitor's, main.c). */
macjr_tty_t *exec_pty_tty(sys_pty_t *pty);

/* The ptys (sys_pty_open(), pty.c) of process `pid`: closed as it ends. */
void exec_pty_release(int pid);

/* Take the terminal of `tty` away, once no process runs on it any more. */
void exec_term_remove(macjr_tty_t *tty);

/* ^C on a remote terminal: kill the active process of the terminal of
 * `tty` (and its children), unless it is `keep` (the session's shell).
 * Doesn't wait: it ends at its next blocking call, or the kernel deletes
 * it. The PID killed, 0 if none. */
int exec_term_interrupt(macjr_tty_t *tty, int keep);

/* True if the calling process is being killed (false in the kernel): a
 * firmware call that may wait long (a remote tty's output) gives up. */
bool exec_kill_pending(void);

/* Run the program at `path` as a process of the kernel's (argv[0] = its
 * file name) on a cleared screen and wait for it. Returns as soon as it
 * ends or is killed
 * (the exit code goes to the log only); if it couldn't run, shows why and
 * waits for Cx. */
void exec_launch(macjr_tty_t *tty, const char *path);

/* exec_launch() with one argument: argv[1] = `arg`. How the navigator
 * opens a file with the program for it (a .py script with UPYTHON.ELF). */
void exec_launch_with(macjr_tty_t *tty, const char *path, const char *arg);

/* exec_launch() with `argc` arguments: argv[1..] = `args` (at most
 * EXEC_ARGS_MAX). How the navigator starts a program with the parameters
 * picked from its MACJR_PARAMS list. */
#define EXEC_ARGS_MAX 8
void exec_launch_args(macjr_tty_t *tty, const char *path, int argc, char *const args[]);

/* The parameter list the program at `path` declares with MACJR_PARAMS()
 * (macjr.h), read from the file without loading it: its text, cut to
 * `len` - 1 bytes, goes to `buf` (always NUL-terminated). Its length;
 * 0 (and "") if it declares none. */
size_t exec_params(const char *path, char *buf, size_t len);

/* exec_launch() for a program built into the firmware: `entry` is its
 * main(), `name` its argv[0]. For development: no SD card round trip. */
void exec_launch_main(macjr_tty_t *tty, const char *name, macjr_main_t entry);

/* Register a callback the kernel runs just after it force-deletes a stuck
 * process's task (the F+Cx last resort), passing that task's handle. It lets
 * a firmware resource the task may have held at that instant be released on
 * its behalf -- today the display draw lock (macjr_display_abandon). The
 * handle is for identity only and must not be dereferenced. Set it once at
 * start-up, from a place that may depend on both exec and the resource's
 * module (main), so exec itself need not. */
void exec_set_kill_cleanup(void (*cb)(void *task));

#ifdef __cplusplus
}
#endif

#endif
