/*
 * machine.UART: the ESP32-S3's UART0, UART1 and UART2 (components/hal/uart,
 * uart_port.h), the port's part of extmod/machine_uart.c
 * (MICROPY_PY_MACHINE_UART_INCLUDEFILE, included by it). As the esp32
 * port's machine_uart.c has it:
 *
 *   UART(id, baudrate, bits, parity, stop, *, tx, rx, rts, cts, txbuf,
 *        rxbuf, timeout, timeout_char, invert, flow)
 *   init(...), deinit(), read, readline, readinto, write, any, txdone,
 *   flush; UART.INV_TX, INV_RX; UART.RTS, UART.CTS
 *
 * What isn't given stays as the port has it: the board's settings to
 * start with (uart_port.h), pins included --
 *
 *   UART(0)  TX 43, RX 44, 115200: the firmware's log line, which shares it
 *   UART(1)  the DB9 connector: TX 17, RX 18, 9600, or as DB9_CONTROL or
 *            a script left the format and inversion since boot; its RTS
 *            and CTS are wired to 3.3 V and GND, not to the UART
 *   UART(2)  no pins: give tx= and rx=
 *
 * and a pin of -1 is "as it is". The firmware gives the ports back when
 * the script ends (UART0 to the log, UART1 to TX 17, RX 18 without flow
 * control, UART2 off); deinit() does it now.
 *
 * Differences: only TX and RX invert (no INV_RTS, INV_CTS); no irq() and
 * sendbreak(); the receive buffer is 1 KB and
 * nothing is sent from a transmit buffer (writes wait for room in the
 * 128-byte FIFO), so txbuf= and rxbuf= are taken and ignored. Reading
 * waits in 1 ms sleeps between non-blocking reads, so a script stuck in
 * read() still ends at F+Cx. And two methods more, for a port
 * given those pins: rts() is whether RTS is asserted, rts(v) asserts
 * or releases it (not while it is under flow control); cts() is whether
 * the device asserts CTS.
 *
 *   >>> from machine import UART
 *   >>> u = UART(2, 115200, tx=6, rx=7, timeout=100)
 *   >>> g = UART(1, 9600, timeout=1000); g.readline()
 */
#include "py/mperrno.h"
#include "py/mphal.h"
#include "py/runtime.h"
#include "py/stream.h"

#include "driver/gpio.h"
#include "uart_port.h"

/* upython/machine_pin.c: a Pin or a GPIO number, checked */
gpio_num_t machine_pin_get_id(mp_obj_t pin_in);

#define RXBUF   1024 /* as uart_port.c has it */
#define FIFO    128

typedef struct _machine_uart_obj_t {
    mp_obj_base_t base;
    uint8_t id;
    uint32_t timeout;      /* ms to wait for the first byte */
    uint32_t timeout_char; /* ms to wait for each next one */
} machine_uart_obj_t;

/* One object a port, outside the GC heap: UART(1) twice is the same one. */
static machine_uart_obj_t s_uart[UART_PORTS];

static void check(esp_err_t err) {
    if (err == ESP_ERR_INVALID_ARG) {
        mp_raise_ValueError(NULL);
    } else if (err != ESP_OK) {
        mp_raise_OSError(err == ESP_ERR_INVALID_STATE ? MP_EPERM : MP_EIO);
    }
}

/* UART.rts([value]) */
static mp_obj_t machine_uart_rts(size_t n_args, const mp_obj_t *args) {
    machine_uart_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (n_args == 1) {
        return mp_obj_new_bool(uart_port_rts(self->id));
    }
    esp_err_t err = uart_port_set_rts(self->id, mp_obj_is_true(args[1]));
    if (err == ESP_ERR_INVALID_STATE) {
        mp_raise_ValueError(MP_ERROR_TEXT("RTS is under flow control"));
    }
    check(err);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_uart_rts_obj, 1, 2, machine_uart_rts);

/* UART.cts() */
static mp_obj_t machine_uart_cts(mp_obj_t self_in) {
    machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_obj_new_bool(uart_port_cts(self->id));
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_uart_cts_obj, machine_uart_cts);

#define MICROPY_PY_MACHINE_UART_CLASS_CONSTANTS \
    { MP_ROM_QSTR(MP_QSTR_INV_TX), MP_ROM_INT(UART_INV(UART_SIG_TXD)) }, \
    { MP_ROM_QSTR(MP_QSTR_INV_RX), MP_ROM_INT(UART_INV(UART_SIG_RXD)) }, \
    { MP_ROM_QSTR(MP_QSTR_RTS), MP_ROM_INT(UART_FLOW_RTS) }, \
    { MP_ROM_QSTR(MP_QSTR_CTS), MP_ROM_INT(UART_FLOW_CTS) }, \
    { MP_ROM_QSTR(MP_QSTR_rts), MP_ROM_PTR(&machine_uart_rts_obj) }, \
    { MP_ROM_QSTR(MP_QSTR_cts), MP_ROM_PTR(&machine_uart_cts_obj) },

