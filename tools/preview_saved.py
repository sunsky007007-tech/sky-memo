#!/usr/bin/env python3
"""Preview the SAVED confirmation card.

Renders the same layout the firmware uses so the box name, serial and title can
be checked without recording a note. Writes /tmp/saved_card.png.
"""
import os
import re

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(HERE, "..", "include", "cjkfont.h")
OUT = "/tmp/saved_card.png"

W = H = 200


def load_font():
    text = open(HEADER).read()
    bit = text.split("kCjkBitmaps")[1]
    rows = re.findall(r"\{([0-9A-Fx,]+)\},\s*//\s*U\+([0-9A-F]{4})", bit)
    return {int(cp, 16): [int(v, 16) for v in by.split(",")] for by, cp in rows}


def draw_text(px, x, y, s, table):
    cx = x
    for ch in s:
        cp = ord(ch)
        if cp == ' ':
            cx += 8
            continue
        w = 8 if cp < 0x80 else 16
        v = table.get(cp)
        if v:
            for r in range(16):
                hi, lo = v[r * 2], v[r * 2 + 1]
                for c in range(w):
                    bit = (hi >> (7 - c)) & 1 if c < 8 else (lo >> (15 - c)) & 1
                    if bit and 0 <= cx + c < W and 0 <= y + r < H:
                        px[cx + c, y + r] = 0
        cx += w
    return cx


def text_width(s, table):
    w = 0
    for ch in s:
        cp = ord(ch)
        w += 8 if cp < 0x80 else 16
    return w


def main():
    table = load_font()
    img = Image.new("1", (W, H), 1)
    px = img.load()

    # Check mark.
    cx, cy, r = W // 2, 40, 14
    for rad in (r, r - 1):
        for a in range(360):
            import math
            x = int(cx + rad * math.cos(math.radians(a)))
            y = int(cy + rad * math.sin(math.radians(a)))
            if 0 <= x < W and 0 <= y < H:
                px[x, y] = 0

    label = "CALENDAR #004"
    draw_text(px, (W - text_width(label, table)) // 2, 92, label, table)

    for x in range(20, W - 20):
        px[x, 114] = 0

    title = "浇花"
    draw_text(px, (W - text_width(title, table)) // 2, 130, title, table)

    img.resize((W * 3, H * 3), Image.NEAREST).save(OUT)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
