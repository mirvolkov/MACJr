/*
 * SNAKE.ELF -- Snake in the text console. A console app: it draws only
 * through the tty, with CP866 block and box-drawing glyphs and ANSI colour.
 * The field on the left (two characters per cell, so the cells look
 * square) takes the tty's height and the width the status panel on the
 * right leaves: 13x13 on the 40x15 screen.
 *
 * Keys as in Tetris (MK-52 digits, an inverted T): 5 up, 1 left, 3 right,
 * 2 down, 0 pause; Cx exit. After a game over, В↑ starts again.
 *
 * The snake eats the red food and grows by one; every 5 eaten it speeds
 * up. Hitting a wall or itself ends the game. Only the cells that change
 * are drawn on each step: the new head, the old head (now body), the tail
 * that moved on and the new food.
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "macjr.h"
#include "keyboard.h"
#include "monitor.h"
#include "tty/tty.h"

#define PANEL_W 10 /* "LEVEL 1234" */
#define GW_MIN  6
#define GH_MIN  4
#define GW_MAX  120 /* cell coordinates are bytes */

/* The field, from the tty's size (layout()): GH rows inside the frame,
 * GW cells across what the panel leaves (a gap and a column at the right
 * edge kept free). */
static int GW, GH, MAXLEN;
static int PANEL;  /* panel column, right of the field */
static int ROWS;   /* tty rows: the hints sit at the bottom */

/* CP866 box-drawing + block glyphs */
#define TL "\xC9"      /* ╔ */
#define TR "\xBB"      /* ╗ */
#define BL "\xC8"      /* ╚ */
#define BR "\xBC"      /* ╝ */
#define HZ "\xCD"      /* ═ */
#define VT "\xBA"      /* ║ */
#define BLK "\xDB\xDB" /* ██ : one cell, two chars wide */

#define C_BODY "92" /* green */
#define C_HEAD "93" /* yellow */
#define C_FOOD "91" /* red */

enum { UP, RIGHT, DOWN, LEFT };
static const int8_t DX[4] = {0, 1, 0, -1};
static const int8_t DY[4] = {-1, 0, 1, 0};

static uint8_t *s_occ;        /* GH rows of GW, 1: snake */
static uint8_t *s_x, *s_y;    /* MAXLEN each: the body, a ring, head at s_head */
#define OCC(x, y) s_occ[(y) * GW + (x)]
static int s_head, s_len;
static int s_dir;
static int s_queue[2], s_queued; /* turns typed ahead, one per step */
static int s_fx, s_fy;           /* the food; -1: none (the field is full) */
static unsigned s_score, s_level;
static bool s_over, s_paused;
static macjr_tty_t *s_tty;

static uint32_t s_rng = 2463534242u;
static uint32_t rnd(void) {
    uint32_t x = s_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_rng = x;
    return x;
}

/* --- rendering (tty only) --- */
static char s_buf[4096];
static size_t s_n;

static void put(const char *s) {
    size_t l = strlen(s);
    if (s_n + l > sizeof s_buf) { /* full: out with it, the screen shows it at flush() */
        macjr_tty_write(s_tty, s_buf, s_n);
        s_n = 0;
    }
    memcpy(s_buf + s_n, s, l);
    s_n += l;
}

static void at(int row, int col) {
    char b[32];
    snprintf(b, sizeof b, "\033[%d;%dH", row, col);
    put(b);
}

static void flush(void) {
    macjr_tty_write(s_tty, s_buf, s_n);
    macjr_display_flush(s_tty);
    s_n = 0;
}

/* One field cell: a block in `color`, or blank for NULL. */
static void cell(int x, int y, const char *color) {
    at(y + 2, 2 + x * 2);
    if (color) {
        char b[16];
        snprintf(b, sizeof b, "\033[%sm" BLK "\033[0m", color);
        put(b);
    } else {
        put("  ");
    }
}

static void panel(void) {
    char b[32];
    at(4, PANEL);
    snprintf(b, sizeof b, "%-10u", s_score);
    put(b);
    at(7, PANEL);
    snprintf(b, sizeof b, "%-10d", s_len);
    put(b);
    at(9, PANEL);
    snprintf(b, sizeof b, "\033[94mLEVEL\033[0m %-4u", s_level);
    put(b);
}

