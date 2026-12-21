# 23. Putting the internal SRAM on a diet

The ESP32-S3 has two kinds of RAM. About 340 KB of internal SRAM is fast,
reachable by DMA and safe to use while the flash is being written. The 8 MB of
PSRAM is plentiful but slower, and it disappears from the CPU whenever the
flash cache is switched off. With only the monitor running, the monitor
already showed **150 KB of SRAM used**. That is memory a program can't have:
each process also needs a 16 KB internal stack, and MicroPython or TinyCC want
more on top.

## Two different 150 KB

The first finding was what that number actually means. The monitor prints
`heap total - heap free` for `MALLOC_CAP_INTERNAL` (monitor.c), which counts
only allocations made at run time. Underneath it, `idf.py size` showed another
~188 KB taken statically before the heap even exists:

| Static | Size | What |
|---|---|---|
| code in DIRAM | 90 KB | the `*_IN_IRAM` options: ISRs, Wi-Fi fast paths, FreeRTOS, heap, flash driver |
| `.bss` | 57 KB | navigator entries, tinyusb, net80211, exec, monitor, lwip |
| `.data` | 25 KB | flash driver, FreeRTOS, phy |
| IRAM | 16 KB | vectors and more ISR code |

Reading the init code gave an estimate of where the 150 KB of heap went. The
board wasn't connected, so these were estimates:

| At run time | Size |
|---|---|
| display DMA row buffers, 2 x 320 x 40 x 2 | 51 KB |
| 15 task stacks and their TCBs | ~56 KB |
| FATFS windows and wear-levelling for the SD card and `/bin` | ~13 KB |
| I2S DMA, USB-serial rings, ttys, queues, libc | ~21 KB |

## Step 1: a row buffer one text row tall

The display used to collect up to 40 pixel rows in a DMA buffer before
sending them, with two such buffers so that drawing overlaps sending. Since
the display started sending only the rows that changed, a 40-row window no
longer pays off: the tty redraws one 8x16 text row at a time. `ensure_row()`
starts a new window at the top of each draw, so a glyph row always fits in
16 lines wherever it sits, and taller draws (life, the image viewer) were
already cut into bands. The size is now a single `LCD_BUF_LINES 16` in
lcd.h, used for both the buffers and the SPI bus's `max_transfer_sz`.
Before, two separate `40`s had to agree by hand.

**-31 KB** (51.2 KB down to 20.5 KB). A full-screen redraw now takes 15
transfers instead of 6, which we didn't notice on the screen.

## Step 2: stacks in PSRAM, but only the safe ones

`SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY` was already on, so
`xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)` can put a stack in PSRAM. The
catch is the flash. While the flash is written, or read through the driver,
the cache is off and PSRAM is gone, so a task doing that must have an
internal stack (IDF asserts it). Every task was checked for what it touches:

| Task | Verdict | Why |
|---|---|---|
| kbrd, speaker_hal, ir_rx, logflush | **PSRAM** | keys and beeps; I2S copies into its own DMA buffers; the IR ISR writes only static buffers; logs go to the SD card only |
| serterm | internal | starting the shell loads `/bin/sh.elf`, which reads the flash in the task that spawns it |
| monitor | internal | the firmware list reads the app partitions; switching firmware writes otadata |
| kernel | internal | a force-kill closes the program's files, and one may be on `/bin` |
| kbd_scan | internal | the I2C ISR (in IRAM) writes the matrix data into a buffer on its stack, possibly while the other core is writing the flash |
| wifi_join | internal | connecting saves Wi-Fi settings to NVS |

A task created `WithCaps` has to be freed with `vTaskDeleteWithCaps()`. It may
delete itself too: IDF starts a short helper task to do it. That mattered for
the speaker task and for kbrd's error path.

**-14 KB** of stacks, plus about 1.4 KB of TCBs.

## Step 3: `.bss` to PSRAM

Turning on `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` lets
`EXT_RAM_BSS_ATTR` place zero-initialised arrays in PSRAM. We marked the large
arrays that only task code touches: the navigator's 512 entries and its
copy/delete paths, the monitor's lines, exec's process table, the log file
names and FlashDB's KVDB. The IR, mic and speaker buffers stayed, because an
ISR or DMA reaches them.

The same option also makes IDF move lwip's and the Wi-Fi libraries' `.bss` on
its own, which roughly doubled the gain:

| Moved | Bytes |
|---|---|
| boot (navigator) | 10253 |
| net80211, wpa_supplicant, pp | 10251 |
| lwip | 4150 |
| monitor | 4096 |
| exec | 3712 |
| logdev | 1280 |
| db | 972 |

**-34.8 KB** static (DIRAM 172.4 down to 137.6 KB). This one doesn't show in
the monitor's "used" figure, which counts heap only. It shows as a larger
SRAM **total**, which caught us out at first.

Two items that looked like RAM were already in flash: `nm` lists the 4 KB
font and the 2.5 KB export table as `D`, but `objdump -t` puts both in
`.flash.rodata`.

## Where it stands

About **80 KB** of internal SRAM is back: ~45 KB less heap used at idle and
~35 KB more heap in total. Still open, in order of payoff:

- lower `SPIRAM_MALLOC_ALWAYSINTERNAL` (16 KB now), so that small mallocs
  such as FATFS windows and tty cells stop landing in SRAM
- code out of DIRAM: the Wi-Fi IRAM options, FreeRTOS and heap functions in
  flash, or `SPIRAM_XIP_FROM_PSRAM`, which would also lift the "no flash from
  a PSRAM stack" rule
- monitor and serterm stacks, by doing their flash work in a helper task
- measuring instead of estimating: free SRAM after each init step, and stack
  high-water marks in the monitor

## What a process costs

`multiprocessing.Pool(5)` gave the first real measurement. Python can now
read free memory itself: `macjr.mem()` returns `(internal, PSRAM)` free
bytes, through a new firmware export, `heap_caps_get_free_size`.

| | internal free | PSRAM free |
|---|---|---|
| before the Pool | 168 KB | 6.56 MB |
| 5 workers running | 83 KB | 2.45 MB |
| after `join()` | 168 KB | 6.56 MB |

Each upython process takes about **17 KB of SRAM**: its 16 KB task stack and
a few small mallocs. It also takes about **820 KB of PSRAM**: a 384 KB
Python heap and its own loaded copy of the 490 KB `UPYTHON.ELF`. PSRAM has
room to spare. SRAM decides how many interpreters can run at once, and the
kernel kills the foreground program below 48 KB. Two more items for the
list above:

- worker stacks in PSRAM (-16 KB each), for children that never write
  `/bin`
- a `Pool()` default that fits the free SRAM
