#!/usr/bin/env python3
"""Touch up the 12-screen UI sheet without redesigning it.

Only two kinds of change, everything else is the original pixels:
  * text that was cut off at the bottom of the panel is redrawn so it is visible
    (home footer, menu footer, "hold a little longer" toast, wrapped answer);
  * things that were visibly out of line are lined up (selected-row bars
    centred on their text, list numbers centred on the title, answer text no
    longer starts a line with "," or splits "8:30").

New text is rendered with the firmware's own fonts (Adafruit 5x7 for hints,
include/cjkfont.h for CJK) at 200x200 and scaled with the same factor the sheet
used, so it matches the surrounding pixels.

Usage: fix_sheet.py ORIGINAL_SHEET.png [OUT_DIR]
"""
import os
import re
import sys

from PIL import Image, ImageChops, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
GLCD = os.path.join(ROOT, ".pio/libdeps/epaper154/Adafruit GFX Library/glcdfont.c")
CJKH = os.path.join(ROOT, "include/cjkfont.h")

XS = [8, 262, 516, 770]          # panel origins on the sheet
YS = [8, 279, 549]
P = 246                          # panel size on the sheet (device 200 px)
D = 200


# ---------------------------------------------------------------- fonts
def load_glcd():
    text = open(GLCD).read()
    body = text.split("font[]")[1].split("};")[0]
    vals = [int(v, 16) for v in re.findall(r"0x[0-9A-Fa-f]{2}", body)]
    assert len(vals) >= 256 * 5
    return vals


def load_cjk():
    text = open(CJKH).read()
    cps = [int(v, 16) for v in re.findall(r"0x([0-9A-F]{4})", text.split("kCjkCodepoints")[1].split("};")[0])]
    data = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", text.split("kCjkBitmaps")[1])]
    assert len(data) == len(cps) * 32, (len(data), len(cps))
    return {cp: data[i * 32:(i + 1) * 32] for i, cp in enumerate(cps)}


GLCD_FONT = load_glcd()
CJK = load_cjk()


def glcd_text(layer, x, y, s):
    """Adafruit classic 5x7 font, size 1, 6 px advance. Draws black on `layer`."""
    px = layer.load()
    for i, ch in enumerate(s):
        for col in range(5):
            bits = GLCD_FONT[ord(ch) * 5 + col]
            for row in range(7):
                if bits >> row & 1:
                    px[x + i * 6 + col, y + row] = 0


def cjk_width(ch):
    """Advance exactly as src/cjktext.cpp cellWidth(): CJK is a full 16 px cell,
    ASCII is its ink width + 1 column, capped at the 8 px half cell."""
    cp = ord(ch)
    if cp >= 0x80:
        return 16
    v = CJK.get(cp)
    if v is None:
        return 8
    cols = [c for c in range(16) for r in range(16)
            if (v[r * 2] >> (7 - c) & 1 if c < 8 else v[r * 2 + 1] >> (15 - c) & 1)]
    if not cols:
        return 4
    return min(max(cols) - min(cols) + 2, 8)


def cjk_text(layer, x, y, s):
    px = layer.load()
    cx = x
    for ch in s:
        cp = ord(ch)
        v = CJK[cp]
        w = cjk_width(ch)
        for row in range(16):
            hi, lo = v[row * 2], v[row * 2 + 1]
            for col in range(w):
                bit = (hi >> (7 - col)) & 1 if col < 8 else (lo >> (15 - col)) & 1
                if bit:
                    px[cx + col, y + row] = 0
        cx += w
    return cx - x


# ---------------------------------------------------------------- wrapping
NO_START = set("，。！？、；：）》」』】,.!?;:)")
NO_END = set("（《「『【(")


# Words that must not be split across two lines. Only what the sample answers
# need; the firmware has no dictionary, this is just for the mockup.
WORDS = ["今日", "待办", "高铁", "开会", "打卡", "上班", "下班", "午餐", "海鲜", "今天", "之后", "没有", "安排"]


