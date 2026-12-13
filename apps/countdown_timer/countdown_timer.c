/*
 * COUNTDOWN_TIMER.ELF -- a countdown timer on the tty.
 *
 * Type a number of seconds on the MK-52 digit keys (←ШГ deletes one);
 * В↑ starts the countdown, a big HH:MM:SS:T clock with a draining bar. It
 * can't be paused, sped up or cancelled: no key stops it, Cx included;
 * only killing the program (F + Cx) does. The clock is HH:MM:SS:T, T the
 * tenths of a second. In the last five seconds it beeps once a second
 * (at 5, 4, 3, 2 and 1 seconds left). At 00:00:00:0 it clears the screen and runs a
 * command -- another program, as its child, on this tty -- and waits for
 * it to end. If it exits with 0 the timer ends too; if it fails (or can't
 * start) the screen stays, keys ignored, until the timer is killed.
 *
 * Draws only through the tty (text, ANSI escapes, CP866 block/box glyphs).
 * The screen is laid out from macjr_tty_cols()/rows() -- the header on the
 * top row, the clock centred in the rows below it, no key hints --
 * so it fits the board's 40x15 panel and any other tty the same way.
 *
 *   args   the command to run when the time is up (the navigator asks for
 *          it, MACJR_PARAMS: one argument; another program may pass its
 *          words as separate ones). Default: DEFAULT_COMMAND. Its first
 *          word is the program's path, as is; the rest are its arguments.
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "keyboard.h"
#include "macjr.h"
#include "monitor.h"
#include "speaker.h"

/* The SD card is mounted at /sdcard. */
#define DEFAULT_COMMAND "/bin/upython.elf /sdcard/py/on_time.py"

MACJR_PARAMS("<command=" DEFAULT_COMMAND ">\tOn time, run");

/* The beeps of the last seconds: at BEEP_FROM, ..., 2 and 1 seconds left. */
#define BEEP_FROM 5
#define BEEP_HZ   1000
#define BEEP_MS   120

#define CMD_MAX   200
#define CMD_WORDS 8 /* = the most arguments sys_spawn() takes */

/* A time typed in seconds is shown as HH:MM:SS:T (T: tenths of a
 * second), so two-digit hours is the most the clock holds: 99:59:59. */
#define MAX_SECS (99 * 3600 + 59 * 60 + 59)

/* The big clock font: each glyph is DIGIT_H rows of full blocks (\xDB) and
 * spaces. Digits are DIGIT_W wide, the colon one column; a one-column gap
 * sits between glyphs. HH:MM:SS:T is seven digits and three colons. */
#define DIGIT_H 5
#define DIGIT_W 3
#define CLOCK_W (DIGIT_W * 7 + 3 + 9) /* seven digits, three colons, nine gaps = 33 */

static const char *const GLYPH[11][DIGIT_H] = {
    {"\xDB\xDB\xDB", "\xDB \xDB", "\xDB \xDB", "\xDB \xDB", "\xDB\xDB\xDB"}, /* 0 */
    {" \xDB ", "\xDB\xDB ", " \xDB ", " \xDB ", "\xDB\xDB\xDB"}, /* 1 */
    {"\xDB\xDB\xDB", "  \xDB", "\xDB\xDB\xDB", "\xDB  ", "\xDB\xDB\xDB"}, /* 2 */
    {"\xDB\xDB\xDB", "  \xDB", " \xDB\xDB", "  \xDB", "\xDB\xDB\xDB"}, /* 3 */
    {"\xDB \xDB", "\xDB \xDB", "\xDB\xDB\xDB", "  \xDB", "  \xDB"}, /* 4 */
    {"\xDB\xDB\xDB", "\xDB  ", "\xDB\xDB\xDB", "  \xDB", "\xDB\xDB\xDB"}, /* 5 */
    {"\xDB\xDB\xDB", "\xDB  ", "\xDB\xDB\xDB", "\xDB \xDB", "\xDB\xDB\xDB"}, /* 6 */
    {"\xDB\xDB\xDB", "  \xDB", "  \xDB", " \xDB ", " \xDB "}, /* 7 */
    {"\xDB\xDB\xDB", "\xDB \xDB", "\xDB\xDB\xDB", "\xDB \xDB", "\xDB\xDB\xDB"}, /* 8 */
    {"\xDB\xDB\xDB", "\xDB \xDB", "\xDB\xDB\xDB", "  \xDB", "\xDB\xDB\xDB"}, /* 9 */
    {" ", "\xDB", " ", "\xDB", " "}, /* : */
};

