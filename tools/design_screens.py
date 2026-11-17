#!/usr/bin/env python3
"""Redesigned UI mockups for the 200x200 e-paper screen (12 screens).

Every screen is laid out on a fixed grid (all numbers below are in device
pixels, 200x200) and rendered at 4x for the preview. While drawing, each text
box is recorded; after a screen is finished we assert that

  * no two text boxes overlap,
  * every text box stays inside the safe area (>= 6 px from the edge),
  * every text box sits inside its container (button / row / pill).

so "text overlaps" or "text is clipped" fails the script instead of showing up
on the device.

Output (default ./design/):
  screens/NN_name.png   one screen each, 800x800
  sheet.png             the 4x3 overview sheet
"""
import os
import sys

from PIL import Image, ImageDraw, ImageFont

S = 4                     # preview scale
W = H = 200               # device resolution
M = 12                    # left / right margin
SAFE = 6                  # nothing may come closer than this to the edge
INK, PAPER, GREY = 0, 255, 85

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "design")

HEL = "/System/Library/Fonts/HelveticaNeue.ttc"
MENLO = "/System/Library/Fonts/Menlo.ttc"
CJK = "/System/Library/Fonts/Hiragino Sans GB.ttc"

_cache = {}


def font(kind, size):
    key = (kind, size)
    if key not in _cache:
        path, idx = {
            "b": (HEL, 1),     # bold latin
            "m": (HEL, 10),    # medium latin
            "r": (HEL, 0),     # regular latin
            "mono": (MENLO, 0),
            "monob": (MENLO, 1),
            "cjk": (CJK, 0),
        }[kind]
        _cache[key] = ImageFont.truetype(path, int(round(size * S)), index=idx)
    return _cache[key]


def is_cjk(ch):
    return ord(ch) >= 0x2E80


