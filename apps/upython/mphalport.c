/*
 * MACJr I/O HAL for the MicroPython embed port.
 *
 * stdout → macjr_tty_write (LCD), UTF-8 turned into CP866
 * stdin  → sys_getkey with MK-52 → ASCII translation
 *
 * A USB keyboard (F + А↑) sends ASCII, used as it is; Enter comes as В↑,
 * Esc as Cx.
 *
 * Key layout (see components/hal/keyboard/keyboard.h):
 *
 *   Direct:   0-9 → '0'-'9',  . → '.',  + → '+',  − → '-',  × → '*',
 *             ÷ → '/',  ↔ → '=',  /-/ → '(',  ВП → ')',  А↑ → ' ',
 *             В↑ → '\n' (Enter),  ←ШГ → '\b' (backspace, as in every
 *             app),  Cx → ESC (drop the line, or exit on an empty one)
 *
 *   F-prefix: 1→'''  2→':'  3→','  4→'['  5→']'  6→'{'  7→'}'
 *             8→'"'  9→'_'  0→'%'  .→'!'  В↑→'\t'  ВП→'#'  ↔→'<'
 *             +→'>'  −→'@'  ×→'~'  ÷→'\\' /-/→'^'  А↑→'&'
 *
 *   K-prefix (letters a-z):
 *             1→a  2→b  3→c  4→d  5→e  6→f  7→g  8→h  9→i  0→j
 *             .→k  ↔→l  В↑→m  А↑→n  ВП→o  /-/→p  +→q  -→r
 *             ×→s  ÷→t  ↑↓→u  В/О→v  БП→w  ПП→x  ←ШГ→y  ШГ→→z
 */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "py/mphal.h"
#include "macjr.h"
#include "keyboard.h"

static macjr_tty_t *s_tty;

void upy_set_tty(macjr_tty_t *tty) { s_tty = tty; }

/* ---------- stdout ----------
 * The tty draws CP866, Python strings are UTF-8: Cyrillic (Ukrainian too),
 * box drawing and common punctuation get their CP866 glyphs, anything else
 * is '?'. A character split between two writes is put together. */

macjr_tty_t *upy_tty(void) { return s_tty; }

/* Unicode -> CP866 beyond the Russian letters (as apps/textviewer). */
static const unsigned short s_cp866[][2] = {
    {0x404, 0xF2}, {0x454, 0xF3}, {0x407, 0xF4}, {0x457, 0xF5}, /* Є є Ї ї */
    {0x40E, 0xF6}, {0x45E, 0xF7}, {0x406, 'I'}, {0x456, 'i'},   /* Ў ў І і */
    {0x490, 0x83}, {0x491, 0xA3},                               /* Ґ ґ as Г г */
    {0xB0, 0xF8}, {0x2219, 0xF9}, {0x2022, 0xF9}, {0xB7, 0xFA}, {0x221A, 0xFB},
    {0x2116, 0xFC}, {0xA4, 0xFD}, {0x25A0, 0xFE}, {0xA0, ' '},
    {0x2018, '\''}, {0x2019, '\''}, {0x201C, '"'}, {0x201D, '"'}, {0xAB, '"'},
    {0xBB, '"'}, {0x2013, '-'}, {0x2014, '-'}, {0x2026, '.'}, {0xA9, 'c'},
    /* arrows: the font's 0x18-0x1A (0x1B is ESC, so ← is '<') */
    {0x2191, 0x18}, {0x2193, 0x19}, {0x2192, 0x1A}, {0x2190, '<'}, {0x25B2, 0x1E}, {0x25BC, 0x1F},
    {0x2591, 0xB0}, {0x2592, 0xB1}, {0x2593, 0xB2}, {0x2502, 0xB3}, {0x2524, 0xB4},
    {0x2561, 0xB5}, {0x2562, 0xB6}, {0x2556, 0xB7}, {0x2555, 0xB8}, {0x2563, 0xB9},
    {0x2551, 0xBA}, {0x2557, 0xBB}, {0x255D, 0xBC}, {0x255C, 0xBD}, {0x255B, 0xBE},
    {0x2510, 0xBF}, {0x2514, 0xC0}, {0x2534, 0xC1}, {0x252C, 0xC2}, {0x251C, 0xC3},
    {0x2500, 0xC4}, {0x253C, 0xC5}, {0x255E, 0xC6}, {0x255F, 0xC7}, {0x255A, 0xC8},
    {0x2554, 0xC9}, {0x2569, 0xCA}, {0x2566, 0xCB}, {0x2560, 0xCC}, {0x2550, 0xCD},
    {0x256C, 0xCE}, {0x2567, 0xCF}, {0x2568, 0xD0}, {0x2564, 0xD1}, {0x2565, 0xD2},
    {0x2559, 0xD3}, {0x2558, 0xD4}, {0x2552, 0xD5}, {0x2553, 0xD6}, {0x256B, 0xD7},
    {0x256A, 0xD8}, {0x2518, 0xD9}, {0x250C, 0xDA}, {0x2588, 0xDB}, {0x2584, 0xDC},
    {0x258C, 0xDD}, {0x2590, 0xDE}, {0x2580, 0xDF},
};

