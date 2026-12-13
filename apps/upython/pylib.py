#!/usr/bin/env python3
"""Make pylib.h: the Python library built into UPYTHON.ELF.

    pylib.py <out.h> lib/a.py lib/b.py ...

Each source becomes a C string; modfile.c's import finds a.py there when
the working directory has no a.py of its own.
"""
import os
import sys


def c_string(data):
    out, line = [], '"'
    for b in data:
        ch = chr(b)
        if ch == "\\":
            piece = "\\\\"
        elif ch == '"':
            piece = '\\"'
        elif ch == "\n":
            piece = "\\n"
        elif 0x20 <= b < 0x7F:
            piece = ch
        else:
            piece = "\\%03o" % b
        line += piece
        if ch == "\n" or len(line) > 100:
            out.append(line + '"')
            line = '"'
    out.append(line + '"')
    return "\n    ".join(out)


def main():
    out, sources = sys.argv[1], sys.argv[2:]
    parts = [
        "/* Made by pylib.py from apps/upython/lib: don't edit. */",
        "#include <stddef.h>",
        "typedef struct { const char *name; const char *src; size_t len; } pylib_t;",
        "static const pylib_t s_pylib[] = {",
    ]
    for path in sorted(sources):
        with open(path, "rb") as f:
            data = f.read()
        parts.append('  {"%s",\n    %s,\n    %d},' % (os.path.basename(path), c_string(data), len(data)))
    parts.append("};")
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    with open(out, "w") as f:
        f.write("\n".join(parts) + "\n")


if __name__ == "__main__":
    main()
