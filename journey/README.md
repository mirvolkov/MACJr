# The MACJr journey

MACJr is an educational Unix-like OS for the ESP32-S3, built step by step,
and it is going to live inside the case of a Soviet *Elektronika MK-52*
programmable calculator. These short stories, one per topic, are the log
of how the board support came together: what we tried, what broke, and how
we fixed it.

| # | Story | In one line |
|---|-------|-------------|
| 1 | [The keyboard](01-keyboard.md) | An MCP23018 scanner, two dead rows, `/dev/kbrd`, key names and chords |
| 2 | [A tiny radio](02-radio.md) | Si5351 from the datasheet, and I/Q streamed to a PC as a USB microphone |
| 3 | [The display and the tty](03-display-and-tty.md) | Boot menu, double buffering, the monitor, list window, glyphs and box corners |
| 4 | [Faster boot and the PSRAM hang](04-boot-and-psram.md) | Config tuning, then a heisenbug found with JTAG: the LCD reset on a PSRAM pin |
| 5 | [An MK-52 inside the MK-52](05-mk52-calculator.md) | The calculator itself, tested on the Mac first |
| 6 | [USB: one stack, two personalities](06-usb.md) | Microphone or card reader, and USB put back when the program ends |
| 7 | [Pictures: PNG in and out](07-pictures.md) | A streaming decoder on the ROM's inflater, a shadow framebuffer, screenshots |
| 8 | [The config database](08-config-db.md) | SQLite, a text file, then FlashDB, with watches and a safe unmount |
| 9 | [Programs from the SD card](09-programs.md) | ELF apps in PSRAM on the second core, and how to kill them cleanly |
| 10 | [An IR port](10-ir-remote.md) | A receiver ported from MicroPython, an RMT transmitter, and programs that learn and send codes |
| 11 | [On the air](11-wifi.md) | The Wi-Fi station and a program to join a network |
| 12 | [A Python on the calculator](12-micropython.md) | MicroPython as a program, a REPL and scripts from the navigator, and `machine` from MicroPython's own ESP32 code |
| 13 | [A radio hiding in the Wi-Fi chip](13-sdr.md) | The Wi-Fi receiver as a small software-defined radio, with a full-screen spectrogram |
| 14 | [Five games, and the accelerator that wasn't](14-games.md) | Life as bit-parallel logic, Tetris and Snake in 40x15, a screensaver, and a Python strategy game from the Mac |
| 15 | [A WAV player](15-audio.md) | Sound files streamed to the speaker, from the navigator |
| 16 | [A C compiler on the board](16-c-compiler.md) | TinyCC with a new Xtensa backend, its own ELF writer, a simulator to test it, a text viewer built on the board, and `...` functions |
| 17 | [Copy, paste, delete](17-file-operations.md) | A file menu on F + В↑, an ordered chord, recursive copy and delete with progress and Cx to stop |
| 18 | [/dev: the terminal as a file](18-dev.md) | `/dev/tty`, `printf()` on the screen, descriptors 0 to 2, a full VFS table, and a listable `/dev` |
| 19 | [Updates without the card](19-updates.md) | Two firmware slots with rollback, programs on a flash partition as `/bin`, and updates over Wi-Fi or one cable command |
| 20 | [Processes](20-processes.md) | The firmware as kernel, up to 4 processes on CPU1 with tree-shaped PIDs, spawn/wait/kill with cascading kills, and the monitor as `top` |
| 21 | [Life beyond Conway](21-automata.md) | A cellular automaton whose rule is a parameter |
| 22 | [Pentest](22-pentest.md) | Passive Wi-Fi captures: a channel scan and files under `PENTEST/` |
| 23 | [Putting the internal SRAM on a diet](23-memory.md) | 16-line display buffers, task stacks and `.bss` in PSRAM where the flash allows it: ~80 KB back |
| 24 | [What time is it?](24-time.md) | A DS1302 with a battery, NTP with fallback servers, and dates on files, screenshots and log records |
| 25 | [The DB9 port and a GPS](25-db9-gps.md) | A serial logger, a u-blox module read from Python, and coordinates without floats |

For the compact list of every step so far, open issues and what comes
next, see [roadmap.txt](roadmap.txt).

The hardware: ESP32-S3-WROOM-1 N16R8 (16 MB flash, 8 MB PSRAM), a 320x240
ST7789 display (a 40x15 text screen with an 8x16 font), an SD card, an
MCP23018 I/O expander wired to the MK-52 keyboard, an Si5351 clock
generator driving a Tayloe detector, and an IR port (receiver on GPIO5,
LED on GPIO4) that replaced the two analog inputs.