static char cp866_of(unsigned cp) {
    if (cp < 0x80) {
        return (char)cp;
    }
    if (cp >= 0x410 && cp <= 0x43F) {
        return (char)(0x80 + cp - 0x410); /* А..п */
    }
    if (cp >= 0x440 && cp <= 0x44F) {
        return (char)(0xE0 + cp - 0x440); /* р..я */
    }
    if (cp == 0x401) {
        return (char)0xF0; /* Ё */
    }
    if (cp == 0x451) {
        return (char)0xF1; /* ё */
    }
    for (size_t i = 0; i < sizeof(s_cp866) / sizeof(s_cp866[0]); i++) {
        if (s_cp866[i][0] == cp) {
            return (char)s_cp866[i][1];
        }
    }
    return '?';
}

/* A UTF-8 decoder that keeps a part-sequence between calls. */
typedef struct {
    unsigned cp;
    int need; /* continuation bytes still to come */
} utf8_state_t;

/* Feed byte `b`; true when a character is complete (in *out). */
static bool utf8_feed(utf8_state_t *st, unsigned char b, char *out) {
    if (st->need > 0 && (b & 0xC0) == 0x80) {
        st->cp = (st->cp << 6) | (b & 0x3F);
        if (--st->need == 0) {
            *out = cp866_of(st->cp);
            return true;
        }
        return false;
    }
    bool broken = st->need > 0; /* a sequence cut short: '?' for it */
    st->need = 0;
    if (b < 0x80) {
        *out = (char)b;
    } else if (b >= 0xC2 && b <= 0xDF) {
        st->cp = b & 0x1F;
        st->need = 1;
    } else if (b >= 0xE0 && b <= 0xEF) {
        st->cp = b & 0x0F;
        st->need = 2;
    } else if (b >= 0xF0 && b <= 0xF4) {
        st->cp = b & 0x07;
        st->need = 3;
    } else {
        *out = '?';
        return true;
    }
    if (broken && st->need) {
        *out = '?';
        return true;
    }
    return st->need == 0;
}

/* UTF-8 `in` as CP866 into `out`, NUL-terminated, cut to fit. */
size_t upy_to_cp866(const char *in, size_t len, char *out, size_t out_len) {
    utf8_state_t st = {0, 0};
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < out_len; i++) {
        char c;
        if (utf8_feed(&st, (unsigned char)in[i], &c)) {
            out[n++] = c;
        }
    }
    out[n] = '\0';
    return n;
}

void mp_hal_stdout_tx_strn_cooked(const char *str, size_t len) {
    static utf8_state_t st;
    char buf[128];
    size_t n = 0;
    if (!s_tty) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        if (utf8_feed(&st, (unsigned char)str[i], &buf[n]) && ++n == sizeof(buf)) {
            macjr_tty_write(s_tty, buf, n);
            n = 0;
        }
    }
    if (n) {
        macjr_tty_write(s_tty, buf, n);
    }
    macjr_display_flush(s_tty);
}

/* ---------- stdin / key translation ---------- */

/* Small ring buffer so a single key press can emit 2-char sequences. */
#define BUF_SIZE 8
static char s_buf[BUF_SIZE];
static int  s_head, s_tail;

static void buf_put(char c) {
    int next = (s_tail + 1) % BUF_SIZE;
    if (next != s_head) { s_buf[s_tail] = c; s_tail = next; }
}
static void buf_puts(const char *s) { while (*s) buf_put(*s++); }

/* Prefix state: 0=none, 'F'=F held, 'K'=K held. */
static int s_prefix;

