# GPS monitor for a u-blox NEO-6M (the GY-GPS6MV2 module) on the DB9
# connector: position, speed, time and the satellites, from the NMEA lines the
# module sends every second at 9600 8N1.
#
#   module VCC -> 3.3 V, GND -> GND, TX -> RX (GPIO18), RX -> TX (GPIO17)
#   (the module's RX may stay open: nothing is sent to it)
#
# While there is a fix the position goes to the system log (LOGVIEWER,
# LOG/upython.LOG on the card), tag "gps": at once, then every LOG_MS.
#
# Keys: Enter (the board's B^) switches between the values and the raw lines,
# Esc (Cx) exits. A cold start needs open sky and up to a few minutes.
#
# Floats here have 32 bits, about 7 digits: coordinates stay integers, in
# millionths of a degree.
import select
import time

SILENT_MS = 3000  # no bytes for this long: say so
LOG_MS = 10000    # a position in the log this often (it keeps 512 records of all programs)


def checked(line):
    """The fields of an NMEA line, or None if it is damaged."""
    if not line.startswith("$"):
        return None
    star = line.find("*")
    if star < 0:
        return None
    body, given = line[1:star], line[star + 1:]
    total = 0
    for c in body:
        total ^= ord(c)
    try:
        if int(given, 16) != total:
            return None
    except ValueError:
        return None
    return body.split(",")


def udeg(text, side):
    """"5027.12345", "N" (degrees and minutes) in millionths of a degree."""
    dot = text.find(".")
    if dot < 3:
        return None
    minutes = int(text[dot - 2:dot] + (text[dot + 1:] + "00000")[:5])  # 1e-5 min
    v = int(text[:dot - 2] or "0") * 1000000 + (minutes + 3) // 6
    return -v if side in ("S", "W") else v


