/*
 * MacJr API for programs loaded from the SD card (see components/exec).
 * The firmware exports these functions to the ELF loader by name; a
 * program calls them like ordinary functions and the loader binds the
 * calls when it loads the program.
 *
 * A program's entry point gets the screen as a third argument:
 *
 *   int main(int argc, char *argv[], macjr_tty_t *tty);
 *
 * The screen is a text console with ANSI escapes and CP866 glyphs, of
 * macjr_tty_cols(tty) x macjr_tty_rows(tty) cells: 40x15 on the board's
 * panel, but a tty may be of any size, so a program never assumes one. It
 * lays its screen out from those -- rows anchored to the top or the bottom
 * edge, widths and list heights taking what is left.
 * Draw on it with the tty API (tty/tty.h): macjr_tty_write(),
 * macjr_tty_header(), macjr_tty_winsize() and macjr_display_flush() --
 * output shows up on the panel after a flush. snprintf()/vsnprintf()
 * format text for it. The same screen is the file /dev/tty and the
 * program's descriptors 0, 1 and 2: printf(), vprintf(), puts(),
 * putchar() and write(1, ...) print on it and show up at once, read(0, ...)
 * gives the keys, a key code per byte (components/exec/ttydev.h).
 *
 * A program runs as a process: its own task, normally on CPU1 at idle
 * priority, until main() returns or it calls sys_exit(); the firmware
 * keeps running its own tasks (keyboard, sound, monitor) meanwhile and
 * always comes first. F and Cx pressed together kill the active process
 * and its children: each ends at its next blocking call (read(), select(), sys_getkey(), the delays), or, if it
 * doesn't get to one within a second, where it stands. Its descriptors
 * are closed and it is unloaded either way.
 *
 * F and ↑↓ pressed together save a screenshot to SHOTS/ on the SD card.
 *
 * The system monitor (F and K together) is a program too (apps/monitor),
 * then on a console of its own: while it is open the display shows its tty, and the program's tty goes on taking
 * output in the background, shown again when the monitor closes. The keys
 * are the monitor's meanwhile: sys_getkey() waits until it closes.
 *
 * Besides this API a program may use the C library functions and the
 * firmware's HAL calls the loader exports (components/exec/exec.c lists
 * them). Other stdio calls (fprintf(stderr, ...), fputs(), fwrite()) go
 * to the serial console. Not available: thread-local data, errno
 * included (picolibc keeps it per task, and the loader can't relocate
 * that; but see Tasks below for a way to errno).
 */
#ifndef MACJR_H
#define MACJR_H

#include "tty/tty.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The program's entry point, as the loader calls it. */
typedef int (*macjr_main_t)(int argc, char *argv[], macjr_tty_t *tty);

/* A program's task has a 16 KB stack in internal SRAM. One that needs
 * more says so once, at file level:
 *
 *   MACJR_STACK(64 * 1024);
 *
 * and gets a stack of that many bytes in PSRAM (a little slower, at most
 * MACJR_STACK_MAX). The firmware reads the size from the ELF file before
 * it starts the program: it is the exported constant macjr_stack_size.
 * Such a program stays off the board's flash: /bin is read and written
 * with the cache off, when PSRAM -- its stack -- can't be reached, so it
 * neither opens files in /bin nor starts programs (sys_spawn(),
 * sys_pty_spawn() load them from there in the caller's task). */
#define MACJR_STACK_MAX (512 * 1024)
#define MACJR_STACK(bytes) \
  __attribute__((visibility("default"))) const unsigned macjr_stack_size = (bytes)