/* "A|B" for the bits of `mask` named in `names` */
static void print_mask(const mp_print_t *print, unsigned mask, const char *const *names, int n) {
    const char *sep = "";
    for (int i = 0; i < n; i++) {
        if (mask & (1u << i)) {
            mp_printf(print, "%s%s", sep, names[i]);
            sep = "|";
        }
    }
}

static void mp_machine_uart_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    static const char *const inv_names[] = {"INV_TX", "INV_RX"};
    static const char *const flow_names[] = {"RTS", "CTS"};
    machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uart_port_format_t fmt;
    uart_port_pins_t pins;
    uart_port_get_format(self->id, &fmt);
    uart_port_get_pins(self->id, &pins);
    mp_printf(print, "UART(%u, baudrate=%u, bits=%u, parity=%s, stop=%u, tx=%d, rx=%d, rts=%d, cts=%d, "
        "txbuf=0, rxbuf=%u, timeout=%u, timeout_char=%u",
        self->id, (unsigned)fmt.baud, fmt.data_bits, fmt.parity == 'N' ? "None" : fmt.parity == 'O' ? "1" : "0",
        fmt.stop_bits, pins.tx, pins.rx, pins.rts, pins.cts, RXBUF, (unsigned)self->timeout,
        (unsigned)self->timeout_char);
    unsigned inv = uart_port_inverse(self->id);
    if (inv) {
        mp_print_str(print, ", invert=");
        print_mask(print, inv, inv_names, MP_ARRAY_SIZE(inv_names));
    }
    unsigned flow = uart_port_flow(self->id);
    if (flow) {
        mp_print_str(print, ", flow=");
        print_mask(print, flow, flow_names, MP_ARRAY_SIZE(flow_names));
    }
    mp_print_str(print, ")");
}

/* A tx=/rx=/rts=/cts= argument: a Pin or a GPIO number; -1 or none given:
 * as it is. */
static int pin_arg(mp_obj_t arg) {
    if (arg == MP_OBJ_NULL || (mp_obj_is_int(arg) && mp_obj_get_int(arg) == -1)) {
        return UART_PIN_KEEP;
    }
    return machine_pin_get_id(arg);
}

static void mp_machine_uart_init_helper(machine_uart_obj_t *self, size_t n_args, const mp_obj_t *pos_args,
    mp_map_t *kw_args) {
    enum { ARG_baudrate, ARG_bits, ARG_parity, ARG_stop, ARG_tx, ARG_rx, ARG_rts, ARG_cts, ARG_txbuf, ARG_rxbuf,
           ARG_timeout, ARG_timeout_char, ARG_invert, ARG_flow };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_baudrate, MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_bits, MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_parity, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_stop, MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_tx, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_rx, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_rts, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_cts, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_txbuf, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = -1} },
        { MP_QSTR_rxbuf, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = -1} },
        { MP_QSTR_timeout, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = -1} },
        { MP_QSTR_timeout_char, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = -1} },
        { MP_QSTR_invert, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = -1} },
        { MP_QSTR_flow, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = -1} },
    };
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);
    int id = self->id;

    check(uart_port_open(id)); /* given back when the script ends */

    uart_port_pins_t pins = {
        pin_arg(args[ARG_tx].u_obj), pin_arg(args[ARG_rx].u_obj),
        pin_arg(args[ARG_rts].u_obj), pin_arg(args[ARG_cts].u_obj),
    };
    if (uart_port_set_pins(id, &pins) != ESP_OK) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid pin"));
    }

    uart_port_format_t fmt;
    uart_port_get_format(id, &fmt);
    if (args[ARG_baudrate].u_int > 0) {
        fmt.baud = args[ARG_baudrate].u_int;
    }
    if (args[ARG_bits].u_int != 0) {
        fmt.data_bits = args[ARG_bits].u_int;
    }
    mp_obj_t parity = args[ARG_parity].u_obj;
    if (parity == mp_const_none) {
        fmt.parity = 'N';
    } else if (parity != MP_OBJ_NULL) {
        fmt.parity = mp_obj_get_int(parity) & 1 ? 'O' : 'E';
    }
    if (args[ARG_stop].u_int != 0) {
        fmt.stop_bits = args[ARG_stop].u_int;
    }
    if (uart_port_set_format(id, &fmt) != ESP_OK) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid format: bits 5-8, stop 1 or 2, baudrate up to 5000000"));
    }

    if (args[ARG_invert].u_int != -1 && uart_port_set_inverse(id, args[ARG_invert].u_int) != ESP_OK) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid inversion mask: UART.INV_TX, UART.INV_RX"));
    }
    if (args[ARG_flow].u_int != -1 && uart_port_set_flow(id, args[ARG_flow].u_int) != ESP_OK) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid flow control mask, or no pin for it"));
    }

    if (args[ARG_timeout].u_int != -1) {
        self->timeout = args[ARG_timeout].u_int;
    }
    if (args[ARG_timeout_char].u_int != -1) {
        self->timeout_char = args[ARG_timeout_char].u_int;
    }
    /* at least a whole character's time (12 bits), as the esp32 port has it */
    uint32_t char_ms = 12000 / fmt.baud + 1;
    if (self->timeout_char < char_ms) {
        self->timeout_char = char_ms;
    }
    uart_port_flush_input(id); /* nothing from the settings before */
}