class Screen:
    def __init__(self, name):
        self.name = name
        self.img = Image.new("L", (W * S, H * S), PAPER)
        self.d = ImageDraw.Draw(self.img)
        self.texts = []          # (x0, y0, x1, y1, label, container)

    # ---- primitives ------------------------------------------------------
    def rect(self, x0, y0, x1, y1, fill=None, outline=None, r=0, width=1):
        box = [x0 * S, y0 * S, x1 * S - 1, y1 * S - 1]
        if r:
            self.d.rounded_rectangle(box, r * S, fill=fill, outline=outline, width=width * S)
        else:
            self.d.rectangle(box, fill=fill, outline=outline, width=width * S)

    def hline(self, y, x0=M, x1=W - M, w=1, color=INK):
        self.rect(x0, y, x1, y + w, fill=color)

    def _run_font(self, ch, kind, size):
        if is_cjk(ch):
            return font("cjk", size)
        return font(kind, size)

    def text_width(self, s, kind="r", size=12):
        w = 0.0
        for ch in s:
            w += self._run_font(ch, kind, size).getlength(ch) / S
        return w

    def text(self, x, y, s, kind="r", size=12, fill=INK, anchor="l", box=None,
             bold_cjk=False, track=False):
        """Draw `s` with its *top of line box* at y. Mixed CJK/latin supported.

        anchor: l / r / c relative to x. box = container (x0,y0,x1,y1) the
        text must stay inside. Returns the width actually used.
        """
        w = self.text_width(s, kind, size)
        if anchor == "r":
            x = x - w
        elif anchor == "c":
            x = x - w / 2
        cx = x
        top = H
        bottom = 0
        for ch in s:
            f = self._run_font(ch, kind, size)
            # baseline-align: use ascent of the latin font so mixed runs sit
            # on one line
            asc = f.getmetrics()[0]
            py = y * S + (font(kind if not is_cjk(ch) else "cjk", size).getmetrics()[0] - asc) * 0
            kw = {}
            if bold_cjk and is_cjk(ch):
                kw["stroke_width"] = 1
                kw["stroke_fill"] = fill
            self.d.text((cx * S, py), ch, font=f, fill=fill, **kw)
            bb = self.d.textbbox((cx * S, py), ch, font=f, stroke_width=kw.get('stroke_width', 0))
            top = min(top, bb[1] / S)
            bottom = max(bottom, bb[3] / S)
            cx += f.getlength(ch) / S
        self.texts.append((x, top, cx, bottom, s, box))
        return w

    # ---- composite widgets ----------------------------------------------
    def wifi(self, cx, cy, color=INK):
        """Three arcs + dot, anchored at its bottom point (cx, cy)."""
        for r in (4, 8, 12):
            bb = [(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S]
            self.d.arc(bb, 225, 315, fill=color, width=int(1.6 * S))
        self.d.ellipse([(cx - 1.6) * S, (cy - 1.6) * S, (cx + 1.6) * S, (cy + 1.6) * S], fill=color)

    def battery(self, x, y, level=0.8, color=INK):
        w, h = 22, 11
        self.rect(x, y, x + w, y + h, outline=color, r=2, width=1)
        self.rect(x + w, y + 3, x + w + 2, y + h - 3, fill=color)
        inner = int((w - 4) * level)
        self.rect(x + 2, y + 2, x + 2 + inner, y + h - 2, fill=color)

    def header(self, title, right=None, status=True):
        """Title left, then either page counter or wifi+battery on the right."""
        self.text(M, 9, title, "b", 15)
        if status:
            self.wifi(W - M - 36, 22)
            self.battery(W - M - 24, 11)
        elif right:
            self.text(W - M, 11, right, "m", 13, anchor="r")
        self.hline(32, w=1)

    def hints(self, lines, y=None):
        """Footer key hints: 1-2 lines of small mono text."""
        n = len(lines)
        y0 = y if y is not None else H - SAFE - 4 - n * 11 - 2
        for i, ln in enumerate(lines):
            self.text(M, y0 + i * 11, ln, "mono", 8.5, fill=GREY)

    def button_bar(self, left="NEXT", right="BACK", y=162, h=26):
        """Two equal buttons: primary (filled) + secondary (outline)."""
        gap = 8
        bw = (W - 2 * M - gap) // 2
        a = (M, y, M + bw, y + h)
        b = (M + bw + gap, y, W - M, y + h)
        self.rect(*a, fill=INK, r=6)
        self.rect(*b, outline=INK, r=6, width=2)
        self.text((a[0] + a[2]) / 2, y + 6, left, "b", 13, fill=PAPER, anchor="c", box=a)
        self.text((b[0] + b[2]) / 2, y + 6, right, "b", 13, anchor="c", box=b)

    def row(self, y, h, selected, left, right=None, size=14):
        box = (M, y, W - M, y + h)
        if selected:
            self.rect(*box, fill=INK, r=6)
        else:
            self.rect(*box, outline=INK, r=6, width=1)
        col = PAPER if selected else INK
        ty = y + (h - size) / 2 - 2.5
        self.text(M + 10, ty, left, "m", size, fill=col, box=box)
        if right is not None:
            self.text(W - M - 10, ty, right, "b", size, fill=col, anchor="r", box=box)

    # ---- checks ----------------------------------------------------------
    def check(self):
        errs = []
        T = self.texts
        for i, a in enumerate(T):
            if a[0] < SAFE or a[2] > W - SAFE or a[1] < 4 or a[3] > H - 4:
                errs.append(f"out of safe area: {a[4]!r} {tuple(round(v,1) for v in a[:4])}")
            c = a[5]
            if c and (a[0] < c[0] + 3 or a[2] > c[2] - 3 or a[1] < c[1] + 1 or a[3] > c[3] - 1):
                errs.append(f"outside its container: {a[4]!r}")
            for b in T[i + 1:]:
                if a[0] < b[2] and b[0] < a[2] and a[1] < b[3] and b[1] < a[3]:
                    errs.append(f"overlap: {a[4]!r} x {b[4]!r}")
        return errs


def fit(sc, s, kind, size, max_w):
    """Truncate with an ellipsis so the text never exceeds max_w."""
    if sc.text_width(s, kind, size) <= max_w:
        return s
    while s and sc.text_width(s + "…", kind, size) > max_w:
        s = s[:-1]
    return s + "…"


KINSOKU_NO_START = set("，。！？、；：）》」』】,.!?;:)%")
KINSOKU_NO_END = set("（《「『【(")


def tokens(s):
    """Atomic units for wrapping: a CJK char, or a run like 17:40 / 8:30."""
    out, cur = [], ""
    for ch in s:
        if is_cjk(ch) and ch not in KINSOKU_NO_START and ch not in KINSOKU_NO_END and not (0x3000 <= ord(ch) <= 0x303F or 0xFF00 <= ord(ch) <= 0xFFEF):
            if cur:
                out.append(cur)
                cur = ""
            out.append(ch)
        elif ch in KINSOKU_NO_START and out and not cur:
            out[-1] += ch          # punctuation sticks to the previous unit
        elif ch in KINSOKU_NO_START and cur:
            cur += ch
        elif is_cjk(ch):           # opening brackets / full-width marks
            if cur:
                out.append(cur)
                cur = ""
            out.append(ch)
        else:
            cur += ch
    if cur:
        out.append(cur)
    # opening brackets stick to the next unit
    merged, i = [], 0
    while i < len(out):
        if out[i][-1] in KINSOKU_NO_END and i + 1 < len(out):
            merged.append(out[i] + out[i + 1])
            i += 2
        else:
            merged.append(out[i])
            i += 1
    return merged


def wrap(sc, s, kind, size, max_w):
    lines, cur = [], ""
    for t in tokens(s):
        if cur and sc.text_width(cur + t, kind, size) > max_w:
            lines.append(cur)
            cur = t
        else:
            cur += t
    if cur:
        lines.append(cur)
    return lines


# ---------------------------------------------------------------------------
# screens
# ---------------------------------------------------------------------------
def home(selected, toast=None):
    sc = Screen("home")
    sc.header("NOTE")
    sc.text(M, 40, "15 NOV", "m", 13)
    sc.text(M - 1, 50, "TODAY", "b", 38)
    # three list rows, 22 px high, 3 px apart
    items = [("CALENDAR", "6"), ("TODO", "14"), ("MENU", None)]
    y = 98
    for i, (l, r) in enumerate(items):
        sc.row(y + i * 25, 22, selected == i, l, r, size=13)
    if toast:
        bar = (M, 178, W - M, 194)
        sc.rect(*bar, fill=INK, r=5)
        sc.text(W / 2, 180, toast, "b", 10, fill=PAPER, anchor="c", box=bar)
    else:
        sc.text(M, 181, "2×BOOT today", "mono", 8.5, fill=GREY)
        sc.text(W - M, 181, "2×PWR week", "mono", 8.5, fill=GREY, anchor="r")
    return sc


def card(title_txt, when, idx, tag=None):
    sc = Screen("card")
    sc.header("CALENDAR", f"{idx}/6", status=False)
    # content block, vertically balanced between header and buttons
    sc.text(M, 56, title_txt, "cjk", 24, box=None, bold_cjk=True)
    sc.hline(96, x0=M, x1=M + 24, w=3)
    date, _, clock = when.partition("T")
    sc.text(M, 108, date, "mono", 13)
    if clock:
        # time as an outlined pill
        pill = (M, 128, M + 64, 128 + 24)
        sc.rect(*pill, outline=INK, r=12, width=2)
        sc.text((pill[0] + pill[2]) / 2, 131, clock, "monob", 13, anchor="c", box=pill)
    else:
        pill = (M, 128, M + 64, 128 + 24)
        sc.rect(*pill, fill=INK, r=12)
        sc.text((pill[0] + pill[2]) / 2, 133, "ALL DAY", "b", 9.5, fill=PAPER, anchor="c", box=pill)
    sc.button_bar()
    return sc


def menu():
    sc = Screen("menu")
    sc.header("MENU")
    names = ["Calendar", "Todos", "Notes", "Sync", "Settings"]
    for i, n in enumerate(names):
        sc.row(38 + i * 24, 21, i == 0, n, size=13)
    sc.hints(["BOOT next · PWR open", "hold BOOT back"])
    return sc


def list_page(title, total, rows, selected=0):
    sc = Screen("list")
    sc.header(title, f"1/{total}", status=False)
    y0, rh, pitch = 38, 28, 30
    for i, (num, txt, sub) in enumerate(rows):
        y = y0 + i * pitch
        box = (M, y, W - M, y + rh)
        sel = i == selected
        if sel:
            sc.rect(*box, fill=INK, r=6)
        col = PAPER if sel else INK
        sub_col = PAPER if sel else GREY
        sc.text(M + 6, y + (rh - 8) / 2 - 1, num, "mono", 8, fill=sub_col, box=box)
        tx = M + 6 + 25
        maxw = W - M - 6 - tx
        tag_w = (sc.text_width(sub, "b", 7) + 7) if sub else 0
        t = fit(sc, txt, "cjk", 14, maxw - (tag_w + 2 if sub else 0))
        sc.text(tx, y + 5, t, "cjk", 14, fill=col, box=box)
        if sub:
            # small tag on the right of the title, never under it
            x1 = W - M - 6
            tag = (x1 - tag_w, y + 8, x1, y + 20)
            sc.rect(*tag, outline=col, r=6, width=1)
            sc.text((tag[0] + tag[2]) / 2, y + 9.5, sub, "b", 7, fill=col, anchor="c", box=tag)
        if not sel:
            sc.hline(y + rh + 1, x0=M + 6, x1=W - M - 6, w=1, color=200)
    sc.hints(["BOOT next · PWR play", "hold BOOT back"])
    return sc


def sync():
    sc = Screen("sync")
    sc.header("SYNC")
    cx, cy, r = W // 2, 80, 26
    sc.d.ellipse([(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S], outline=INK, width=3 * S)
    pts = [(cx - 11, cy + 1), (cx - 3, cy + 9), (cx + 12, cy - 9)]
    sc.d.line([(x * S, y * S) for x, y in pts], fill=INK, width=int(3.5 * S), joint="curve")
    sc.text(W / 2, 120, "All synced", "b", 18, anchor="c")
    sc.text(W / 2, 144, "nothing waiting", "m", 10.5, fill=GREY, anchor="c")
    sc.hints(["hold BOOT back"])
    return sc


def settings():
    sc = Screen("settings")
    sc.header("SETTINGS")
    # key/value rows, 15 px pitch
    kv = [("Wi-Fi", "sunsky-wifi", "m"),
          ("IP", "192.168.3.180", "mono"),
          ("Token", "78741cd55cfd06f8", "mono")]
    y = 39
    for k, v, kind in kv:
        sc.text(M, y, k, "m", 10, fill=GREY)
        sc.text(W - M, y - (0 if kind != "mono" else 0), v, kind, 10 if kind == "m" else 9.5, anchor="r")
        y += 15
    sc.text(M, y, "add ?t=token to the URL", "mono", 8, fill=GREY)
    sc.hline(98, w=1)

    # status rows with pills
    def pill_row(y, label, val, on):
        sc.text(M, y + 4, label, "m", 10.5)
        pill = (W - M - 38, y, W - M, y + 18)
        if on:
            sc.rect(*pill, fill=INK, r=9)
        else:
            sc.rect(*pill, outline=INK, r=9, width=2)
        sc.text((pill[0] + pill[2]) / 2, y + 3.5, val, "b", 9.5, fill=PAPER if on else INK, anchor="c", box=pill)

    pill_row(106, "HOTSPOT", "off", False)
    pill_row(130, "CARD", "ok", True)
    sc.hline(154, w=1)
    sc.hints(["PWR hotspot · BOOT next Wi-Fi", "hold BOOT back"])
    return sc


def ask(body, label="FROM MEMORY"):
    sc = Screen("ask")
    sc.header("ASK", "1/1", status=False)
    chip_w = sc.text_width(label, "b", 9) + 14
    chip = (M, 40, M + chip_w, 56)
    sc.rect(*chip, fill=INK, r=8)
    sc.text(M + 7, 43, label, "b", 9, fill=PAPER, box=chip)
    lines = wrap(sc, body, "cjk", 14, W - 2 * M)
    assert len(lines) <= 5, f"answer needs {len(lines)} lines, paginate it"
    for i, ln in enumerate(lines):
        sc.text(M, 64 + i * 19, ln, "cjk", 14)
    sc.button_bar()
    return sc


def build():
    rows_todo = [("001", "验证崩溃修复", None),
                 ("002", "重读《红楼梦》", "someday"),
                 ("003", "买牛奶", None),
                 ("004", "通知FTN同事召开需求评审会议", None)]
    rows_note = [("000", "tts", None), ("001", "录音测试", None),
                 ("002", "录音测试", None), ("003", "重新录制的语音", None)]
    return [
        ("home", home(0)),
        ("home_menu", home(2)),
        ("card_calendar", card("明天下午开会", "2026-11-15T15:30", "1")),
        ("card_next", card("取快递", "2026-11-15", "2")),
        ("menu", menu()),
        ("list_todos", list_page("TODOS", 14, rows_todo)),
        ("list_notes", list_page("NOTES", 22, rows_note)),
        ("sync", sync()),
        ("settings", settings()),
        ("ask_answer", ask("今日待办：17:40乘高铁，15:00开会。需打卡：8:30上班，17:30下班。另需备午餐海鲜。")),
        ("ask_week_answer", ask("今天之后没有安排。")),
        ("too_short", home(2, toast="Too short · hold a little longer")),
    ]


def frame(sc):
    """Add a device-like bezel around a screen for the sheet."""
    pad = 10 * S
    out = Image.new("L", (sc.img.width + 2 * pad, sc.img.height + 2 * pad), 215)
    ImageDraw.Draw(out).rectangle([pad - 3, pad - 3, pad + sc.img.width + 2, pad + sc.img.height + 2], outline=60, width=3)
    out.paste(sc.img, (pad, pad))
    return out


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else OUT)
    os.makedirs(os.path.join(out, "screens"), exist_ok=True)
    screens = build()
    bad = 0
    for i, (name, sc) in enumerate(screens, 1):
        for e in sc.check():
            print(f"[{i:02d} {name}] {e}")
            bad += 1
        sc.img.save(os.path.join(out, "screens", f"{i:02d}_{name}.png"))
    print("layout problems:", bad)

    cols, rows = 4, 3
    cell = frame(screens[0][1]).size[0]
    label_h = 14 * S
    sheet = Image.new("L", (cols * cell, rows * (cell + label_h)), 215)
    d = ImageDraw.Draw(sheet)
    lf = ImageFont.truetype(MENLO, 9 * S)
    for i, (name, sc) in enumerate(screens):
        c, r = i % cols, i // cols
        x, y = c * cell, r * (cell + label_h)
        sheet.paste(frame(sc), (x, y))
        d.text((x + 10 * S, y + cell - 4 * S), f"{i + 1}. {name}", font=lf, fill=60)
    sheet = sheet.resize((sheet.width // 2, sheet.height // 2), Image.LANCZOS)
    sheet.save(os.path.join(out, "sheet.png"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
