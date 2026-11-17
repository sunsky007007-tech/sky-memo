#!/usr/bin/env python3
"""Preview the drill-down item card.

Renders the same layout the firmware uses: SKY and position in the header, the
box name with its count, the item, the due date, then NEXT / BACK. Writes
/tmp/item_card.png.
"""
import math
import os
import re

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(HERE, "..", "include", "cjkfont.h")
OUT = "/tmp/item_card.png"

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


def width_of(s, table):
    return sum(8 if ord(c) < 0x80 else 16 for c in s)


def hline(px, y, x0=14, x1=186):
    for x in range(x0, x1):
        if 0 <= x < W and 0 <= y < H:
            px[x, y] = 0


def main():
    table = load_font()
    img = Image.new("1", (W, H), 1)
    px = img.load()

    # Header.
    draw_text(px, 14, 12, "SKY", table)
    pos = "2/5"
    draw_text(px, 186 - width_of(pos, table), 12, pos, table)
    hline(px, 38)

    # Box name and count.
    draw_text(px, 14, 42, "CALENDAR", table)
    draw_text(px, 186 - 8, 42, "5", table)
    hline(px, 66)

    # Item.
    draw_text(px, 14, 84, "预定明天会议室", table)

    # Due.
    draw_text(px, 14, 124, "due 2026-11-14", table)

    # Footer.
    hline(px, 156)
    draw_text(px, 14, 160, "NEXT", table)
    draw_text(px, 186 - width_of("BACK", table), 160, "BACK", table)

    img.resize((W * 3, H * 3), Image.NEAREST).save(OUT)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
