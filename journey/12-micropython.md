# 12. A Python on the calculator

MACJr got its first programming language beyond MK-52 keystrokes: MicroPython,
built as an ordinary program, `UPYTHON.ELF`, and loaded like any other from
`/BIN`.

## An interpreter as a program

MicroPython has an "embed" port for exactly this: it turns the interpreter into
a plain folder of C files that another build compiles. The upstream tree is a
git submodule in `vendor/micropython`. `apps/upython/Makefile.embed` generates
`micropython_embed/` from it, and the apps Makefile cross-compiles that like
any other program. The port itself is three small files:

- `mpconfigport.h` picks the features.
- `mphalport.c` writes to the tty and turns MK-52 keys into characters.
- `main.c` is the program.

The first build found the usual seams between two build systems:

- The generator preprocesses the port headers on the Mac, which has no
  firmware headers, so the HAL header now declares the two calls it uses
  itself.
- macOS ships make 3.81, which takes the *first* pattern rule that matches,
  not the most specific. MicroPython's sources were compiled as an app until
  their rule moved above the generic one.
- The import checker asked for `memcmp`, `strncmp`, `strncpy` and
  `nearbyint`, now exported. The garbage collector was off, so `gc_init`
  was missing too.

## ESP_ERR_NO_MEM

The first launch failed before the program started. To make room for
MicroPython, the program stack had been raised from 12 KB to 48 KB. FreeRTOS
takes a stack from internal SRAM in one piece, and with Wi-Fi running there
was no free 48 KB block. Every program, not just Python, failed to start.

The big stack came from a 32 KB REPL buffer kept on it. That buffer moved to
static memory, which the loader places in PSRAM. The stack went to 16 KB,
the size MicroPython's own ESP32 port runs in. MicroPython's stack check is
on, so deep recursion raises `RuntimeError` instead of overrunning the stack.

## The exception that crashed the board

The demo script then rebooted the board:

```
Guru Meditation Error: Core 1 panic'ed (LoadProhibited)
EXCVADDR: 0x00000138
```

The ELF is stripped, so we relinked a copy with symbols, worked out the load
address from the entry point, and decoded the backtrace:

```
app_main → mp_embed_exec_str → mp_obj_print_exception
         → mp_obj_is_exception_instance → mp_obj_get_type
```

The crash came while *printing* an exception: the exception object itself was
garbage. MicroPython raises exceptions with a non-local return, `nlr`, and on
Xtensa it picks a hand-written assembly version. That version is for the
ESP8266's call0 ABI. The S3 uses register windows, so every `raise` came back
with a broken object. MicroPython's own ESP32 port sets `MICROPY_NLR_SETJMP`,
and so does ours now. The exception it was trying to print was a plain
`SyntaxError`: the demo used f-strings, which are off at the BASIC feature
level.

## Time and a benchmark

Turning `time` on in the config built nothing, because the embed package
copies only `py/`. `Makefile.embed` now has an `EMBED_EXTMOD` list: each
module there joins MicroPython's string scan and is copied into the package.
`ticks_us()` comes from `esp_timer`. The demo now times 1000 `math.sin()`
calls and a Simpson's-rule integral of sin from 0 to π, which must come out
as 2.0000000000.

## Scripts as files

The first version had its own menu of `/PY`. Now the navigator does that
job. `.py` files show in green, and В↑ on one runs `UPYTHON.ELF <file>`: the
firmware's `exec_launch_with()` passes the path as `argv[1]`. With no
argument the program starts the REPL.

- In the REPL, a line that opens a block continues on `...` lines.
- An expression's value is printed, as in any Python REPL.
- Cx on an empty line exits.
- A script exits with code 1 if it ends with an exception, after printing
  the traceback with its file name.

Typing uses the MK-52 keys: digits and operators direct, punctuation after F,
letters a-z after K. There is no `<`, `>` or capital letter yet.

