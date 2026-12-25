This is research project for esp32-s3 board
Final goal is to make educational unix-like OS with terminal output mode, set of libs and crosscompiles
Work goes step by step, initial step is full hardware support
Each iteration should be documented (by user request): add the step to journey/roadmap.txt (single compact roadmap file) and, when asked, a brief narrative story as journey/NN-<topic>.md

With 320x240 screen size and 8x16 glyph size the board's text mode is 40x15 symbols: design screens to look right at that size, but never hardcode it. Only main.c (where ttys are created) knows the size; apps and firmware screens read it from their tty (macjr_tty_cols()/macjr_tty_rows()) and lay out by placement only (rows anchored to the top/bottom edge, paddings, lists and widths taking what is left), since other ttys (e.g. an ssh session) may differ

Apps are console apps: they draw only through the tty (text, ANSI escapes, CP866 glyphs incl. box drawing), never on the display HAL directly. Graphics on the HAL only in specially agreed cases (so far: the image viewer, apps/imageviewer, launched from the navigator on an image file).

Target is ESP32-S3 only (ESP-IDF). Board backends live under components/hal/ (display, sdcard, speaker, mic, matrix, keyboard), each a separate IDF component listed in EXTRA_COMPONENT_DIRS of the root CMakeLists.txt. Entry point is main/main.c.

Apps are programs, not firmware: apps/<name>/*.c is built by apps/Makefile (`make`, after `idf.py build`) into <NAME>.ELF, which the firmware loads from /bin with espressif/elf_loader (components/exec) and lists in the boot menu. /bin is the board's flash partition for programs ("apps" in partitions.csv), written over the USB cable (`make flash-apps PORT=<port>`; the firmware goes over the same cable with `idf.py flash`); the SD card holds files and data (`make install CARD=/Volumes/X` copies the cc headers). A program's entry is main(argc, argv, tty) (sdk/include/macjr.h); firmware functions it calls must be listed in components/exec/exports.c (the Makefile checks). The firmware keeps only the HALs, tty, boot menu, loader and the F + key chords (components/monitor: screenshots, notices, firmware selector). The system monitor is a program too (apps/monitor); F+K runs it on a pty over the panel.
