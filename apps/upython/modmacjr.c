/*
 * The macjr module: what a full-screen console program in Python needs
 * beyond print() -- the tty's size, raw keys and the app header.
 *
 *   import macjr
 *   macjr.cols(), macjr.rows()   the tty's size in cells (never assume 40x15)
 *   macjr.getkey()               wait for a key, its raw code: KEY_UP,
 *                                KEY_DOWN, KEY_ENTER, KEY_ESC... (below),
 *                                ASCII from a USB keyboard
 *   macjr.header(title)          the header bar on the top row, as the
 *                                firmware's screens draw it; the cursor goes
 *                                to the start of row 2
 *   macjr.mem()                  free bytes of the board's heap, shared by
 *                                all programs: (internal SRAM, PSRAM)
 *   macjr.log(level, tag, text)  a record in the system log (logdev.h),
 *                                dated by the firmware: level 0 error, 1
 *                                warning, 2 info, 3 debug. `import
 *                                logging` (lib/logging.py) is the usual way
 *
 * Text goes out with print() and ANSI escapes ("\x1b[H", "\x1b[2J",
 * "\x1b[r;cH", colors); UTF-8 shows in CP866 (mphalport.c).
 */
#include <string.h>

#include "esp_heap_caps.h"
#include "logdev.h"
#include "macjr.h"
#include "py/runtime.h"

macjr_tty_t *upy_tty(void);                                   /* mphalport.c */
size_t upy_to_cp866(const char *in, size_t len, char *out, size_t out_len);

static mp_obj_t macjr_cols(void) {
    return MP_OBJ_NEW_SMALL_INT(macjr_tty_cols(upy_tty()));
}
static MP_DEFINE_CONST_FUN_OBJ_0(macjr_cols_obj, macjr_cols);

static mp_obj_t macjr_rows(void) {
    return MP_OBJ_NEW_SMALL_INT(macjr_tty_rows(upy_tty()));
}
static MP_DEFINE_CONST_FUN_OBJ_0(macjr_rows_obj, macjr_rows);

static mp_obj_t macjr_getkey(void) {
    return MP_OBJ_NEW_SMALL_INT(sys_getkey());
}
static MP_DEFINE_CONST_FUN_OBJ_0(macjr_getkey_obj, macjr_getkey);

static mp_obj_t macjr_header(mp_obj_t title_in) {
    size_t len;
    const char *title = mp_obj_str_get_data(title_in, &len);
    char cp[128];
    upy_to_cp866(title, len, cp, sizeof(cp));
    macjr_tty_header(upy_tty(), cp);
    macjr_display_flush(upy_tty());
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(macjr_header_obj, macjr_header);

static mp_obj_t macjr_mem(void) {
    mp_obj_t t[2] = {
        mp_obj_new_int_from_uint(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
        mp_obj_new_int_from_uint(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
    };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(macjr_mem_obj, macjr_mem);

static mp_obj_t macjr_log(mp_obj_t level, mp_obj_t tag_in, mp_obj_t text_in) {
    size_t len;
    char tag[LOG_NAME_MAX], text[LOG_BODY_MAX];
    const char *s = mp_obj_str_get_data(tag_in, &len);
    upy_to_cp866(s, len, tag, sizeof(tag));
    s = mp_obj_str_get_data(text_in, &len);
    upy_to_cp866(s, len, text, sizeof(text));
    if (log_write(mp_obj_get_int(level), tag, "%s", text) != 0) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no system log"));
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(macjr_log_obj, macjr_log);

static const mp_rom_map_elem_t macjr_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_macjr) },
    { MP_ROM_QSTR(MP_QSTR_cols), MP_ROM_PTR(&macjr_cols_obj) },
    { MP_ROM_QSTR(MP_QSTR_rows), MP_ROM_PTR(&macjr_rows_obj) },
    { MP_ROM_QSTR(MP_QSTR_getkey), MP_ROM_PTR(&macjr_getkey_obj) },
    { MP_ROM_QSTR(MP_QSTR_header), MP_ROM_PTR(&macjr_header_obj) },
    { MP_ROM_QSTR(MP_QSTR_mem), MP_ROM_PTR(&macjr_mem_obj) },
    { MP_ROM_QSTR(MP_QSTR_log), MP_ROM_PTR(&macjr_log_obj) },
    /* MK-52 keys (keyboard.h) */
    { MP_ROM_QSTR(MP_QSTR_KEY_ESC), MP_ROM_INT(27) },     /* Cx */
    { MP_ROM_QSTR(MP_QSTR_KEY_ENTER), MP_ROM_INT(148) },  /* В↑ */
    { MP_ROM_QSTR(MP_QSTR_KEY_UP), MP_ROM_INT(156) },     /* П→x */
    { MP_ROM_QSTR(MP_QSTR_KEY_DOWN), MP_ROM_INT(157) },    /* x→П */
    { MP_ROM_QSTR(MP_QSTR_KEY_HOME), MP_ROM_INT(151) },    /* ←ШГ */
    { MP_ROM_QSTR(MP_QSTR_KEY_END), MP_ROM_INT(155) },     /* ШГ→ */
    { MP_ROM_QSTR(MP_QSTR_KEY_PLUS), MP_ROM_INT(142) },    /* + */
    { MP_ROM_QSTR(MP_QSTR_KEY_MINUS), MP_ROM_INT(144) },   /* − */
};
static MP_DEFINE_CONST_DICT(macjr_globals, macjr_globals_table);

const mp_obj_module_t upy_macjr_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&macjr_globals,
};
MP_REGISTER_MODULE(MP_QSTR_macjr, upy_macjr_module);