/* The parameters a program offers when the navigator starts it (В↑ on its
 * ELF), declared once at file level, one choice per line:
 *
 *   MACJR_PARAMS("-r\tRandom palette\n"
 *                "-m\tMonochrome\n"
 *                "-s <seed=3>\tSeed");
 *
 * A line is the arguments, split at spaces into argv[1], argv[2]...
 * (a <...> word may hold spaces);
 * after a tab, the label the list shows (without one, the arguments
 * themselves). A word <name> asks for a value: a text input titled
 * `name` (<name=text> puts `text` in it to start with), and what is typed
 * there is one argument in the word's place. An empty line before the tab
 * is a choice with no arguments ("\tDefaults").
 *
 * No MACJR_PARAMS (or an empty one): the program starts with no arguments,
 * as always. One line: it starts with that line's arguments, asking for
 * the values first. More: a list to pick one from. In an input ←ШГ is
 * backspace; Cx in the list or in an input dismisses it, and the program
 * doesn't start. A program started any other way (a
 * file opened with it, sys_spawn()) gets just the arguments it is given.
 * The firmware reads the text from the ELF file before it loads the
 * program: it is the exported constant macjr_params. At most
 * MACJR_PARAMS_MAX bytes, 16 lines, 8 arguments a line. */
#define MACJR_PARAMS_MAX 512
#define MACJR_PARAMS(text) \
  __attribute__((visibility("default"))) const char macjr_params[] = text

/* The MACJR_PARAMS text of the program at `path`, read from its file
 * without running it (as the navigator does; sh's `name --help`): into
 * `buf` (`len` bytes, MACJR_PARAMS_MAX + 1 holds any), terminated. Its
 * length, 0 if it declares none. */
size_t sys_params(const char *path, char *buf, size_t len);

/* The firmware's built-in 8x16 font (bold ASCII + CP866), for programs that
 * draw text on the display HAL themselves: glyph c is macjr_font_builtin_8x16[c],
 * 16 rows of one byte, MSB = leftmost pixel. Draw a glyph at (x, y) with
 * display->blit_1bpp_mask(display, x, y, 8, 16, 1, macjr_font_builtin_8x16[c], fg, bg). */
extern const unsigned char macjr_font_builtin_8x16[256][16];

/* Block until a key is pressed and return its code (KEY_* in the
 * firmware's keyboard.h; MK-52 keys are 128-159, Cx comes as SYS_KEY_ESC). */
int sys_getkey(void);

#define SYS_KEY_ENTER 148 /* MK-52 В↑ */
#define SYS_KEY_ESC   27  /* MK-52 Cx: "back", leave the screen or the program */

/* Milliseconds since boot. */
unsigned sys_millis(void);

/* Sleep for `ms` milliseconds. */
void sys_delay(unsigned ms);

/* The CPU core the program runs on (0 or 1). */
int sys_cpu(void);

/* End the program now with exit code `status`, as if main() returned it. */
void sys_exit(int status) __attribute__((noreturn));

/* atexit(fn) (stdlib.h) works, and more than in C: the handlers run
 * however the process ends -- main() returns, exit()/sys_exit(), a kill,
 * F+Cx. Memory from malloc() isn't given back by the firmware when a
 * program ends: a program that may be killed frees it in a handler. A
 * handler of a process killed in the middle of a computation runs in the
 * kernel's task, after the process's task is gone: it must only give
 * back (free(), close()), never wait or print. Otherwise a handler runs
 * in the process's task and its waits aren't kill points any more: it may
 * wait for its tasks to stop (below). At most 8. */

/* Tasks. A program may start FreeRTOS tasks of its own (xTaskCreate(),
 * xTaskCreatePinnedToCore(), ...WithCaps(), up to 8): they belong to its
 * process, and so do the tasks they start. They run the program's code,
 * so a program stops them before it ends (in an atexit() handler); one
 * still there then is deleted before the program is unloaded, wherever it
 * stands. Their stacks are in internal SRAM unless asked otherwise (a
 * task that writes flash, NVS included, needs one there). Their blocking
 * calls aren't kill points: F+Cx ends the process's own task. errno, which
 * picolibc keeps per task, is reached through __errno(): compile with
 * -D__PICOLIBC_ERRNO_FUNCTION=__errno (apps/Makefile does for HOMEKIT). */

