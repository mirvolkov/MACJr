#!/usr/bin/env python3
"""Pack SDLPoP's game data into the one file PRINCE_OF_PERSIA.ELF reads.

    pack.py [DATA_DIR] [OUT]     vendor/SDLPoP/data -> build/prince.pak

Copy it to PRINCE/prince.pak on the card. The data is the original game's
(copyrighted): the pack stays out of the repository. Needs Pillow.
The file's layout is in ../libc.c, an image's in ../sdl.c (IMG_Load_RW).
"""
import os
import struct
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
APPS = os.path.join(HERE, "..", "..")


def image(path):
    im = Image.open(path)
    if im.mode != "P":
        raise SystemExit(f"{path}: mode {im.mode}, not an indexed image")
    # The PNGs mark other colors transparent too, but the game makes color 0,
    # and only it, the transparent one of every image: nothing to keep.
    w, h = im.size
    px = im.tobytes()
    pal = bytes(im.getpalette("RGB"))
    top = max(px)
    n = max(top + 1, min(len(pal) // 3, 16))
    pal = pal[: n * 3].ljust(n * 3, b"\0")
    bits = 4 if n <= 16 else 8
    if bits == 4:
        rows = bytearray()
        for y in range(h):
            row = px[y * w : (y + 1) * w] + b"\0" * (w & 1)
            rows += bytes(row[x] << 4 | row[x + 1] for x in range(0, len(row), 2))
        px = bytes(rows)
    return b"PI" + struct.pack("<BBHH", bits, n - 1, w, h) + pal + px


def main():
    data = sys.argv[1] if len(sys.argv) > 1 else os.path.join(APPS, "..", "vendor", "SDLPoP", "data")
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(APPS, "build", "prince.pak")
    files = {}
    images = 0
    for folder, _, names in os.walk(data):
        rel = os.path.relpath(folder, data)
        for name in names:
            path = os.path.join(folder, name)
            if rel == "." and not name.upper().endswith(".DAT"):
                continue  # the window's icon, the lighting mask
            ext = name.rsplit(".", 1)[-1].lower()
            if rel != "." and ext not in ("png", "pal", "bin"):
                continue
            key = "data/" + ("" if rel == "." else rel.replace(os.sep, "/") + "/") + name
            if ext == "png":
                files[key] = image(path)
                images += 1
            else:
                with open(path, "rb") as f:
                    files[key] = f.read()
    if not images:
        raise SystemExit(f"no images in {data}")
    keys = sorted(files, key=lambda k: k.encode())
    names = b""
    where = []
    for k in keys:
        where.append(len(names))
        names += k.encode() + b"\0"
    names += b"\0" * (-len(names) % 4)
    pos = 16 + 12 * len(keys) + len(names)
    index = body = b""
    for k, at in zip(keys, where):
        blob = files[k]
        index += struct.pack("<III", at, pos + len(body), len(blob))
        body += blob + b"\0" * (-len(blob) % 4)
    with open(out, "wb") as f:
        f.write(b"POPPACK1" + struct.pack("<II", len(keys), len(names)) + index + names + body)
    print(f"{out}: {len(keys)} files ({images} images), {os.path.getsize(out)} bytes")


main()
