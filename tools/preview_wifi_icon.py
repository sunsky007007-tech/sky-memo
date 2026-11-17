#!/usr/bin/env python3
"""Renders the generated Wi-Fi icons, plus a mock of the header they sit in.

Reading the packed bitmap back out of the header (rather than re-running the
generator) verifies what the firmware will actually draw, including the packing
order.

Usage: preview_wifi_icon.py [--header]
"""
import os
import re
import sys

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load(name):
    src = open(os.path.join(ROOT, "include", "wifiicon.h")).read()
    w = int(re.search(r"kWifiIconW = (\d+)", src).group(1))
    h = int(re.search(r"kWifiIconH = (\d+)", src).group(1))
    block = re.search(rf"{name}\[\d+\]\[\d+\] = \{{(.*?)\}};", src, re.S).group(1)
    rows = []
    for line in block.strip().splitlines():
        line = line.strip().rstrip(",")
        if not line.startswith("{"):
            continue
        vals = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", line)]
        row = []
        for byte in vals:
            for bit in range(8):
                row.append(1 if byte & (0x80 >> bit) else 0)
        rows.append(row[:w])
    return rows, w, h


def to_image(rows, scale):
    h = len(rows)
    w = len(rows[0])
    im = Image.new("L", (w, h), 255)
    px = im.load()
    for y, row in enumerate(rows):
        for x, v in enumerate(row):
            if v:
                px[x, y] = 0
    return im.resize((w * scale, h * scale), Image.NEAREST)


def main():
    on, w, h = load("kWifiIconOn")
    off, _, _ = load("kWifiIconOff")

    scale = 8
    a = to_image(on, scale)
    b = to_image(off, scale)
    gap = 24
    out = Image.new("L", (a.width + gap + b.width, a.height), 205)
    out.paste(a, (0, 0))
    out.paste(b, (a.width + gap, 0))
    path = "/tmp/wifi_icons.png"
    out.save(path)
    print(f"wrote {path}  {out.size}  ({w}x{h} each)")

    if "--header" in sys.argv:
        # Mock the home header at 1x so the icon can be judged against the text
        # and battery it will actually sit beside.
        scale2 = 4
        canvas = Image.new("L", (200, 40), 255)
        on_small = to_image(on, 1)
        canvas.paste(on_small, (150 - w, 9))
        # battery: outline 24x12 at x=158 y=14 plus the nub
        px = canvas.load()
        for x in range(158, 182):
            for y in range(14, 26):
                if x in (158, 181) or y in (14, 25):
                    px[x, y] = 0
        for x in range(182, 185):
            for y in range(17, 23):
                px[x, y] = 0
        for i in range(4):
            for x in range(160 + i * 5, 164 + i * 5):
                for y in range(16, 24):
                    px[x, y] = 0
        for x in range(12, 188):
            px[x, 28] = 0
        big = canvas.resize((200 * scale2, 40 * scale2), Image.NEAREST)
        p2 = "/tmp/wifi_header.png"
        big.save(p2)
        print("wrote", p2, big.size)


if __name__ == "__main__":
    main()
