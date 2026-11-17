#!/usr/bin/env python3
"""Unified layout for the 12 SKY screens, rendered with the firmware's fonts.

Every screen is built from the same few components so that whatever two
screens share looks identical on both:

  header   title (FreeSansBold9pt, baseline 20) on the left; on the right the
           page counter (same font) on paged screens, Wi-Fi + battery elsewhere;
           rule y=28
  footer   rule y=170, then either hint lines (5x7) or two action labels
           (FreeSansBold12pt). Same rule, same margins on every screen.
  row      26 px high (menu / home) or 30 px (lists), frame spans the rule width,
           selected = transparent frame (2 px outline), text unchanged. No ">" cursor.
  margins  14 px left/right everywhere.

Fonts, sizes and positions are the constants below; the script asserts that no
two text boxes overlap, that nothing leaves the 6 px safe area and that text
stays inside the row / button it belongs to.

Usage: ui_unified.py [OUT_DIR]     (default ./design/unified_v2)
"""
import os
import re
import sys

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
FONTS = os.path.join(ROOT, ".pio/libdeps/epaper154/Adafruit GFX Library/Fonts")
GLCD = os.path.join(ROOT, ".pio/libdeps/epaper154/Adafruit GFX Library/glcdfont.c")

W = H = 200
INK, PAPER = 0, 255

# ---- the design system ----------------------------------------------------
M = 14                       # left / right margin
X0, X1 = M, W - M            # content span (rule, bars, text edges)
HEAD_BASE = 20               # header title baseline
HEAD_RULE = 28
FOOT_RULE = 171
BORDER = 2                   # selection frame thickness
ROW_PAD = 8                  # text inset inside a bar
ROW_H, ROW_PITCH = 26, 27    # menu / home rows
LIST_H, LIST_PITCH = 30, 32  # list rows (title + optional second line)
BODY_TOP = 33


# ---- Adafruit GFX font loader ---------------------------------------------
class GfxFont:
    def __init__(self, name):
        text = open(os.path.join(FONTS, name + ".h")).read()
        bm = text.split("Bitmaps[] PROGMEM = {")[1].split("};")[0]
        self.bitmap = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", bm)]
        gl = text.split("Glyphs[] PROGMEM = {")[1].split("};")[0]
        self.glyphs = [tuple(int(v) for v in g) for g in re.findall(
            r"\{\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+),\s*(-?\d+)\s*\}", gl)]
        m = re.search(r"0x([0-9A-F]{2}),\s*0x([0-9A-F]{2}),\s*(\d+)\s*\};", text.split("Glyphs[] PROGMEM")[1])
        self.first, self.last, self.yadv = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3))
        h = self.glyphs[ord("H") - self.first]
        self.cap = h[2]                       # cap height in px
        g = self.glyphs[ord("g") - self.first]
        self.desc = g[2] + g[5]               # descender depth below baseline

    def glyph(self, ch):
        c = ord(ch)
        if c < self.first or c > self.last:
            c = ord("?")
        return self.glyphs[c - self.first]

    def width(self, s):
        return sum(self.glyph(c)[3] for c in s)


F9 = GfxFont("FreeSans9pt7b")
F9B = GfxFont("FreeSansBold9pt7b")
F12 = GfxFont("FreeSans12pt7b")
F12B = GfxFont("FreeSansBold12pt7b")
F18B = GfxFont("FreeSansBold18pt7b")


# ---- 5x7 system font -------------------------------------------------------
def _glcd():
    body = open(GLCD).read().split("font[]")[1].split("};")[0]
    return [int(v, 16) for v in re.findall(r"0x[0-9A-Fa-f]{2}", body)]


GLCD_FONT = _glcd()


# ---- CJK bitmap fonts ------------------------------------------------------
def _cjk(path, prefix, size):
    t = open(path).read()
    cps = [int(v, 16) for v in re.findall(r"0x([0-9A-F]{4})", t.split(prefix + "Codepoints")[1].split("};")[0])]
    data = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", t.split(prefix + "Bitmaps")[1])]
    stride = (size + 7) // 8
    n = size * stride
    assert len(data) == len(cps) * n, (len(data), len(cps), n)
    return {cp: data[i * n:(i + 1) * n] for i, cp in enumerate(cps)}, stride


CJK16, S16 = _cjk(os.path.join(ROOT, "include/cjkfont.h"), "kCjk", 16)
CJK24, S24 = _cjk(os.path.join(ROOT, "include/cjkfont24.h"), "kCjk24", 24)