def degrees(v, plus, minus):
    if v is None:
        return "-"
    a = abs(v)
    return "%d.%06d %s" % (a // 1000000, a % 1000000, minus if v < 0 else plus)


class Gps:
    """What the module has said so far; feed() it the received bytes."""

    def __init__(self):
        self.buf = b""
        self.lines = []     # the last ones, as received
        self.good = 0       # valid lines
        self.bad = 0        # damaged ones
        self.fix = 1        # 1 none, 2 2D, 3 3D
        self.valid = False
        self.lat = self.lon = None
        self.alt = self.hdop = self.speed = self.course = ""
        self.used = 0
        self.time = self.date = ""
        self.sats = []      # (number, signal in dB or None), strongest first
        self.coming = {}    # those of an unfinished GSV group, by talker

    def feed(self, data):
        self.buf += data
        while True:
            i = self.buf.find(b"\n")
            if i < 0:
                break
            raw, self.buf = self.buf[:i], self.buf[i + 1:]
            self.line("".join([chr(c) if 32 <= c < 127 else "." for c in raw.strip()]))
        if len(self.buf) > 200:  # no NMEA line is that long: noise
            self.buf = b""
            self.bad += 1

    def line(self, text):
        if not text:
            return
        self.lines = self.lines[-99:] + [text]
        f = checked(text)
        if not f:
            self.bad += 1
            return
        self.good += 1
        try:
            self.sentence(f[0][:2], f[0][2:], f)
        except (ValueError, IndexError):
            pass  # a sentence shorter or stranger than the manual has it

    def sentence(self, talker, kind, f):
        if kind == "RMC":
            self.clock(f[1])
            if len(f[9]) == 6:
                self.date = "20%s-%s-%s" % (f[9][4:], f[9][2:4], f[9][:2])
            self.valid = f[2] == "A"
            if self.valid:
                self.lat, self.lon = udeg(f[3], f[4]), udeg(f[5], f[6])
            self.speed = "%.1f km/h" % (float(f[7]) * 1.852) if self.valid and f[7] else ""
            self.course = f[8] if self.valid else ""
        elif kind == "GGA":
            self.clock(f[1])
            self.used = int(f[7] or "0")
            self.hdop = "" if f[8] == "99.99" else f[8]  # 99.99: no fix
            self.alt = f[9] + " m" if f[9] and f[6] != "0" else ""
        elif kind == "GSA":
            self.fix = int(f[2] or "1")
        elif kind == "GSV":
            if f[2] == "1":
                self.coming[talker] = []
            got = self.coming.get(talker, [])
            for i in range(4, len(f) - 3, 4):
                if f[i]:
                    got.append((int(f[i]), int(f[i + 3]) if f[i + 3] else None))
            if f[1] == f[2]:  # the last line of the group
                self.sats = sorted(got, key=lambda s: -1 if s[1] is None else s[1], reverse=True)

    def clock(self, t):
        if len(t) >= 6:
            self.time = "%s:%s:%s" % (t[:2], t[2:4], t[4:6])

    def status(self):
        if self.valid:
            return "%s, %d satellites" % ("3D fix" if self.fix == 3 else "2D fix", self.used)
        return "searching, %d in view" % len(self.sats)


class Track:
    """Puts the positions of `g` into the log `log`; call step() often."""

    def __init__(self, g, log):
        self.g = g
        self.log = log
        self.last = None  # ticks of the last position logged, None without a fix

    def step(self, now, silent=False):
        g = self.g
        if silent or not g.valid or not g.used or g.lat is None or g.lon is None:  # used: GGA comes after RMC
            if self.last is not None:
                self.log.warning("fix lost")
                self.last = None
        elif self.last is None or time.ticks_diff(now, self.last) >= LOG_MS:
            self.last = now
            self.log.info("%s, %s, %s, %s, %d sat" % (
                degrees(g.lat, "N", "S"), degrees(g.lon, "E", "W"), g.alt or "-", g.speed or "-", g.used))


def values(g, w, h):
    """The `h` lines of the values' page."""
    out = [
        "Status   " + g.status(),
        "",
        "Lat      " + degrees(g.lat, "N", "S"),
        "Lon      " + degrees(g.lon, "E", "W"),
        "Altitude " + (g.alt or "-"),
        "Speed    " + (g.speed or "-") + ("   course " + g.course if g.course else ""),
        "HDOP     " + (g.hdop or "-"),
        "UTC      " + ((g.date + " " + g.time) if g.time else "-"),
        "",
    ]
    # the satellites, strongest first, in as many columns as fit
    cell = 19
    cols = max(1, (w + 1) // cell)
    n = 0
    while len(out) < h and n < len(g.sats):
        row = ""
        for num, snr in g.sats[n:n + cols]:
            n10 = min(10, (snr or 0) // 5)
            bar = "█" * n10 + " " * (10 - n10)  # %-10s would count bytes
            row += "%3d %s %2s  " % (num, bar, "-" if snr is None else snr)
        out.append(row)
        n += cols
    return out


def main():
    import logging
    import macjr
    from machine import UART

    # everything given: the port keeps what DB9_CONTROL or a script left
    uart = UART(1, 9600, bits=8, parity=None, stop=1, invert=0, timeout=0)
    keys = open("/dev/kbrd", "rb")
    w, h = macjr.cols(), macjr.rows()
    page = h - 3  # between the header with a gap below and the keys' line
    g = Gps()
    track = Track(g, logging.getLogger("gps"))
    raw = False
    heard = time.ticks_ms()
    silent = False
    shown = None

    print("\x1b[2J\x1b[?25l", end="")
    macjr.header("GPS")
    print("\x1b[%d;1H\x1b[90mВ↑ values/raw  Cx exit\x1b[0m" % h, end="")
    while True:
        if select.select([keys], [], [], 0.1)[0]:
            key = keys.read(1)[0]
            if key == macjr.KEY_ESC:
                break
            if key in (macjr.KEY_ENTER, 13, 10):
                raw = not raw
        n = uart.any()
        if n:
            g.feed(uart.read(n) or b"")
            heard = time.ticks_ms()
            silent = False
        elif time.ticks_diff(time.ticks_ms(), heard) > SILENT_MS:
            silent = True
        track.step(time.ticks_ms(), silent)

        if silent:
            out = ["No data from the module.", "Its TX goes to RX (GPIO18), 9600 baud."]
        elif raw:
            out = g.lines[-page:]
        elif g.good == 0:
            out = ["Waiting for data..."]
            if g.bad:
                out = ["Data, but not NMEA at 9600 baud.", "%d damaged lines" % g.bad]
        else:
            out = values(g, w, page)
        out = [l[:w - 1] for l in out[:page]]
        out += [""] * (page - len(out))
        if out != shown:
            text = ""
            for i in range(page):
                if shown is None or out[i] != shown[i]:
                    text += "\x1b[%d;1H%s\x1b[K" % (i + 3, out[i])
            print(text, end="")
            shown = out
    keys.close()
    print("\x1b[2J\x1b[H\x1b[?25h", end="")


if __name__ == "__main__":
    main()