/* Colours (ANSI SGR over CP866). */
#define C_OFF   "\x1b[0m"
#define C_DIM   "\x1b[0;90m"
#define C_EDIT  "\x1b[0;96m"  /* cyan: entering a time */
#define C_RUN   "\x1b[0;92m"  /* green: counting down */
#define C_WARN  "\x1b[0;93m"  /* yellow: under ten seconds left */
#define C_URGENT "\x1b[0;91m" /* red: under five seconds, and done */
#define C_TEXT  "\x1b[0;97m"
#define C_BAR   "\x1b[0;37m"  /* the bar: light gray, the time left; dark gray, the time gone */

static macjr_tty_t *s_tty;

static void out(const char *s) {
    macjr_tty_write(s_tty, s, strlen(s));
}

/* Centre `text` (visible width `width`, may carry escapes) on `row`,
 * clearing the rest of the line, in colour `color`. */
static void center(int row, int width, const char *color, const char *text) {
    char buf[160];
    int col = (macjr_tty_cols(s_tty) - width) / 2 + 1;
    if (col < 1) {
        col = 1;
    }
    snprintf(buf, sizeof buf, "\x1b[%d;1H\x1b[K\x1b[%d;%dH%s%s" C_OFF, row, row, col, color, text);
    out(buf);
}

/* The clock's top row, so it sits centred in the body (between the header
 * on row 1 and the bottom row). */
static int clock_top(void) {
    int top = 1 + (macjr_tty_rows(s_tty) - 1 - DIGIT_H) / 2;
    return top < 2 ? 2 : top;
}

/* Draw `tenths` (tenths of a second) as the big HH:MM:SS:T clock, in
 * `color`. */
static void draw_clock(long tenths, const char *color) {
    if (tenths < 0) {
        tenths = 0;
    } else if (tenths > (long) MAX_SECS * 10 + 9) {
        tenths = (long) MAX_SECS * 10 + 9;
    }
    int t = (int) (tenths % 10);
    int secs = (int) (tenths / 10);
    char ts[16];
    snprintf(ts, sizeof ts, "%02d:%02d:%02d:%d", secs / 3600, secs / 60 % 60, secs % 60, t);

    int top = clock_top();
    int col = (macjr_tty_cols(s_tty) - CLOCK_W) / 2 + 1;
    if (col < 1) {
        col = 1;
    }

    for (int r = 0; r < DIGIT_H; r++) {
        char line[192];
        int p = 0;
        p += snprintf(line + p, sizeof line - p, "\x1b[%d;1H\x1b[K\x1b[%d;%dH%s", top + r, top + r, col, color);
        for (int i = 0; ts[i]; i++) {
            int idx = ts[i] == ':' ? 10 : ts[i] - '0';
            p += snprintf(line + p, sizeof line - p, "%s%s", i ? " " : "", GLYPH[idx][r]);
        }
        snprintf(line + p, sizeof line - p, C_OFF);
        out(line);
    }
}

/* The draining bar: the share of the time still left, between brackets,
 * across the width under the clock. */