**Result:** MicroPython 1.29 as a 194 KB program, a REPL and a script runner
started from the navigator, and two lessons for the next big port: check
which assembly a library picks for this CPU, and keep big buffers off the
stack.

## The machine module

Python on a board is mostly for its pins, so the next step was `machine`.
It looks like a config switch, but MicroPython splits `machine` in two:

- `extmod/modmachine.c` and `extmod/machine_*.c` are the Python side: the
  classes, argument parsing, the parts every port shares.
- Each port supplies the hardware, through `MICROPY_PY_MACHINE_*_INCLUDEFILE`.
  On the ESP32 that is `ports/esp32/machine_*.c`, about 4,500 lines of
  ESP-IDF driver code.

The embed package has neither half. The aim was to take both from
MicroPython, not to write our own: `PWM`, `ADC` and `ADCBlock` are the esp32
port's files as they are, copied into the package by `Makefile.embed`. So
is the pin table, which the port's own `make-pins.py` generates. Only `Pin`
is our copy, `upython/machine_pin.c`. It is the port's file without `irq()`
and wake from sleep, which need MicroPython's scheduler; those come later.
`SoftI2C`, `SoftSPI`, `Signal`, `time_pulse_us` and `mem32` come from extmod,
with the pin HAL copied from the port's `mphalport.h`.

Pins follow MicroPython's own rule: `machine_pin.h` leaves out what the chip
needs, here flash (26-32), octal PSRAM (33-37) and USB (19, 20). The board's
display, SD and I2C pins stay usable, as on any ESP32 board.

### The string scan on the wrong compiler

MicroPython finds its interned strings by preprocessing every source. That
ran on the Mac, and the machine code includes ESP-IDF headers the Mac
can't read. The scan now runs through the Xtensa compiler with the
firmware's flags. Setting `CC` did nothing at first: MicroPython's
`mkenv.mk` builds it from `CROSS_COMPILE`.

The scan then failed on headers the firmware had never needed. LEDC (the
PWM peripheral) wasn't in the firmware at all, so `exec` now requires the
ESP-IDF GPIO, LEDC and ADC drivers.

### ESP-IDF 6 against code for 5

The esp32 port targets ESP-IDF 5. This firmware is on 6, and three things
had moved:

- `soc/ledc_periph.h` is now `hal/ledc_periph.h`, with the same table in it.
  A one-line header at the old path, `upython/idf6/soc/ledc_periph.h`,
  includes the new one.
- `ADC_ATTEN_DB_11` is gone. It was an alias of `ADC_ATTEN_DB_12`, and a
  define in `mpconfigport.h` brings it back.
- ESP-IDF headers use the GNU `asm` keyword, so the package moved from
  `-std=c99` to `-std=gnu99`, as the esp32 port itself builds.

No MicroPython file was edited. The linker then listed exactly what the
firmware had to export:

```
build/UPYTHON.ELF: the firmware doesn't export: adc_cali_create_scheme_curve_fitting
adc_cali_raw_to_voltage adc_oneshot_config_channel ... ledc_periph_signal ledc_set_duty
... madcblock_obj rtc_gpio_deinit rtc_gpio_is_valid_gpio
```

That came to 38 ESP-IDF calls, one of them a data table. `madcblock_obj` was
a reminder that the ADC code needs `ADCBlock`, which owns the two ADC units,
so that came in as well.

### Giving the hardware back

A program that ends normally can free what it took. A program killed with
F + Cx can't. Its `main()` never returns, and its task may simply be
deleted. Then a PWM output keeps running after the program is gone. Worse,
the ADC unit stays claimed by a handle in unloaded code, so the next
`ADC()` fails.

The fix copies how `exec` already handles file descriptors. Programs get
`adc_oneshot_new_unit`, `adc_cali_create_scheme_curve_fitting` and
`ledc_channel_config` through wrappers in `components/exec/exec_hw.c`. The
wrappers note each unit, calibration and channel. `program_cleanup()` then
frees or stops whatever is left, however the program ended. Pins stay as
the program left them, as in MicroPython.