/* Processes. A program runs as a process; it may start others, up to 12
 * processes in all (the board's and the SSH sessions'). PIDs: the firmware's (the kernel, PID 0) children are
 * 1, 2, 3...; the children of process P are P * 10 + 1, P * 10 + 2...
 * (11, 12, 111). The newest process running on a terminal (not counting
 * those in the background, sys_spawn_ex()) is its active one: it gets the
 * keys; the ones it covers are in the background (sys_onstate()). A child draws on its parent's
 * tty and reads its terminal's keys: the board's, or an SSH session's. Errors are negative errno values (errno itself isn't
 * available to programs). */

/* Start the program at `path` with argc/argv (copied; 0/NULL: argv[0] =
 * its file name). Returns its PID; -ENOENT (no file), -ENOEXEC (not a
 * program), -ENOMEM, -EAGAIN (12 processes already). */
int sys_spawn(const char *path, int argc, char *argv[]);

/* Wait until child `pid` ends; its exit code goes to `*status` (if not
 * NULL; SYS_KILLED if it was killed). 0, or -ECHILD if `pid` isn't a child. */
int sys_wait(int pid, int *status);

/* Kill process `pid` and all its children; returns once they are gone.
 * Killing itself (or a parent) ends the caller at once. 0, -ESRCH (no
 * such process) or -EPERM (pid 0: the kernel). */
int sys_kill(int pid);

/* The calling process's PID, and its parent's (0: the kernel). */
int sys_getpid(void);
int sys_getppid(void);

/* sys_spawn() with options (`opts` NULL: none, the same as sys_spawn()).
 *
 * SYS_SPAWN_BG: the child runs in the background. It doesn't become the
 * active process: the keys stay with the caller (a background process
 * waits in sys_getkey() for as long as there is a process in the
 * foreground; F and Cx kill the foreground one, and its children with it).
 *
 * fds: descriptors of the caller's handed over to the child: from now on
 * they are the child's (closed when it ends), no longer the caller's, who
 * must not close them. The numbers stay the same (descriptors are the
 * whole system's), so the child is told them in its arguments. To keep an
 * end of a pipe and give the child one too, hand it a sys_dup(). If the
 * spawn fails they stay the caller's. */
#define SYS_SPAWN_BG 1
typedef struct {
  unsigned flags; /* SYS_SPAWN_* */
  int nfds;       /* how many in fds (at most 16) */
  const int *fds;
} sys_spawn_opts_t;
int sys_spawn_ex(const char *path, int argc, char *argv[], const sys_spawn_opts_t *opts);

/* sys_wait() that may not wait: with SYS_WNOHANG it returns 0 at once if
 * child `pid` is still running. `pid` once it has ended (exit code in
 * `*status`, its slot freed), -ECHILD if it isn't a child. */
#define SYS_WNOHANG 1

/* The exit code of a killed process (as a shell's 128 + SIGKILL). */
#define SYS_KILLED 137
int sys_waitpid(int pid, int *status, int options);

/* The processes there are (all terminals'), as `ps` lists them. */
typedef struct {
  int pid, ppid;
  char state;       /* R active (gets the keys), S running, T suspended in
                       the background (firmware built with EXEC_SUSPEND_BG),
                       Z ended */
  int term;         /* its terminal: 0 the board's, 1.. a remote one */
  uint32_t runtime; /* run time so far, microseconds (wraps) */
  char name[16];
} sys_proc_t;

/* Up to `max` of them, in spawn order; how many. */
int sys_procs(sys_proc_t *out, int max);