/* The whole screen: frame, field, panel, and a message over the field. */
static void render(void) {
    s_n = 0;
    put("\033[2J");
    at(1, 1);
    put(TL);
    for (int i = 0; i < GW * 2; i++) {
        put(HZ);
    }
    put(TR);
    for (int y = 0; y < GH; y++) {
        at(y + 2, 1);
        put(VT);
        at(y + 2, 2 + GW * 2);
        put(VT);
    }
    at(GH + 2, 1);
    put(BL);
    for (int i = 0; i < GW * 2; i++) {
        put(HZ);
    }
    put(BR);

    for (int i = 0; i < s_len; i++) {
        int k = (s_head - i + MAXLEN) % MAXLEN;
        cell(s_x[k], s_y[k], i == 0 ? C_HEAD : C_BODY);
    }
    if (s_fx >= 0) {
        cell(s_fx, s_fy, C_FOOD);
    }

    at(1, PANEL);
    put("\033[97mSNAKE\033[0m");
    at(3, PANEL);
    put("\033[94mSCORE\033[0m");
    at(6, PANEL);
    put("\033[94mLENGTH\033[0m");
    panel();
    at(ROWS - 3, PANEL);
    put("5 1 3 2");
    at(ROWS - 2, PANEL);
    put("0 pause");
    at(ROWS, PANEL);
    put("Cx exit");

    /* messages centered over the field */
    int mid = 2 + GH / 2, col = 2 + (GW * 2 - 11) / 2; /* 11: " GAME OVER " */
    if (s_over) {
        at(mid - 1, col);
        put("\033[91m" " GAME OVER " "\033[0m");
        at(mid + 1, col);
        put("\033[97m" "  \x18 again  " "\033[0m");
    } else if (s_paused) {
        at(mid, col + 1);
        put("\033[97m" " PAUSED " "\033[0m");
    }
    flush();
}

/* --- the game --- */

/* The food on an empty cell, picked at random; none if the field is full. */
static void place_food(void) {
    int empty = MAXLEN - s_len;
    if (empty <= 0) {
        s_fx = s_fy = -1;
        return;
    }
    int n = (int)(rnd() % (uint32_t)empty);
    for (int y = 0; y < GH; y++) {
        for (int x = 0; x < GW; x++) {
            if (!OCC(x, y) && n-- == 0) {
                s_fx = x;
                s_fy = y;
                return;
            }
        }
    }
}

static void reset(void) {
    memset(s_occ, 0, (size_t)MAXLEN);
    s_len = 3;
    s_head = s_len - 1;
    for (int i = 0; i < s_len; i++) { /* in the middle, heading right */
        s_x[i] = (uint8_t)(GW / 2 - 2 + i);
        s_y[i] = GH / 2;
        OCC(s_x[i], s_y[i]) = 1;
    }
    s_dir = RIGHT;
    s_queued = 0;
    s_score = s_level = 0;
    s_over = s_paused = false;
    place_food();
}

static unsigned step_ms(void) {
    unsigned d = 220 - s_level * 15;
    return d < 80 ? 80 : d;
}

/* A turn typed: queued for the next steps (two at most, so a quick 3-then-
 * 2 makes a tight U-turn), unless it goes back the way the snake came. */
static void turn(int dir) {
    int last = s_queued ? s_queue[s_queued - 1] : s_dir;
    if (s_queued == 2 || dir == last || dir == (last + 2) % 4) {
        return;
    }
    s_queue[s_queued++] = dir;
}