def units(s):
    """Wrap units: one CJK char, or an ASCII run such as 17:40; closing
    punctuation sticks to the unit before it, opening brackets to the next."""
    out, cur = [], ""
    for ch in s:
        if ord(ch) < 0x80:
            cur += ch
            continue
        if cur:
            out.append(cur)
            cur = ""
        if ch in NO_START and out:
            out[-1] += ch
        else:
            out.append(ch)
    if cur:
        out.append(cur)
    # glue dictionary words (the punctuation stuck to a unit stays with it)
    glued, i = [], 0
    while i < len(out):
        if i + 1 < len(out) and (out[i] + out[i + 1][0]) in WORDS and len(out[i]) == 1:
            glued.append(out[i] + out[i + 1])
            i += 2
        else:
            glued.append(out[i])
            i += 1
    out = glued
    merged, i = [], 0
    while i < len(out):
        if out[i][-1] in NO_END and i + 1 < len(out):
            merged.append(out[i] + out[i + 1])
            i += 2
        else:
            merged.append(out[i])
            i += 1
    return merged


def width(s):
    return sum(cjk_width(c) for c in s)


def wrap(s, max_w):
    lines, cur = [], ""
    for u in units(s):
        if cur and width(cur + u) > max_w:
            lines.append(cur)
            cur = u
        else:
            cur += u
    if cur:
        lines.append(cur)
    return lines


# ---------------------------------------------------------------- helpers
def up(layer):
    return layer.resize((P, P), Image.BILINEAR)


def blank():
    return Image.new("L", (D, D), 255)


def darken(panel, layer):
    """Lay new black text over a panel (text on white only)."""
    return ImageChops.darker(panel, up(layer))


def whiteout(panel, box):
    ImageDraw.Draw(panel).rectangle(box, fill=255)


def ink_rows(panel, x0, x1, y0, y1, dark=True):
    px = panel.load()
    ys = [y for y in range(y0, y1)
          if any((px[x, y] < 128) == dark for x in range(x0, x1))]
    return (ys[0], ys[-1]) if ys else None


def ink_cols(panel, x0, x1, y0, y1, dark=True):
    px = panel.load()
    xs = [x for x in range(x0, x1)
          if any((px[x, y] < 128) == dark for y in range(y0, y1))]
    return (xs[0], xs[-1]) if xs else None


# ---------------------------------------------------------------- fixes
def fix_home(panel, bar, footer):
    """Home screen. `bar` is the (top, bottom) rows of the selected bar, or
    None. The bar is re-centred on its text, the number column is lined up, and
    the footer that used to be cut off is drawn inside the panel."""
    src = panel.copy()
    p = panel.copy()
    px = src.load()

    # Right-align the counts: "6" and "14" ended at different x.
    # (measured on the unselected panel: 6 -> 224, 14 -> 226)
    if bar:
        bt, bb = bar
        # Text rows inside the bar (light pixels on the black bar).
        tr = ink_rows(src, 22, 227, bt + 3, bb - 2, dark=False)
        tt, tb = tr
        h = bb - bt + 1
        centre = (tt + tb) / 2
        nt = int(round(centre - h / 2))
        nb = nt + h - 1
        text = src.crop((20, tt - 1, 227, tb + 2))
        # number "6" for the CALENDAR bar sits 2 px left of the "14" under it
        if bt < 150:
            cols = ink_cols(src, 190, 232, tt, tb + 1, dark=False)
            if cols:
                dx = 226 - cols[1]
                num = src.crop((190, tt - 1, 227, tb + 2))
                text.paste(Image.new("L", num.size, 0), (190 - 20, 0))
                text.paste(num, (190 - 20 + dx, 0))
        whiteout(p, (8, bt - 1, 240, bb + 1))
        ImageDraw.Draw(p).rounded_rectangle((12, nt, 233, nb), radius=5, fill=0)
        p.paste(text, (20, tt - 1))

    if bar is None or bar[0] > 150:
        # CALENDAR row is not selected: nudge its "6" onto the same right edge
        cols = ink_cols(src, 190, 232, 138, 160)
        if cols:
            dx = 226 - cols[1]
            rows = ink_rows(src, 190, 232, 135, 162)
            box = (190, rows[0] - 1, 232, rows[1] + 2)
            piece = src.crop(box)
            whiteout(p, box)
            p.paste(piece, (box[0] + dx, box[1]))

    # footer: old one was clipped by the panel edge
    whiteout(p, (8, 231, 240, 246))
    layer = blank()
    glcd_text(layer, 15, 186, footer)
    return darken(p, layer)