static void draw_bar(int row, unsigned long remaining_ms, unsigned long total_ms, const char *color) {
    int w = macjr_tty_cols(s_tty) - 6; /* " [" ... "] " */
    if (w < 4) {
        w = 4;
    }
    int filled = total_ms ? (int) ((unsigned long long) w * remaining_ms / total_ms) : 0;
    if (filled > w) {
        filled = w;
    }
    char buf[160];
    int p = 0;
    p += snprintf(buf + p, sizeof buf - p, "\x1b[%d;1H\x1b[K \x1b[0;90m[%s", row, color);
    for (int i = 0; i < w; i++) {
        if (i == filled) {
            p += snprintf(buf + p, sizeof buf - p, "\x1b[0;90m"); /* the time gone: dark gray */
        }
        buf[p++] = i < filled ? '\xDB' : '\xB0'; /* full block / light shade */
    }
    snprintf(buf + p, sizeof buf - p, "\x1b[0;90m]" C_OFF);
    out(buf);
}

static void clear_body(void) {
    char buf[32];
    for (int r = 2; r <= macjr_tty_rows(s_tty); r++) {
        snprintf(buf, sizeof buf, "\x1b[%d;1H\x1b[K", r);
        out(buf);
    }
}

/* The 0..9 a digit key stands for, or -1. */
static int digit_of(int key) {
    switch (key) {
    case KEY_MK_0: return 0;
    case KEY_MK_1: return 1;
    case KEY_MK_2: return 2;
    case KEY_MK_3: return 3;
    case KEY_MK_4: return 4;
    case KEY_MK_5: return 5;
    case KEY_MK_6: return 6;
    case KEY_MK_7: return 7;
    case KEY_MK_8: return 8;
    case KEY_MK_9: return 9;
    default: return -1;
    }
}

/* Run `cmd` (words split at spaces) as a child process and wait for it to
 * end. The child draws on this tty. True if it ran and exited with 0;
 * if it couldn't start, an error goes on the bottom row. */
static bool run_command(const char *cmd) {
    char buf[CMD_MAX];
    char *words[CMD_WORDS];
    int n = 0;

    snprintf(buf, sizeof buf, "%s", cmd);
    for (char *c = buf; *c && n < CMD_WORDS;) {
        while (*c == ' ') {
            *c++ = '\0';
        }
        if (*c) {
            words[n++] = c;
            while (*c && *c != ' ') {
                c++;
            }
        }
    }
    if (n == 0) {
        return false;
    }

    /* The child gets a clean tty, as programs expect it: cleared, cursor
     * home and shown. */
    out("\x1b[0m\x1b[2J\x1b[H\x1b[?25h");
    macjr_display_flush(s_tty);
    int pid = sys_spawn(words[0], n, words);
    if (pid < 0) {
        char msg[160];
        snprintf(msg, sizeof msg, "\x1b[%d;1H\x1b[K" C_URGENT "can't run %s (%d)" C_OFF "\x1b[?25l",
                 macjr_tty_rows(s_tty), words[0], pid);
        out(msg);
        macjr_display_flush(s_tty);
        return false;
    }
    int status = -1;
    sys_wait(pid, &status);
    return status == 0;
}

typedef enum { EDIT, RUN, DONE } state_t;

