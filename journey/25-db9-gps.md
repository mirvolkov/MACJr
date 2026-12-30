# 25. The DB9 port and a GPS

The board has a DB9 connector on UART1: TX on GPIO17, RX on GPIO18, at 3.3 V
levels. It is `/dev/uart` for C programs and `machine.UART(1)` in Python.

## Two pins fewer

The port first had RTS and CTS on GPIOs as well, a small component of its own
to manage them, and a control program to switch them by hand. Then the
connector was rewired: RTS and CTS now go straight to 3.3 V and GND. With
nothing left to control, the component went away, and port 1 is simply a UART
that is open from boot.

`DB9_CONTROL` became a small serial logger: a field with what came in, a
field to type a line and send it, the rate from 1200 to 921600, and a key
that steps through the logic inversions (none, both, RX only, TX only). It
remembers the rate and the inversion.

It also showed a strange bug. On its first start after a boot, the program
got no keys at all. Bisecting on the board narrowed it to one thing: reading
the db before opening `/dev/kbrd`. Opening the keyboard first cures it, and
that is what the program does. Why is still open.

Without a device to connect, the chip tested itself: with RX pointed at the
TX pin, lines came back correctly at 9600 and 115200, and inverted too.

## A GPS on the port

The first real device is a GY-GPS6MV2, a u-blox NEO-6M that sends NMEA text
at 9600 baud every second. `gps.py` reads it and shows position, altitude,
speed, time, and the satellites with their signal as bars. В↑ switches to the
raw lines, which answer "is it wired right?" at a glance:

```
═════════════════[GPS]══════════════════

$GPGSV,1,1,02,24,,,22,26,,,19*71
$GPGLL,,,,,,V,N*64
$GPRMC,,V,,,,,,,,,,N*53
$GPGGA,,,,,,0,00,99.99,,,,,,*48
```

Python's floats have 32 bits on this board, about seven digits. A coordinate
like 5027.12345 (50 degrees, 27.12345 minutes) needs nine, so the script never
makes one a float: it cuts the text and counts in millionths of a degree.

Watching the port and the keys at once needed two small repairs in the
interpreter ([story 12](12-micropython.md)).

With a fix, the script writes the position to the system log at once and then
every 10 seconds. Every second would be easy, but the log keeps 512 records
for all programs, and one GPS would push everything else out in under nine
minutes.

**Result:** the script reads the live module on the board, in both views.
Indoors the module saw two satellites at most, 12 to 29 dB, so there was no
fix.

Still open:

- A real fix. Positions have been checked only with sample sentences on the
  Mac, and so has logging them.
- In the last session `upython` started once without showing its prompt, and
  soon after that the board left USB. The cause isn't known.
