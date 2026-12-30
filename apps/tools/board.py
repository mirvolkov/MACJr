#!/usr/bin/env python3
"""Drive the board's USB shell from the Mac: run commands, fetch files.

    board.py [--port P] sh "LINE" ["LINE"...]   run shell lines, print the screen
    board.py [--port P] get REMOTE LOCAL         copy a file off the board (remote get)
    board.py [--port P] shot LOCAL               screenshot -> LOCAL (a PNG)
    board.py [--port P] exit                     end the shell (it holds RAM)

The port is opened plainly (os.open, raw), never with pyserial, which
resets the board. The shell (main/serterm.c) asks the terminal's size with a
cursor report; this answers ROWS x COLS and keeps a copy of the screen from
what the stream tty sends (cursor moves, colors, the CP866 page as UTF-8).
Commands for EXPLORER (the graphic shell) go through REMOTE.ELF: board.py sh "remote click 40 30"
(at most 15 arguments a line: sh drops the rest).
"""
import argparse
import base64
import glob
import os
import re
import select
import sys
import termios
import time
import tty
import zlib

ROWS, COLS = 60, 160


class Screen:
    """Just what the board's stream tty sends."""

    def __init__(self, rows, cols):
        self.rows, self.cols = rows, cols
        self.clear()
        self.r = self.c = 0
        self.saved = (0, 0)
        self.pending = b""
        self.replies = b""

    def clear(self):
        self.grid = [[" "] * self.cols for _ in range(self.rows)]

    def put(self, ch):
        if self.c >= self.cols:
            self.c = 0
            self.r += 1
        if self.r >= self.rows:
            self.grid.pop(0)
            self.grid.append([" "] * self.cols)
            self.r = self.rows - 1
        self.grid[self.r][self.c] = ch
        self.c += 1

    def feed(self, data):
        data = self.pending + data
        self.pending = b""
        i = 0
        while i < len(data):
            b = data[i]
            if b == 0x1B:
                if i + 1 >= len(data):
                    self.pending = data[i:]
                    return
                n = data[i + 1]
                if n in (0x37, 0x38):  # ESC 7 / ESC 8
                    if n == 0x37:
                        self.saved = (self.r, self.c)
                    else:
                        self.r, self.c = self.saved
                    i += 2
                    continue
                if n != 0x5B:
                    i += 2
                    continue
                m = re.match(rb"\x1b\[([?0-9;]*)([@-~])", data[i:])
                if not m:
                    if len(data) - i < 32:
                        self.pending = data[i:]
                        return
                    i += 2
                    continue
                params, final = m.group(1).decode(), chr(m.group(2)[0])
                nums = [int(p) if p.isdigit() else 0 for p in params.lstrip("?").split(";")] if params else []
                if final == "H":
                    r = nums[0] if nums and nums[0] else 1
                    c = nums[1] if len(nums) > 1 and nums[1] else 1
                    self.r, self.c = min(r, self.rows) - 1, min(c, self.cols) - 1
                elif final == "J":
                    self.clear()
                elif final == "n" and nums == [6]:
                    self.replies += b"\x1b[%d;%dR" % (min(self.r + 1, self.rows), min(self.c + 1, self.cols))
                i += m.end()
                continue
            if b == 0x0D:
                self.c = 0
            elif b == 0x0A:
                self.r += 1
                if self.r >= self.rows:
                    self.grid.pop(0)
                    self.grid.append([" "] * self.cols)
                    self.r = self.rows - 1
            elif b == 0x08:
                self.c = max(0, self.c - 1)
            elif b < 0x20:
                pass
            elif b < 0x80:
                self.put(chr(b))
            else:  # UTF-8
                n = 2 if b >> 5 == 6 else 3 if b >> 4 == 14 else 4
                if i + n > len(data):
                    self.pending = data[i:]
                    return
                self.put(data[i : i + n].decode("utf-8", "replace"))
                i += n
                continue
            i += 1

    def lines(self):
        return ["".join(row).rstrip() for row in self.grid]

    def text(self):
        ls = self.lines()
        while ls and not ls[-1]:
            ls.pop()
        return "\n".join(ls)


