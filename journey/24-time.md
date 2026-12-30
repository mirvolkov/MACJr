# 24. What time is it?

For a year the board had no idea. Every boot started in 1970, files on the
card were dated 1980, the earliest date FAT can hold, and the log had only
record numbers. Now a DS1302, a clock chip with its own battery, sits on
three GPIOs, and the rest of the system could start using dates.

## The chip and the network

The driver (`components/hal/rtc`) bit-bangs the chip on GPIO48, 38 and 39.
The chip keeps UTC; the time zone is a setting in the db. At boot the
system clock is set from it, with no network needed.

It drifts, so `NTPDATE` corrects it. Joining a Wi-Fi network doesn't touch
the clock: it changes only when a program asks. After a successful sync the
firmware writes the DS1302 too, waiting for the next full second first.

`NTPDATE` used to know one server, `pool.ntp.org`. Now it goes down a list
of five until one answers, or down the servers on its command line. The
first run on the board needed it:

```
macjr:/sdcard$ ntpdate
asking pool.ntp.org...
  no answer
asking time.cloudflare.com...
clock set: 2026-12-30 11:13:23
moved by 1798621526 s
```

Each server gets 8 seconds, because the SNTP client itself waits a random
time of up to 5 before it asks.

## Dates on files

FatFs takes a file's date from the system clock, so programs needed no
change. The order at boot did: the clock was set after the card, the db and
the log were up, and what they wrote by then was still dated 1980. The clock
now comes first, with the default time zone until the db can be asked for
the real one.

Screenshots were `SHOT0001.PNG` and on. Now they are named by local time,
`SHOT-20261230-112659.PNG`, and numbered only while the clock isn't set.

## Dates in the log

A log record now has the time it was written, in memory and in the files.
The same line in the old form and the new:

```
4925 I db9 rate 38400
4925 2026-12-30 11:27:26 I db9 rate 38400
```

The files are read back at boot, so the reader takes both forms. They hold
local time, so the time zone has to be set before the log starts. A record
written while the clock isn't set has no time rather than a wrong one.
`LOGVIEWER` shows hours and minutes on the 40-column panel, the whole date
on a wide terminal, and always the whole date in a record's window.

**Result:** `NTPDATE` with its fallback, file dates and screenshot names work
on the board. The dated log is flashed, but so far only its file format has
been tested, on the Mac.

Still open:

- The first `NTPDATE` moved the clock by 57 years, so the DS1302 had given no
  time at that boot. After a sync the time survived a restart, but the ESP32
  can keep its own clock through one. Only a real power-off will show whether
  the chip keeps time.
- No dated record has been seen on the board yet, nor `LOGVIEWER`'s new
  column.