static mp_obj_t mp_machine_uart_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
    const mp_obj_t *args) {
    mp_arg_check_num(n_args, n_kw, 1, MP_OBJ_FUN_ARGS_MAX, true);
    mp_int_t id = mp_obj_get_int(args[0]);
    if (id < 0 || id >= UART_PORTS) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("UART(%d) does not exist"), (int)id);
    }
    machine_uart_obj_t *self = &s_uart[id];
    if (self->base.type == NULL) {
        self->base.type = type;
        self->id = id;
    }
    mp_map_t kw_args;
    mp_map_init_fixed_table(&kw_args, n_kw, args + n_args);
    mp_machine_uart_init_helper(self, n_args - 1, args + 1, &kw_args);
    return MP_OBJ_FROM_PTR(self);
}

/* Give the port back now (uart_port.h), as at the script's end. */
static void mp_machine_uart_deinit(machine_uart_obj_t *self) {
    uart_port_close(self->id);
}

static mp_int_t mp_machine_uart_any(machine_uart_obj_t *self) {
    return uart_port_available(self->id);
}

static bool mp_machine_uart_txdone(machine_uart_obj_t *self) {
    return uart_port_tx_done(self->id);
}

/* Up to `size` bytes: the first within `timeout`, each next within
 * `timeout_char` of the one before. */
static mp_uint_t mp_machine_uart_read(mp_obj_t self_in, void *buf_in, mp_uint_t size, int *errcode) {
    machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint8_t *buf = buf_in;
    if (size == 0) {
        return 0;
    }
    if (!uart_port_is_open(self->id)) {
        *errcode = MP_EPERM; /* after deinit() */
        return MP_STREAM_ERROR;
    }
    mp_uint_t got = 0;
    mp_uint_t since = mp_hal_ticks_ms();
    for (;;) {
        size_t n = uart_port_read(self->id, buf + got, size - got);
        if (n) {
            got += n;
            since = mp_hal_ticks_ms();
        }
        if (got == size || mp_hal_ticks_ms() - since >= (got ? self->timeout_char : self->timeout)) {
            break;
        }
        mp_hal_delay_ms(1); /* ends at a kill */
    }
    if (got == 0) {
        *errcode = MP_EAGAIN;
        return MP_STREAM_ERROR;
    }
    return got;
}

static mp_uint_t mp_machine_uart_write(mp_obj_t self_in, const void *buf_in, mp_uint_t size, int *errcode) {
    machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
    const uint8_t *buf = buf_in;
    if (!uart_port_is_open(self->id)) {
        *errcode = MP_EPERM;
        return MP_STREAM_ERROR;
    }
    mp_uint_t done = 0;
    while (done < size) {
        size_t n = uart_port_write(self->id, buf + done, size - done);
        done += n;
        if (!n) {
            mp_hal_delay_ms(1); /* the FIFO is full (or CTS holds it); ends at a kill */
        }
    }
    return done;
}

static mp_uint_t mp_machine_uart_ioctl(mp_obj_t self_in, mp_uint_t request, uintptr_t arg, int *errcode) {
    machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (request == MP_STREAM_POLL) {
        mp_uint_t ret = 0;
        if ((arg & MP_STREAM_POLL_RD) && uart_port_available(self->id)) {
            ret |= MP_STREAM_POLL_RD;
        }
        if (arg & MP_STREAM_POLL_WR) {
            ret |= MP_STREAM_POLL_WR;
        }
        return ret;
    }
    if (request == MP_STREAM_FLUSH) {
        /* the FIFO's worth of 13-bit symbols, twice over, as the esp32 port */
        uart_port_format_t fmt;
        uart_port_get_format(self->id, &fmt);
        mp_uint_t limit = (FIFO + 3) * 13000 * 2 / fmt.baud + 2;
        mp_uint_t start = mp_hal_ticks_ms();
        while (!uart_port_tx_done(self->id)) {
            if (mp_hal_ticks_ms() - start >= limit) {
                *errcode = MP_ETIMEDOUT;
                return MP_STREAM_ERROR;
            }
            mp_hal_delay_ms(1);
        }
        return 0;
    }
    *errcode = MP_EINVAL;
    return MP_STREAM_ERROR;
}