class Board:
    def __init__(self, port):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(self.fd)
        attrs = termios.tcgetattr(self.fd)
        attrs[2] |= termios.CLOCAL
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        # the size query moves the cursor to 999;999: answer with our size
        self.screen = Screen(ROWS, COLS)

    def send(self, data):
        if isinstance(data, str):
            data = data.encode()
        while data:
            try:
                n = os.write(self.fd, data)
                data = data[n:]
            except BlockingIOError:
                time.sleep(0.005)

    def pump(self, timeout):
        """Read what comes within `timeout` s; True if anything did."""
        got = False
        end = time.time() + timeout
        while True:
            left = end - time.time()
            if left <= 0:
                return got
            r, _, _ = select.select([self.fd], [], [], left)
            if not r:
                return got
            try:
                data = os.read(self.fd, 65536)
            except BlockingIOError:
                continue
            if not data:
                return got
            got = True
            self.screen.feed(data)
            if self.screen.replies:
                self.send(self.screen.replies)
                self.screen.replies = b""

    def quiet(self, gap=0.3, limit=10.0):
        """Read until nothing came for `gap` s (or `limit` s passed)."""
        end = time.time() + limit
        while time.time() < end and self.pump(gap):
            pass

    def wait_for(self, pattern, limit=10.0):
        end = time.time() + limit
        while time.time() < end:
            if re.search(pattern, self.screen.text()):
                return True
            self.pump(0.1)
        return False

    def prompt(self):
        """A shell at its prompt, started if there is none."""
        self.send("\x15")  # any key starts a session; ^U is nothing to sh
        self.quiet(0.4, 3)
        self.send("\r")
        if not self.wait_for(r"macjr:\S*\$ *$", 5):
            self.send("\x03\r")
            self.wait_for(r"macjr:\S*\$ *$", 5)

    def run(self, line, limit=20.0):
        self.send("clear\r")
        self.quiet(0.2, 2)
        self.send(line + "\r")
        time.sleep(0.1)
        end = time.time() + limit
        while time.time() < end:
            self.pump(0.3)
            ls = [l for l in self.screen.lines() if l]
            if ls and re.search(r"macjr:\S*\$ *$", ls[-1]) and len(ls) > 1:
                break
        return self.screen.text()

    def get(self, remote, local, limit=120.0):
        self.send("clear\r")
        self.quiet(0.2, 2)
        self.send('remote get "%s"\r' % remote)
        pages = {}
        total = None
        end = time.time() + limit
        while time.time() < end:
            self.pump(0.15)
            ls = self.screen.lines()
            status = next((l for l in ls if l.startswith("#PAGE ")), None)
            if not status:
                if any("remote: " in l for l in ls):
                    raise SystemExit("\n".join(l for l in ls if l))
                continue
            self.quiet(0.15, 2)
            ls = self.screen.lines()
            status = next((l for l in ls if l.startswith("#PAGE ")), None)
            f = status.split()
            if len(f) < 5:
                continue
            page, n, size, crc = int(f[1]), int(f[2]), int(f[3]), int(f[4], 16)
            total = (n, size, crc)
            if page not in pages:
                body = "".join(l for l in ls[: ROWS - 1] if not l.startswith("#PAGE"))
                pages[page] = body
                sys.stderr.write("\rpage %d/%d" % (page, n))
                sys.stderr.flush()
            if len(pages) == n:
                self.send("n")
                break
            self.send("n")
            # wait until the page changes
            t0 = time.time()
            while time.time() - t0 < 10:
                self.pump(0.1)
                st = next((l for l in self.screen.lines() if l.startswith("#PAGE ")), "")
                if st and int(st.split()[1]) != page:
                    break
        sys.stderr.write("\n")
        if not total:
            raise SystemExit("no data")
        n, size, crc = total
        b64 = "".join(pages[i] for i in range(1, n + 1))
        data = base64.b64decode(b64)
        if len(data) != size or zlib.crc32(data) & 0xFFFFFFFF != crc:
            raise SystemExit("bad copy: %d bytes, crc %08x, wanted %d %08x" % (len(data), zlib.crc32(data), size, crc))
        with open(local, "wb") as f:
            f.write(data)
        self.quiet(0.3, 3)
        return len(data)


def shots(b):
    """The screenshots on the card: SHOT-YYYYMMDD-HHMMSS[-n].PNG, or SHOTnnnn.PNG
    from when the clock wasn't set."""
    return set(re.findall(r"SHOT[-\d]+\.PNG", b.run("ls /sdcard/SHOTS"), re.I))


def main():
    ap = argparse.ArgumentParser()
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    ap.add_argument("--port", default=ports[0] if ports else None)
    ap.add_argument("cmd")
    ap.add_argument("args", nargs="*")
    a = ap.parse_args()
    if not a.port:
        raise SystemExit("no board port")
    b = Board(a.port)
    b.prompt()
    if a.cmd == "sh":
        for line in a.args:
            print(b.run(line))
    elif a.cmd == "get":
        n = b.get(a.args[0], a.args[1])
        print("%s: %d bytes" % (a.args[1], n))
    elif a.cmd == "shot":
        before = shots(b)
        b.run("remote shot")
        for _ in range(30):
            time.sleep(0.5)
            new = shots(b) - before
            if new:
                break
        else:
            raise SystemExit("no new screenshot")
        time.sleep(0.5)
        name = max(new)
        n = b.get("/sdcard/SHOTS/" + name, a.args[0])
        print("%s: %s, %d bytes" % (a.args[0], name, n))
    elif a.cmd == "exit":
        b.send("exit\r")
        b.quiet(0.3, 2)
        print("shell ended")
    else:
        raise SystemExit("what is %s?" % a.cmd)


if __name__ == "__main__":
    main()
