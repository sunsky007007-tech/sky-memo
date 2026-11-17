#!/usr/bin/env python3
"""Preview the simplified drill-down card.

Header is now a single row: box name on the left, position on the right, one
rule. The old SKY wordmark and the second "CALENDAR 5" row with its own rule are
gone. Writes /tmp/item_card2.png.
"""
import os
import re

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(HERE, "..", "include", "cjkfont.h")
OUT = "/tmp/item_card2.png"

W = H = 200


def load_font():
    text = open(HEADER).read()
    bit = text.split("kCjkBitmaps")[1]
    rows = re.findall(r"\{([0-9A-Fx,]+)\},\s*//\s*U\+([0-9A-F]{4})", bit)
    return {int(cp, 16): [int(v, 16) for v in by.split(",")] for by, cp in rows}


def draw(px, x, y, s, table):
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


def width(s):
    return sum(8 if ord(c) < 0x80 else 16 for c in s)


def main():
    table = load_font()
    img = Image.new("1", (W, H), 1)
    px = img.load()

    # Single header row: box name left, position right.
    draw(px, 14, 20, "CALENDAR", table)
    pos = "1/2"
    draw(px, 186 - width(pos), 20, pos, table)
    for x in range(14, 186):
        px[x, 42] = 0

    # Item.
    draw(px, 14, 62, "预定明天会议室", table)

    # Due.
    draw(px, 14, 86, "due 2026-11-14", table)

    # Footer.
    for x in range(14, 186):
        px[x, 156] = 0
    draw(px, 14, 164, "NEXT", table)
    draw(px, 186 - width("BACK"), 164, "BACK", table)

    img.resize((W * 3, H * 3), Image.NEAREST).save(OUT)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
