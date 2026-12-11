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
 * The system monitor (F and K together) is a console of its own: while it
 * is open the display shows its tty, and the program's tty goes on taking
 * output in the background, shown again when the monitor closes. The keys
 * are the monitor's meanwhile: sys_getkey() waits until it closes.
 *
 * Besides this API a program may use the C library functions and the
 * firmware's HAL calls the loader exports (components/exec/exec.c lists
 * them). Other stdio calls (fprintf(stderr, ...), fputs(), fwrite()) go
 * to the serial console. Not available: thread-local data, errno
 * included (picolibc keeps it per task, and the loader can't relocate
 * that).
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
 * it starts the program: it is the exported constant macjr_stack_size. */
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

/* Processes. A program runs as a process; it may start others, up to 4
 * processes in all. PIDs: the firmware's (the kernel, PID 0) children are
 * 1, 2, 3...; the children of process P are P * 10 + 1, P * 10 + 2...
 * (11, 12, 111). The newest process running is the active one: it gets
 * the keys, the others wait in sys_getkey(). A child draws on its
 * parent's tty. Errors are negative errno values (errno itself isn't
 * available to programs). */

/* Start the program at `path` with argc/argv (copied; 0/NULL: argv[0] =
 * its file name). Returns its PID; -ENOENT (no file), -ENOEXEC (not a
 * program), -ENOMEM, -EAGAIN (4 processes already). */
int sys_spawn(const char *path, int argc, char *argv[]);

/* Wait until child `pid` ends; its exit code goes to `*status` (if not
 * NULL; 137 if it was killed). 0, or -ECHILD if `pid` isn't a child. */
int sys_wait(int pid, int *status);

/* Kill process `pid` and all its children; returns once they are gone.
 * Killing itself (or a parent) ends the caller at once. 0, -ESRCH (no
 * such process) or -EPERM (pid 0: the kernel). */
int sys_kill(int pid);

/* The calling process's PID, and its parent's (0: the kernel). */
int sys_getpid(void);
int sys_getppid(void);

#ifdef __cplusplus
}
#endif

#endif