def _bit(g, stride, row, col):
    return g[row * stride + col // 8] >> (7 - col % 8) & 1


def cjk_adv(face, ch):
    """Mirror of cellWidth() in src/cjktext.cpp."""
    tab, stride, size = face
    cp = ord(ch)
    if cp >= 0x80:
        return size
    g = tab.get(cp)
    if g is None:
        return size // 2
    cols = [c for c in range(size) for r in range(size) if _bit(g, stride, r, c)]
    if not cols:
        return size // 4
    return min(max(cols) - min(cols) + 2, size // 2)


FACE16 = (CJK16, S16, 16)
FACE24 = (CJK24, S24, 24)


# ---- screen ---------------------------------------------------------------
class Screen:
    def __init__(self, name):
        self.name = name
        self.img = Image.new("L", (W, H), PAPER)
        self.px = self.img.load()
        self.boxes = []       # (x0, y0, x1, y1, label, container)

    # primitives
    def _put(self, x, y, color):
        if 0 <= x < W and 0 <= y < H:
            self.px[x, y] = color

    def hline(self, y, x0=X0, x1=X1):
        ImageDraw.Draw(self.img).line([(x0, y), (x1 - 1, y)], fill=INK)

    def bar(self, x0, y0, x1, y1, r=3):
        """Selection frame: transparent inside, 2 px outline, small corner radius."""
        ImageDraw.Draw(self.img).rounded_rectangle([x0, y0, x1 - 1, y1 - 1], radius=r,
                                                   outline=INK, width=BORDER)

    # text
    def gfx(self, font, x, base, s, color=INK, anchor="l", box=None):
        w = font.width(s)
        if anchor == "r":
            x -= w
        elif anchor == "c":
            x -= w // 2
        cx = x
        lo, hi = 10 ** 6, -10 ** 6
        for ch in s:
            off, gw, gh, adv, xo, yo = font.glyph(ch)
            bit = 0
            for yy in range(gh):
                for xx in range(gw):
                    if font.bitmap[off + (bit >> 3)] >> (7 - (bit & 7)) & 1:
                        self._put(cx + xo + xx, base + yo + yy, color)
                    bit += 1
            if gw and gh:
                lo = min(lo, base + yo)
                hi = max(hi, base + yo + gh - 1)
            cx += adv
        self.boxes.append((x, lo, cx - 1, hi, s, box))
        return w

    def small(self, x, y, s, color=INK, anchor="l", box=None):
        """Adafruit classic 5x7, top-left at (x, y)."""
        w = 6 * len(s) - 1
        if anchor == "r":
            x -= w
        elif anchor == "c":
            x -= w // 2
        for i, ch in enumerate(s):
            for col in range(5):
                bits = GLCD_FONT[ord(ch) * 5 + col]
                for row in range(7):
                    if bits >> row & 1:
                        self._put(x + i * 6 + col, y + row, color)
        self.boxes.append((x, y, x + w - 1, y + 6, s, box))
        return w

    def cjk(self, face, x, y, s, color=INK, box=None):
        tab, stride, size = face
        cx = x
        for ch in s:
            adv = cjk_adv(face, ch)
            g = tab[ord(ch)]
            for r in range(size):
                for c in range(adv):
                    if _bit(g, stride, r, c):
                        self._put(cx + c, y + r, color)
            cx += adv
        self.boxes.append((x, y, cx - 1, y + size - 1, s, box))
        return cx - x

    def cjk_width(self, face, s):
        return sum(cjk_adv(face, c) for c in s)

    def cjk_fit(self, face, s, max_w):
        """Same behaviour as cjkEllipsize: cut and append '..'."""
        if self.cjk_width(face, s) <= max_w:
            return s
        dots = self.cjk_width(face, "..")
        while s and self.cjk_width(face, s) + dots > max_w:
            s = s[:-1]
        return s + ".."

    # components -----------------------------------------------------------
    def wifi(self, right, y):
        import wifi_bits
        for row in range(24):
            for col in range(26):
                if wifi_bits.ON[row][col // 8] >> (7 - col % 8) & 1:
                    self._put(right - 26 + col, y + row, INK)

    def battery(self, x, y, bars=4):
        d = ImageDraw.Draw(self.img)
        d.rounded_rectangle([x, y, x + 23, y + 11], radius=2, outline=INK)
        d.rectangle([x + 24, y + 3, x + 25, y + 8], fill=INK)
        for i in range(bars):
            d.rectangle([x + 2 + i * 5, y + 2, x + 5 + i * 5, y + 9], fill=INK)

    def header(self, title, counter=None):
        """Title left. Right slot: page counter on paged screens (same font as
        the title family, right-aligned to the rule), Wi-Fi + battery elsewhere."""
        self.gfx(F9B, X0, HEAD_BASE, title)
        if counter:
            self.gfx(F9B, X1, HEAD_BASE, counter, anchor="r")
        else:
            self.battery(X1 - 26, 8)
            self.wifi(X1 - 26 - 4, 1)
        self.hline(HEAD_RULE)

    def footer_hints(self, left, right=None, line2=None):
        self.hline(FOOT_RULE)
        self.small(X0, FOOT_RULE + 7, left)
        if right:
            self.small(X1, FOOT_RULE + 7, right, anchor="r")
        if line2:
            self.small(X0, FOOT_RULE + 18, line2)

    def footer_actions(self, left="NEXT", right="BACK"):
        self.hline(FOOT_RULE)
        base = FOOT_RULE + 6 + F12B.cap          # cap height centred in the zone
        self.gfx(F12B, X0, base, left)
        self.gfx(F12B, X1, base, right, anchor="r")

    def row(self, y, h, selected):
        box = (X0, y, X1, y + h)
        if selected:
            self.bar(*box)
        return box, INK

    def menu_row(self, y, selected, label, count=None, font=F9):
        box, col = self.row(y, ROW_H, selected)
        base = y + (ROW_H + font.cap - font.desc) // 2
        self.gfx(font, X0 + ROW_PAD, base, label, col, box=box)
        if count is not None:
            self.gfx(font, X1 - ROW_PAD, base, count, col, anchor="r", box=box)

    def list_row(self, y, selected, num, title, sub=None):
        box, col = self.row(y, LIST_H, selected)
        self.small(X0 + ROW_PAD, y + (LIST_H - 7) // 2, num, col, box=box)
        tx = X0 + ROW_PAD + 6 * 3 + 6
        t = self.cjk_fit(FACE16, title, X1 - ROW_PAD - tx)
        if sub:
            self.cjk(FACE16, tx, y + 3, t, col, box=box)
            self.small(tx, y + 21, sub, col, box=box)
        else:
            self.cjk(FACE16, tx, y + (LIST_H - 16) // 2, t, col, box=box)

    # checks ---------------------------------------------------------------
    def check(self):
        errs = []
        B = self.boxes
        for i, a in enumerate(B):
            if a[0] < 6 or a[2] > W - 6 or a[1] < 4 or a[3] > H - 4:
                errs.append(f"out of safe area: {a[4]!r} {a[:4]}")
            c = a[5]
            if c and (a[0] < c[0] + 3 or a[2] > c[2] - 3 or a[1] < c[1] + BORDER + 1 or a[3] > c[3] - BORDER - 1):
                errs.append(f"outside its container: {a[4]!r} {a[:4]} in {c}")
            for b in B[i + 1:]:
                if a[0] <= b[2] and b[0] <= a[2] and a[1] <= b[3] and b[1] <= a[3]:
                    errs.append(f"overlap: {a[4]!r} x {b[4]!r}")
        return errs


# ---- word-aware wrapping for the AI answer ---------------------------------
NO_START = set("，。！？、；：）》」』】,.!?;:)")
NO_END = set("（《「『【(")
WORDS = ["今日", "待办", "高铁", "开会", "打卡", "上班", "下班", "午餐", "海鲜", "今天", "之后", "没有", "安排"]


def units(s):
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
    glued, i = [], 0
    while i < len(out):
        if i + 1 < len(out) and len(out[i]) == 1 and (out[i] + out[i + 1][0]) in WORDS:
            glued.append(out[i] + out[i + 1])
            i += 2
        else:
            glued.append(out[i])
            i += 1
    merged, i = [], 0
    while i < len(glued):
        if glued[i][-1] in NO_END and i + 1 < len(glued):
            merged.append(glued[i] + glued[i + 1])
            i += 2
        else:
            merged.append(glued[i])
            i += 1
    return merged


def wrap(face, s, max_w):
    width = lambda t: sum(cjk_adv(face, c) for c in t)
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


# ---- the 12 screens ---------------------------------------------------------
def home(selected, toast=None):
    sc = Screen("home")
    sc.header("NOTE")
    sc.gfx(F9, X0, 46, "15 NOV")
    sc.gfx(F18B, X0, 78, "TODAY")
    for i, (l, c) in enumerate([("CALENDAR", "6"), ("TODO", "14"), ("MENU", None)]):
        sc.menu_row(86 + i * ROW_PITCH, selected == i, l, c)
    if toast:
        sc.hline(FOOT_RULE)
        box = (X0, FOOT_RULE + 3, X1, FOOT_RULE + 3 + 22)
        sc.bar(*box)
        sc.gfx(F9, W // 2, box[1] + (22 + F9.cap - F9.desc) // 2, toast, INK, anchor="c", box=box)
    else:
        sc.footer_hints("3xBOOT today", "3xPWR week")
    return sc


def card(title, when, counter):
    sc = Screen("card")
    sc.header("CALENDAR", counter)
    sc.cjk(FACE24, X0, 46, title)
    sc.gfx(F9, X0, 98, when)
    sc.footer_actions()
    return sc


def menu():
    sc = Screen("menu")
    sc.header("MENU")
    for i, n in enumerate(["Calendar", "Todos", "Notes", "Sync", "Settings"]):
        sc.menu_row(BODY_TOP + i * ROW_PITCH, i == 0, n)
    sc.footer_hints("BOOT next", "PWR open", "hold BOOT back")
    return sc


def list_screen(title, counter, rows):
    sc = Screen("list")
    sc.header(title, counter)
    for i, (num, t, sub) in enumerate(rows):
        sc.list_row(BODY_TOP + i * LIST_PITCH, i == 0, num, t, sub)
    sc.footer_hints("BOOT next", "PWR play", "hold BOOT back")
    return sc


def sync():
    sc = Screen("sync")
    sc.header("SYNC")
    sc.gfx(F12, X0, 58, "all synced")
    sc.small(X0, 70, "nothing waiting")
    sc.footer_hints("hold BOOT back")
    return sc


def settings():
    sc = Screen("settings")
    sc.header("SETTINGS")
    y = BODY_TOP
    for label, value in [("WI-FI", "sunsky-wifi"), ("IP", "192.168.3.180"), ("TOKEN", "78741cd55cfd06f8")]:
        sc.small(X0, y, label)
        if label == "TOKEN":
            sc.small(X1, y, "?t= in the URL", anchor="r")
        sc.gfx(F9, X0, y + 11 + F9.cap, value)
        y += 29
    sc.hline(y + 3)
    for i, (k, v) in enumerate([("HOTSPOT", "off"), ("CARD", "ok")]):
        base = y + 8 + F9.cap + i * 20
        sc.gfx(F9, X0, base, k)
        sc.gfx(F9B, X1, base, v, anchor="r")
    sc.footer_hints("BOOT next Wi-Fi", "PWR hotspot", "hold BOOT back")
    return sc


def ask(body):
    sc = Screen("ask")
    sc.header("ASK", "1/1")
    sc.gfx(F9B, X0, 48, "FROM MEMORY")
    lines = wrap(FACE16, body, X1 - X0)
    assert len(lines) <= 5, lines
    for i, ln in enumerate(lines):
        sc.cjk(FACE16, X0, 58 + i * 20, ln)
    sc.footer_actions()
    return sc


def build():
    todos = [("001", "验证崩溃修复", None), ("002", "重读《红楼梦》", "someday"),
             ("003", "买牛奶", None), ("004", "通知FTN同事召开需求评审会议", None)]
    notes = [("000", "tts", None), ("001", "录音测试", None),
             ("002", "录音测试", None), ("003", "重新录制的语音", None)]
    return [
        ("home", home(0)),
        ("home_menu", home(2)),
        ("card_calendar", card("明天下午开会", "2026-11-15T15:30", "1/6")),
        ("card_next", card("取快递", "2026-11-15", "2/6")),
        ("menu", menu()),
        ("list_todos", list_screen("TODOS", "1/14", todos)),
        ("list_notes", list_screen("NOTES", "1/22", notes)),
        ("sync", sync()),
        ("settings", settings()),
        ("ask_answer", ask("今日待办：17:40乘高铁，15:00开会。需打卡：8:30上班，17:30下班。另需备午餐海鲜。")),
        ("ask_week_answer", ask("今天之后没有安排。")),
        ("too_short", home(2, toast="Hold a little longer")),
    ]


def sheet(screens, path):
    """Same 4x3 layout, size and gray background as the original sheet."""
    xs, ys, P = [8, 262, 516, 770], [8, 279, 549], 246
    out = Image.new("L", (1024, 819), 215)
    d = ImageDraw.Draw(out)
    f = ImageFont.truetype("/System/Library/Fonts/Menlo.ttc", 8)
    for i, (name, sc) in enumerate(screens):
        x, y = xs[i % 4], ys[i // 4]
        out.paste(sc.img.resize((P, P), Image.BILINEAR), (x, y))
        d.text((x + 2, y + P + 4), f"{i + 1}. {name}", font=f, fill=60)
    out.save(path)


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "design", "unified_v2"))
    os.makedirs(os.path.join(out, "screens"), exist_ok=True)
    screens = build()
    bad = 0
    for i, (name, sc) in enumerate(screens, 1):
        for e in sc.check():
            print(f"[{i:02d} {name}] {e}")
            bad += 1
        sc.img.resize((600, 600), Image.NEAREST).save(os.path.join(out, "screens", f"{i:02d}_{name}.png"))
    sheet(screens, os.path.join(out, "sheet_unified.png"))
    print("layout problems:", bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.path.insert(0, HERE)
    sys.exit(main())