int main(int argc, char *argv[], macjr_tty_t *tty) {
    s_tty = tty;

    /* The command: the arguments joined with spaces, or the default. */
    char command[CMD_MAX] = DEFAULT_COMMAND;
    if (argc > 1) {
        int p = 0;
        command[0] = '\0';
        for (int i = 1; i < argc && argv[i] && p < (int) sizeof command; i++) {
            p += snprintf(command + p, sizeof command - p, "%s%s", i > 1 ? " " : "", argv[i]);
        }
    }

    int edit_secs = 0;

    int fd = open(KBD_DEV_PATH, O_RDONLY);
    if (fd >= 0) {
        fcntl(fd, F_SETFL, O_NONBLOCK);
    }

    state_t state = EDIT;
    unsigned long total_ms = 0, remaining_ms = 0;
    unsigned last_tick = 0;
    unsigned long beep_at = 0; /* the next beep, in whole seconds left; 0: none */

    /* What was last drawn, to redraw only on a change. */
    int shown = -1;
    state_t shown_state = (state_t) -1;
    bool need_setup = true; /* redraw the fixed chrome (header, body) */

    out("\x1b[?25l"); /* hide the cursor: the clock is the display */

    /* No way out by a key: the timer runs until its command ends fine, or F + Cx kills it. */
    for (;;) {
        /* Drain the keyboard. */
        uint8_t key;
        while (fd >= 0 && read(fd, &key, 1) == 1) {
            if (KBD_IS_CHORD(key)) {
                continue;
            }
            if (state == EDIT) {
                int d = digit_of(key);
                if (d >= 0) {
                    long v = (long) edit_secs * 10 + d;
                    edit_secs = v > MAX_SECS ? MAX_SECS : (int) v;
                    shown = -1;
                } else if (key == KEY_MK_STEP_BCK) { /* ←ШГ: delete a digit */
                    edit_secs /= 10;
                    shown = -1;
                } else if (key == KEY_MK_ENTER && edit_secs > 0) { /* В↑: start */
                    state = RUN;
                    total_ms = remaining_ms = (unsigned long) edit_secs * 1000;
                    beep_at = BEEP_FROM;
                    last_tick = sys_millis();
                    need_setup = true;
                }
            } /* RUN and DONE: keys are ignored */
        }

        if (monitor_is_open()) { /* the clock holds while the monitor is up */
            last_tick = sys_millis();
            sys_delay(50);
            continue;
        }

        /* Advance the countdown. */
        if (state == RUN) {
            unsigned now = sys_millis();
            unsigned long dt = now - last_tick;
            last_tick = now;
            remaining_ms = dt >= remaining_ms ? 0 : remaining_ms - dt;
            /* A beep when a whole second of the last few is reached; the
             * next is the whole second below what is left (so a timer
             * shorter than BEEP_FROM beeps at its start, then on). */
            if (remaining_ms > 0 && beep_at > 0 && remaining_ms <= beep_at * 1000) {
                speaker_beep(BEEP_HZ, BEEP_MS);
                beep_at = (remaining_ms - 1) / 1000;
            }
            if (remaining_ms == 0) {
                state = DONE;
                need_setup = true;
            }
        }

        /* Redraw the fixed chrome on a state change. */
        if (need_setup) {
            macjr_tty_header(tty, "Countdown timer");
            clear_body();
            need_setup = false;
            shown = -1;
            shown_state = (state_t) -1;
        }

        /* The clock and its caption, when anything visible changed. */
        if (state == EDIT) {
            if (shown != edit_secs || shown_state != EDIT) {
                char cap[64], plain[32];
                snprintf(plain, sizeof plain, "enter seconds: %d _", edit_secs);
                snprintf(cap, sizeof cap, C_TEXT "enter seconds: " C_EDIT "%d" C_TEXT " _", edit_secs);
                center(clock_top() - 2, (int) strlen(plain), "", cap);
                draw_clock((long) edit_secs * 10, C_EDIT);
                macjr_display_flush(tty);
                shown = edit_secs;
                shown_state = EDIT;
            }
        } else if (state == RUN) {
            int tenths = (int) ((remaining_ms + 99) / 100); /* 0 only at the very end */
            const char *color = tenths <= 50 ? C_URGENT : tenths <= 100 ? C_WARN : C_RUN;
            if (shown != tenths || shown_state != RUN) {
                draw_clock(tenths, color);
                draw_bar(clock_top() + DIGIT_H + 1, remaining_ms, total_ms, C_BAR);
                macjr_display_flush(tty);
                shown = tenths;
                shown_state = RUN;
            }
        } else { /* DONE */
            if (shown_state != DONE) {
                draw_clock(0, C_URGENT);
                draw_bar(clock_top() + DIGIT_H + 1, 0, total_ms ? total_ms : 1, C_BAR);
                center(clock_top() - 2, 17, C_URGENT, "*** TIME'S UP ***");
                macjr_display_flush(tty);
                shown_state = DONE;
                if (run_command(command)) {
                    break; /* the command ran fine: the timer ends too */
                }
                /* otherwise the screen stays, keys ignored, until killed */
            }
        }

        sys_delay(state == RUN ? 20 : 50); /* tenths need a finer tick */
    }

    if (fd >= 0) {
        close(fd);
    }
    return 0;
}
