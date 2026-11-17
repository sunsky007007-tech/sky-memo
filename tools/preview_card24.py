#!/usr/bin/env python3
"""Preview the card with the 24 px title face.

Parses cjkfont24.h so the preview uses the actual glyphs the firmware will draw.
Writes /tmp/card24.png.
"""
import math
import os
import re

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
HDR = os.path.join(HERE, "..", "include", "cjkfont24.h")
OUT = "/tmp/card24.png"

W = H = 200
SIZE = 24
STRIDE = 3


def load():
    text = open(HDR).read()
    bits = text.split("kCjk24Bitmaps")[1]
    entries = {}
    # Each glyph is one line: " 0x00,0x00,..., // U+4E00"
    for m in re.finditer(r"((?:0x[0-9A-F]{2},){%d})\s*//\s*U\+([0-9A-F]{4})" % (SIZE * STRIDE),
                         bits):
        vals = [int(v, 16) for v in re.findall(r"0x([0-9A-F]{2})", m.group(1))]
        entries[int(m.group(2), 16)] = vals
    return entries


def draw(px, table, x, y, s):
    cx = x
    for ch in s:
        cp = ord(ch)
        w = SIZE // 2 if cp < 0x80 else SIZE
        v = table.get(cp)
        if v:
            for r in range(SIZE):
                row = v[r * STRIDE:(r + 1) * STRIDE]
                for c in range(w):
                    byte = row[c // 8]
                    if (byte >> (7 - (c % 8))) & 1:
                        if 0 <= cx + c < W and 0 <= y + r < H:
                            px[cx + c, y + r] = 0
        cx += w
    return cx


def textw(s):
    return sum(SIZE // 2 if ord(c) < 0x80 else SIZE for c in s)


def main():
    table = load()
    print(f"{len(table)} glyphs loaded")
    img = Image.new("1", (W, H), 1)
    px = img.load()

    # Header: box name and position.
    draw(px, table, 14, 20, "CAL")   # placeholder, real one uses 9pt font
    for x in range(14, 186):
        px[x, 42] = 0

    # Title at 24 px.
    draw(px, table, 14, 56, "预定明天会议室")

    # Due date below (firmware uses FreeSans9pt, ~12 px here).
    draw(px, table, 14, 108, "2026-11-14")

    for x in range(14, 186):
        px[x, 156] = 0
    draw(px, table, 14, 164, "NEXT")
    draw(px, table, 186 - textw("BACK"), 164, "BACK")

    img.resize((W * 3, H * 3), Image.NEAREST).save(OUT)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