/* One move. Draws what changed (into s_buf); false: game over. */
static bool step(void) {
    if (s_queued) {
        s_dir = s_queue[0];
        s_queue[0] = s_queue[1];
        s_queued--;
    }
    int hx = s_x[s_head], hy = s_y[s_head];
    int nx = hx + DX[s_dir], ny = hy + DY[s_dir];
    if (nx < 0 || nx >= GW || ny < 0 || ny >= GH) {
        return false;
    }
    bool grow = nx == s_fx && ny == s_fy;
    int tail = (s_head - s_len + 1 + MAXLEN) % MAXLEN;
    if (!grow) {
        OCC(s_x[tail], s_y[tail]) = 0; /* the tail moves on: the head may take its cell */
    }
    if (OCC(nx, ny)) {
        if (!grow) {
            OCC(s_x[tail], s_y[tail]) = 1;
        }
        return false;
    }

    if (!grow) {
        cell(s_x[tail], s_y[tail], NULL);
    }
    cell(hx, hy, C_BODY);
    s_head = (s_head + 1) % MAXLEN;
    s_x[s_head] = (uint8_t)nx;
    s_y[s_head] = (uint8_t)ny;
    OCC(nx, ny) = 1;
    cell(nx, ny, C_HEAD);

    if (grow) {
        s_len++;
        s_score++;
        s_level = s_score / 5;
        place_food();
        if (s_fx < 0) {
            return false; /* the field is full: nowhere to go */
        }
        cell(s_fx, s_fy, C_FOOD);
        panel();
    }
    return true;
}

/* The field from the tty's size; false if it is too small for a game. */
static bool layout(void) {
    ROWS = macjr_tty_rows(s_tty);
    GH = ROWS - 2;
    GW = (macjr_tty_cols(s_tty) - 2 - 1 - PANEL_W - 1) / 2; /* frame, gap, panel, free column */
    if (GW > GW_MAX) {
        GW = GW_MAX;
    }
    if (GH > GW_MAX) {
        GH = GW_MAX;
    }
    MAXLEN = GW * GH;
    PANEL = 2 + GW * 2 + 2;
    return GW >= GW_MIN && GH >= GH_MIN;
}

int main(int argc, char *argv[], macjr_tty_t *tty) {
    (void)argc;
    (void)argv;
    s_tty = tty;
    if (!layout()) {
        printf("SNAKE: the screen is too small\n");
        return 1;
    }
    s_occ = malloc((size_t)MAXLEN);
    s_x = malloc((size_t)MAXLEN);
    s_y = malloc((size_t)MAXLEN);
    if (!s_occ || !s_x || !s_y) {
        free(s_occ);
        free(s_x);
        free(s_y);
        return 1;
    }
    s_rng ^= sys_millis() * 2654435761u;
    if (!s_rng) {
        s_rng = 1;
    }

    int fd = open(KBD_DEV_PATH, O_RDONLY);
    if (fd >= 0) {
        fcntl(fd, F_SETFL, O_NONBLOCK);
    }

    reset();
    render();
    unsigned last = sys_millis();

    for (;;) {
        bool redraw = false;
        uint8_t key;
        while (fd >= 0 && read(fd, &key, 1) == 1) {
            if (KBD_IS_CHORD(key)) {
                continue;
            }
            if (key == KEY_ESC) {
                goto done;
            }
            if (s_over) {
                if (key == KEY_MK_ENTER) {
                    reset();
                    last = sys_millis();
                    redraw = true;
                }
                continue;
            }
            if (key == KEY_MK_0) {
                s_paused = !s_paused;
                last = sys_millis();
                redraw = true;
                continue;
            }
            if (s_paused) {
                continue;
            }
            switch (key) {
            case KEY_MK_5: turn(UP); break;
            case KEY_MK_1: turn(LEFT); break;
            case KEY_MK_3: turn(RIGHT); break;
            case KEY_MK_2: turn(DOWN); break;
            default: break;
            }
        }

        if (monitor_is_open()) {
            sys_delay(50);
            continue;
        }

        if (redraw) {
            render();
        } else if (!s_over && !s_paused && sys_millis() - last >= step_ms()) {
            last = sys_millis();
            s_n = 0;
            if (step()) {
                flush();
            } else {
                s_over = true;
                render();
            }
        }
        sys_delay(10);
    }

done:
    if (fd >= 0) {
        close(fd);
    }
    free(s_occ);
    free(s_x);
    free(s_y);
    return 0;
}