**Result:** `import machine` works, with `Pin`, `PWM`, `ADC`, `ADCBlock`,
`SoftI2C`, `SoftSPI`, `Signal`, `time_pulse_us` and `mem8/16/32`, running
MicroPython's own ESP32 code. `machine_test.py` checks all of it on free
pins with nothing wired, and passes on the board. That covers read-back,
pulls, refused flash and PSRAM pins, PWM frequency and duty, an ADC read,
an empty I2C scan and a pulse timeout. The firmware grew by 18 KB and
`upython.elf` is 237 KB. Still to come: hardware I2C and SPI, then `Timer`,
`UART` and `Pin.irq()`.


## pickle

`pickle` is pure Python, `lib/pickle.py` (about 900 lines), embedded in
`UPYTHON.ELF` like the rest of `lib/`. A C module would be faster, but it
would mean far more code to keep in step with MicroPython. What it handles:

- It writes CPython's own format: protocols 2-5, with 4 the default as in
  CPython 3.8+.
- It reads protocols 1-5, so a pickle made on a PC loads on the board, and
  the other way round.
- Shared and self-referencing objects keep their identity.
- Classes go through `__reduce_ex__`, `__getstate__`/`__setstate__` and
  `__getnewargs__`.
- One file can hold several pickles in a row.

MicroPython differs from CPython in a few places that `pickle` relies on:

- `int.from_bytes` has no `signed=`, so long ints do their two's complement
  by hand.
- Classes have no `__module__` and no `__new__`. The module is found by
  searching `__main__` and `sys.modules`, and objects are made with
  `object.__new__(cls)`.
- Floats are single precision, so a PC's float comes back rounded.

Loading builds only classes and a whitelist of builtins, never a function.
A file of untrusted pickles can't call `os.remove`.

`pickle_test.py` makes 142 checks: round trips for every protocol, shared
objects, your own classes, a file of three pickles, and blobs written by
CPython 3. It passes under CPython, under MicroPython on the Mac and on the
board.

## Pool on 8 pipes

The first `Pool(5)` failed with `OSError: 23` (ENFILE). Two bugs added up:

- A Pool never closed its queues: two queues, four pipes, out of the
  board's eight. Now `join()` after `close()` or `terminate()` (which `with`
  does) closes them, queues and locks have a real `close()`, and a half-made
  Pool or Queue closes what it already opened.
- Every worker got all eight descriptors of both queues. Five workers plus
  the parent's eight made exactly the board-wide limit of 48 pipe ends.
  Raising the limit wouldn't help, since every end also takes one of the 64
  VFS slots that files and sockets share. A worker now gets only the ends
  it uses: the task queue's read end and its lock, and the result queue's
  write end. That's four instead of eight.

Four `Pool(5)` rounds in a row now print `[1, 4, 9]` and give all their
memory back. A function typed into the REPL still can't go to a worker,
since a child process can only import it from a file, as with CPython's
spawn start method.

## Devices and the log

`gps.py` ([story 25](25-db9-gps.md)) has to watch a serial port and the keys at
the same time. `macjr.getkey()` blocks, so the way is `select()` on
`/dev/kbrd`, as the C programs do. Two things stood in it. `open()` first
asked `stat()` whether the file exists, and the devices have no `stat()`, so
none of them could be opened. And file objects had no `fileno()` for
`select()` to ask. Both are fixed, and `open('/dev/kbrd', 'rb')` works.

Scripts can write to the system log now. `macjr.log(level, tag, text)` is the
thin binding, which also turns UTF-8 into the screen's CP866. On top of it is
a small built-in `logging`, used as CPython's:

```python
import logging
log = logging.getLogger("gps")   # the record's tag
log.info("fix after %d s", 40)
```

It has loggers and levels, but no handlers or formatters: the firmware dates
the records and saves them, in `LOG/upython.LOG`. It has been tested on the
Mac with a stand-in for `macjr`, not yet on the board.