/* Lifecycle. A process is active while it is the newest one in the
 * foreground of its terminal (the one that gets the keys), or, spawned in
 * the background (SYS_SPAWN_BG), while its parent is. Once a newer
 * process covers it (it ran a program and waits for it), it goes to the
 * background: at its next blocking call -- sys_getkey(), read(),
 * select(), the delays, sys_wait() -- its handler, if it set one, is
 * called with SYS_STATE_BG; once it is active again (the program over it
 * has ended), at its next blocking call, with SYS_STATE_ACTIVE.
 *
 * A covered process keeps running, but gets no keys, however it reads
 * them: sys_getkey() and read() of /dev/kbrd wait (a non-blocking read()
 * fails with EAGAIN), select() doesn't see its /dev/kbrd as readable,
 * keyboard_key_down() says false. The keys typed meanwhile were the other
 * program's: it never gets them.
 *
 * The handler runs in the process's own task, in the middle of whatever
 * blocking call it was in: keep it short and don't wait in it (a wait in
 * it doesn't call it again). For SYS_STATE_BG the screen is already the
 * other program's: don't draw. For SYS_STATE_ACTIVE it is the process's
 * again -- the program over it drew on it -- a good moment to note that
 * it must be redrawn.
 *
 * Sets the handler (NULL: none) and returns the one before. */
#define SYS_STATE_ACTIVE 1
#define SYS_STATE_BG     2
typedef void (*sys_state_fn)(int state);
sys_state_fn sys_onstate(sys_state_fn fn);

/* Pipes (/dev/pipe): a byte stream from one process to another. Makes a
 * pipe and opens both its ends: fds[0] to read(), fds[1] to write().
 * read() waits for bytes and gives what is there (at least one byte), 0
 * at the end: once nothing is left and every write end is closed. write()
 * waits for room until all is written; -1 (EPIPE) once every read end is
 * closed. One write() of at most SYS_PIPE_BUF bytes is never mixed with
 * another writer's. select() works on both ends; O_NONBLOCK (fcntl) too.
 * 0, or -EMFILE (this process has 32 descriptors open), -ENFILE (too
 * many pipes), -ENOMEM. */
#define SYS_PIPE_BUF 2048
int sys_pipe(int fds[2]);

/* A second descriptor of the same end of a pipe (for sys_spawn_ex() to
 * hand over): the new descriptor, -EBADF if `fd` isn't a pipe's end, or
 * -EMFILE / -ENFILE as sys_pipe(). The pipe lasts until every
 * descriptor of it is closed. */
int sys_dup(int fd);

/* Pseudo-terminals: a console for a program the caller shows itself, as a
 * graphic shell's window shows the program in it (apps/explorer). A pty is a
 * tty on `display` -- the caller's: a window, its functions drawing into
 * the window's pixels (they run in the task of the program drawing) --
 * with glyph_w x glyph_h cells (8x16, the panel's font, or 6x12; another
 * size shows the 8x16 glyphs centered), as many as the display holds, and
 * a terminal of its own: a program spawned on it draws there as it would
 * on the panel (macjr_tty_display() is `display`, for the agreed graphic
 * programs too) and reads the keys the caller puts to it (its children
 * too, as on any terminal). `display` must stay valid until the pty is
 * closed (which ends the program first).
 *
 * Opens a pty: NULL if there is no room (no memory, or every terminal or
 * key source taken: the USB shell, SSH and ptys share EXEC's 8). */
typedef struct sys_pty sys_pty_t;
sys_pty_t *sys_pty_open(macjr_hal_display_t *display, int glyph_w, int glyph_h);

/* Start the program at `path` on the pty, as sys_spawn() does (it is the
 * caller's child: sys_waitpid() tells when it ends), but on the pty's
 * terminal: its screen is the pty's display, its keys sys_pty_key()'s.
 * Its PID, or -errno as sys_spawn(); -EBUSY if one already runs there. */
int sys_pty_spawn(sys_pty_t *pty, const char *path, int argc, char *argv[]);

/* Type key `code` for the program on the pty (key codes as sys_getkey()
 * gives them: ASCII, the MK-52 keys, SYS_KEY_ENTER, SYS_KEY_ESC). */
void sys_pty_key(sys_pty_t *pty, int code);

/* Kill what runs on the pty (and reap it: no sys_wait() needed), then
 * free it. A process's ptys are closed for it when it ends. */
void sys_pty_close(sys_pty_t *pty);

#ifdef __cplusplus
}
#endif

#endif
