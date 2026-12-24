#!/usr/bin/env python3
"""Turn a fixed-width BDF font (ISO10646) into a CP866 C table for the tty.

    bdf2font.py FONT.bdf NAME > font_NAME.c

Each of the 256 codes gets the glyph of its CP866 character: ASCII 32-126,
the CP866 page 128-255 (Cyrillic, box drawing, shades, symbols), and codes
30 and 31 the arrows of the scroll bar (as the 8x16 built-in font has
them). The rest of the controls are blank; a character the font lacks is
'?'. A glyph row is one byte, the leftmost pixel in its top bit, so the
cell is at most 8 pixels wide. Made for X11's public-domain misc-fixed
fonts (6x12.bdf: -Misc-Fixed-Medium-R-SemiCondensed--12-...).
"""
import sys


def read_bdf(path):
    glyphs, width, height, descent = {}, 0, 0, 0
    with open(path, encoding="latin-1") as f:
        lines = iter(f.read().splitlines())
    for line in lines:
        if line.startswith("FONTBOUNDINGBOX"):
            _, w, h, _x, y = line.split()
            width, height, descent = int(w), int(h), -int(y)
        elif line.startswith("ENCODING"):
            code = int(line.split()[1])
            bbx, rows = None, []
            for line in lines:
                if line.startswith("BBX"):
                    bbx = [int(v) for v in line.split()[1:]]
                elif line == "BITMAP":
                    for line in lines:
                        if line == "ENDCHAR":
                            break
                        rows.append((int(line, 16), len(line) * 4))  # bits, how many
                    break
            glyphs[code] = (bbx, rows)
    return glyphs, width, height, descent


def cell(glyph, width, height, descent):
    """The glyph in a width x height cell: a byte per row, MSB leftmost."""
    out = [0] * height
    (w, h, xoff, yoff), rows = glyph
    top = height - descent - (yoff + h)  # the cell row of the glyph's top row
    for i, (bits, nbits) in enumerate(rows):
        r = top + i
        if 0 <= r < height:
            for x in range(w):
                if bits >> (nbits - 1 - x) & 1:
                    px = xoff + x
                    if 0 <= px < 8:
                        out[r] |= 0x80 >> px
    return out


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    path, name = sys.argv[1], sys.argv[2]
    glyphs, width, height, descent = read_bdf(path)
    if width > 8:
        sys.exit("cells wider than 8 pixels need more than a byte per row")
    table = []
    for code in range(256):
        if code == 30:
            uc = 0x25B2  # ▲
        elif code == 31:
            uc = 0x25BC  # ▼
        elif code < 32 or code == 127:
            uc = None
        else:
            uc = ord(bytes([code]).decode("cp866"))
        if uc is None:
            table.append([0] * height)
        else:
            table.append(cell(glyphs.get(uc, glyphs[ord("?")]), width, height, descent))
    print(f"/* {width}x{height} font: CP866, made by apps/tools/bdf2font.py from {path.split('/')[-1]}")
    print(" * (X11 misc-fixed, public domain). A byte per row, the leftmost pixel in")
    print(" * the top bit. Codes 30 and 31 are the scroll bar's arrows. */")
    print("#include <stdint.h>")
    print(f"const uint8_t macjr_font_{name}[256][{height}] = {{")
    for code, rows in enumerate(table):
        ch = bytes([code]).decode("cp866") if 32 <= code != 127 else ""
        note = f" {ch}" if ch and ch not in "*/\\" else ""
        print("  { " + ", ".join(f"0x{b:02x}" for b in rows) + f" }}, /* {code:3d}{note} */")
    print("};")


if __name__ == "__main__":
    main()