static void translate_key(int key) {
    if (key == KEY_MK_F) { s_prefix = 'F'; return; }
    if (key == KEY_MK_K) { s_prefix = 'K'; return; }

    /* Chords (system-level, shouldn't reach here, but skip them). */
    if (KBD_IS_CHORD(key)) return;

    /* A USB keyboard (F + А↑) types ASCII itself: 1-127, Cx (ESC) aside. */
    if (key > 0 && key < 128 && key != KEY_ESC) {
        s_prefix = 0;
        buf_put((char)key);
        return;
    }

    int pfx = s_prefix;
    s_prefix = 0;

    if (pfx == 'K') {
        /* K + key → letter */
        switch (key) {
        case KEY_MK_1:        buf_put('a'); return;
        case KEY_MK_2:        buf_put('b'); return;
        case KEY_MK_3:        buf_put('c'); return;
        case KEY_MK_4:        buf_put('d'); return;
        case KEY_MK_5:        buf_put('e'); return;
        case KEY_MK_6:        buf_put('f'); return;
        case KEY_MK_7:        buf_put('g'); return;
        case KEY_MK_8:        buf_put('h'); return;
        case KEY_MK_9:        buf_put('i'); return;
        case KEY_MK_0:        buf_put('j'); return;
        case KEY_MK_DOT:      buf_put('k'); return;
        case KEY_MK_SWAP:     buf_put('l'); return;
        case KEY_MK_ENTER:    buf_put('m'); return;
        case KEY_MK_A_UP:     buf_put('n'); return;
        case KEY_MK_EE:       buf_put('o'); return;
        case KEY_MK_NEG:      buf_put('p'); return;
        case KEY_MK_PLUS:     buf_put('q'); return;
        case KEY_MK_MINUS:    buf_put('r'); return;
        case KEY_MK_MUL:      buf_put('s'); return;
        case KEY_MK_DIV:      buf_put('t'); return;
        case KEY_MK_UPDOWN:   buf_put('u'); return;
        case KEY_MK_VO:       buf_put('v'); return;
        case KEY_MK_BP:       buf_put('w'); return;
        case KEY_MK_PP:       buf_put('x'); return;
        case KEY_MK_STEP_BCK: buf_put('y'); return;
        case KEY_MK_STEP_FWD: buf_put('z'); return;
        default:              return;
        }
    }

    if (pfx == 'F') {
        /* F + key → punctuation / multi-char operators */
        switch (key) {
        case KEY_MK_1:     buf_put('\'');   return;
        case KEY_MK_2:     buf_put(':');    return;
        case KEY_MK_3:     buf_put(',');    return;
        case KEY_MK_4:     buf_put('[');    return;
        case KEY_MK_5:     buf_put(']');    return;
        case KEY_MK_6:     buf_put('{');    return;
        case KEY_MK_7:     buf_put('}');    return;
        case KEY_MK_8:     buf_put('"');    return;
        case KEY_MK_9:     buf_put('_');    return;
        case KEY_MK_0:     buf_put('%');    return;
        case KEY_MK_DOT:   buf_put('!');    return;
        case KEY_MK_ENTER: buf_put('\t');   return;
        case KEY_MK_EE:    buf_put('#');    return;
        case KEY_MK_SWAP:  buf_puts("==");  return; /* equality */
        case KEY_MK_PLUS:  buf_puts("+=");  return;
        case KEY_MK_MINUS: buf_puts("-=");  return;
        case KEY_MK_MUL:   buf_puts("**");  return; /* power */
        case KEY_MK_DIV:   buf_puts("//");  return; /* floor div */
        case KEY_MK_NEG:   buf_put('^');    return;
        case KEY_MK_A_UP:  buf_put('&');    return;
        default:           return;
        }
    }

    /* No prefix: direct ASCII */
    switch (key) {
    case KEY_MK_0:     buf_put('0'); return;
    case KEY_MK_1:     buf_put('1'); return;
    case KEY_MK_2:     buf_put('2'); return;
    case KEY_MK_3:     buf_put('3'); return;
    case KEY_MK_4:     buf_put('4'); return;
    case KEY_MK_5:     buf_put('5'); return;
    case KEY_MK_6:     buf_put('6'); return;
    case KEY_MK_7:     buf_put('7'); return;
    case KEY_MK_8:     buf_put('8'); return;
    case KEY_MK_9:     buf_put('9'); return;
    case KEY_MK_DOT:   buf_put('.'); return;
    case KEY_MK_PLUS:  buf_put('+'); return;
    case KEY_MK_MINUS: buf_put('-'); return;
    case KEY_MK_MUL:   buf_put('*'); return;
    case KEY_MK_DIV:   buf_put('/'); return;
    case KEY_MK_NEG:   buf_put('('); return; /* /-/ → ( */
    case KEY_MK_EE:    buf_put(')'); return; /* ВП  → ) */
    case KEY_MK_SWAP:  buf_put('='); return; /* ↔   → = */
    case KEY_MK_A_UP:  buf_put(' '); return; /* А↑  → space */
    case KEY_MK_ENTER: buf_put('\n'); return;
    case KEY_MK_STEP_BCK: buf_put('\b'); return; /* ←ШГ → backspace */
    case KEY_ESC:      buf_put(0x1b); return; /* Cx  → ESC: back */
    default:           return;
    }
}

int mp_hal_stdin_rx_chr(void) {
    while (s_head == s_tail) {
        int key = sys_getkey();
        translate_key(key);
    }
    char c = s_buf[s_head];
    s_head = (s_head + 1) % BUF_SIZE;
    return (unsigned char)c;
}

/* ---------- check_esp_err ----------
 * As in MicroPython's esp32 port: an ESP-IDF error becomes OSError(errno,
 * name), with the common codes mapped to their POSIX numbers. */

#include "py/mperrno.h"
#include "py/runtime.h"
#include "esp_err.h"

void check_esp_err_(esp_err_t code) {
    if (code == ESP_OK) {
        return;
    }
    mp_int_t pcode = -code;
    switch (code) {
    case ESP_ERR_NO_MEM:        pcode = MP_ENOMEM; break;
    case ESP_ERR_TIMEOUT:       pcode = MP_ETIMEDOUT; break;
    case ESP_ERR_NOT_SUPPORTED: pcode = MP_EOPNOTSUPP; break;
    default: break;
    }
    const char *name = esp_err_to_name(code);
    mp_obj_t args[2] = {MP_OBJ_NEW_SMALL_INT(pcode), mp_obj_new_str(name, strlen(name))};
    nlr_raise(mp_obj_new_exception_args(&mp_type_OSError, 2, args));
}