def fix_menu(panel):
    p = panel.copy()
    whiteout(p, (8, 200, 240, 246))
    layer = blank()
    glcd_text(layer, 12, 176, "BOOT next  PWR open")
    glcd_text(layer, 12, 188, "hold BOOT back")
    return darken(p, layer)


def fix_list(panel):
    """Numbers sat on the baseline, 8 px below the middle of the title, and
    'someday' touched the title above it."""
    src = panel.copy()
    p = panel.copy()
    bands = [(36, 75), (75, 118), (118, 160), (160, 205)]
    for y0, y1 in bands:
        r = ink_rows(src, 17, 52, y0, y1)
        if not r:
            continue
        # margin of 3 px keeps the anti-aliased fringe with the glyphs
        piece = src.crop((15, r[0] - 3, 53, r[1] + 4))
        whiteout(p, (15, r[0] - 3, 52, r[1] + 3))
        p.paste(piece, (15 + 4, r[0] - 3 - 8))
    # 'someday': the small line under the second title
    if ink_rows(src, 55, 112, 103, 112):
        sub = src.crop((55, 102, 112, 114))
        whiteout(p, (55, 102, 112, 114))
        p.paste(sub, (55, 105))
    return p


def fix_ask(panel, text):
    p = panel.copy()
    whiteout(p, (8, 80, 240, 186))
    lines = wrap(text, 176)
    assert len(lines) <= 4, lines
    layer = blank()
    for i, ln in enumerate(lines):
        cjk_text(layer, 13, 70 + i * 18, ln)
    return darken(p, layer), lines


# ---------------------------------------------------------------- main
def main():
    src = Image.open(sys.argv[1]).convert("L")
    out = os.path.abspath(sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "design"))
    os.makedirs(os.path.join(out, "fixed"), exist_ok=True)

    panels = {}
    for n in range(12):
        panels[n + 1] = src.crop((XS[n % 4], YS[n // 4], XS[n % 4] + P, YS[n // 4] + P))

    fixed = dict(panels)
    fixed[1] = fix_home(panels[1], (139, 165), "3xBOOT today  3xPWR week")
    fixed[2] = fix_home(panels[2], (198, 224), "3xBOOT today  3xPWR week")
    # too_short is the home screen with MENU selected plus the toast text;
    # its old layout was an earlier one with the rows cut off.
    fixed[12] = fix_home(panels[2], (198, 224), "Hold a little longer")
    fixed[5] = fix_menu(panels[5])
    fixed[6] = fix_list(panels[6])
    fixed[7] = fix_list(panels[7])
    fixed[10], lines = fix_ask(panels[10], "今日待办：17:40乘高铁，15:00开会。需打卡：8:30上班，17:30下班。另需备午餐海鲜。")
    print("answer wrapped as:", lines)

    sheet = src.copy()
    for n, im in fixed.items():
        sheet.paste(im, (XS[(n - 1) % 4], YS[(n - 1) // 4]))
        im.save(os.path.join(out, "fixed", f"{n:02d}.png"))
    sheet.save(os.path.join(out, "sheet_fixed.png"))
    print("wrote", os.path.join(out, "sheet_fixed.png"))


if __name__ == "__main__":
    main()
