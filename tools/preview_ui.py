#!/usr/bin/env python3
"""Render the notes list page off-device to check the CJK font data.

Reads include/cjkfont.h, draws the same layout the firmware uses, and writes a
PNG. Much faster than flashing to find out a glyph is wrong.
"""
import os
import re
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(HERE, "..", "include", "cjkfont.h")
OUT = "/tmp/notes_page.png"

W = H = 200


def load_font():
    text = open(HEADER).read()
    cps = [int(v, 16) for v in re.findall(r"0x([0-9A-F]{4})", text.split("kCjkCodepoints")[1].split("};")[0])]
    # The firmware binary-searches this table; assert the invariant here so a
    # bad generation is caught on the host instead of on the device.
    if cps != sorted(cps):
        for i in range(1, len(cps)):
            if cps[i] < cps[i - 1]:
                raise SystemExit(
                    f"kCjkCodepoints is not sorted: index {i} has 0x{cps[i-1]:04X} "
                    f"then 0x{cps[i]:04X}. Binary search would fail."
                )
    bit = text.split("kCjkBitmaps")[1]
    rows = re.findall(r"\{([0-9A-Fx,]+)\},\s*//\s*U\+([0-9A-F]{4})", bit)
    table = {}
    for bytestr, cp in rows:
        vals = [int(v, 16) for v in bytestr.split(",")]
        table[int(cp, 16)] = vals
    if len(table) != len(cps):
        raise SystemExit(f"codepoint table has {len(cps)} entries but bitmaps has {len(table)}")
    return table


def draw_char(px, x, y, cp, table):
    if cp not in table:
        return 8
    vals = table[cp]
    w = 8 if cp < 0x80 else 16
    for row in range(16):
        hi = vals[row * 2]
        lo = vals[row * 2 + 1]
        for col in range(w):
            bit = (hi >> (7 - col)) & 1 if col < 8 else (lo >> (15 - col)) & 1
            if bit and 0 <= x + col < W and 0 <= y + row < H:
                px[x + col, y + row] = 0
    return w


def draw_text(px, x, y, s, table):
    cx = x
    for ch in s:
        cx += draw_char(px, cx, y, ord(ch), table)
    return cx


def main():
    table = load_font()
    img = Image.new("1", (W, H), 1)
    px = img.load()

    draw_text(px, 12, 10, "NOTE", table)
    # Separator under the header, matching the firmware's header() helper.
    for x in range(12, 188):
        px[x, 30] = 0

    titles = [
        "我现在开始录音啦，能听到我说话吗？",
        "我开始录音了，能听到我说话吗？",
        "你能听到我说话吗？我现在重新录了一条。",
        "现在开始重新录制了，试一下这个崩溃的结果是不是解决了。",
    ]
    for i, t in enumerate(titles):
        row_y = 34 + i * 20
        draw_text(px, 6, row_y, ">" if i == 0 else " ", table)
        draw_text(px, 16, row_y, f"#{i + 1:03d}", table)
        draw_text(px, 54, row_y, t[:6], table)
        # Faint reference line at the bottom of each row cell, only in preview,
        # to confirm every element sits on the same baseline.
        for x in range(4, 196):
            if px[x, row_y + 16] == 1:
                px[x, row_y + 16] = 0

    draw_text(px, 12, 146, "BOOT next", table)
    draw_text(px, 12, 166, "PWR play", table)
    draw_text(px, 12, 186, "hold BOOT back", table)

    img.resize((W * 3, H * 3), Image.NEAREST).save(OUT)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
