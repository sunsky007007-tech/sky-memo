#!/usr/bin/env python3
"""Measure on-screen text width using the real Adafruit GFX font metrics.

Adafruit font headers store a glyph table with xAdvance per character, plus a
first/last range. Parsing that gives exact pixel widths, so text that overflows
the 200 px panel can be found without flashing and squinting.

Also measures the bitmap CJK font (16 px per hanzi, 8 px per ASCII).

Usage: check_text_width.py [--verbose]
"""
import os
import re
import sys

LIB = os.path.expanduser(
    "~/cursor/tmp-7ba63d50721eb5cb/tmp-bbc83e3ab8cb9c9b/inkmemo/"
    ".pio/libdeps/epaper154/Adafruit GFX Library/Fonts"
)
CJK_HEADER = os.path.expanduser(
    "~/cursor/tmp-7ba63d50721eb5cb/tmp-bbc83e3ab8cb9c9b/inkmemo/include/cjkfont.h"
)
SCREEN_W = 200


def parse_gfx_font(path):
    """Return (first, last, xadvance list) for a GFXfont header."""
    text = open(path).read()
    m_first = re.search(r"\.first\s*=\s*(\d+)", text)
    m_last = re.search(r"\.last\s*=\s*(\d+)", text)
    if not m_first or not m_last:
        return None
    first, last = int(m_first.group(1)), int(m_last.group(1))
    block = text[text.index("glyph"):
                 text.index("};", text.index("glyph"))]
    advances = [int(v) for v in re.findall(r",\s*(\d+),\s*\d+,\s*\d+\s*\}", block)]
    # Each glyph record is {bitmapOffset, width, height, xAdvance, xOffset, yOffset}
    adv = []
    for rec in re.finditer(r"\{\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+),\s*(-?\d+)\s*\}",
                           block):
        adv.append(int(rec.group(4)))
    return first, last, adv


def gfx_width(font, s, extra_space=0):
    if font is None:
        # The built-in 5x7 font advances 6 px per character (Adafruit_GFX.cpp
        # does cursor_x += textsize_x * 6).
        return len(s) * 6
    first, last, adv = font
    total = 0
    for ch in s:
        cp = ord(ch)
        if first <= cp <= last:
            total += adv[cp - first]
        else:
            total += 8
    return total + extra_space


def cjk_width(s):
    """Bitmap font: 16 px for non-ASCII, 8 px for ASCII."""
    total = 0
    for ch in s:
        total += 8 if ord(ch) < 0x80 else 16
    return total


def load_fonts():
    out = {}
    for name in ["FreeSans9pt7b", "FreeSans12pt7b", "FreeSansBold9pt7b",
                 "FreeSansBold12pt7b", "FreeSansBold18pt7b"]:
        p = os.path.join(LIB, name + ".h")
        if os.path.exists(p):
            out[name] = parse_gfx_font(p)
    return out


def main():
    verbose = "--verbose" in sys.argv
    fonts = load_fonts()
    print("font metrics loaded:", ", ".join(sorted(fonts)))
    print()

    # (screen, label, font name or None for default, text, x, right_align)
    cases = [
        ("home", "NOTE", "FreeSansBold9pt7b", "NOTE", 14, False),
        ("home", "TODAY", "FreeSansBold18pt7b", "TODAY", 14, False),
        ("home", "CALENDAR", "FreeSans9pt7b", "CALENDAR", 18, False),
        ("home", "status line", None, "Queued offline", 14, False),

        ("menu", "title", "FreeSans9pt7b", "menu", 14, False),
        ("menu", "row Calendar", "FreeSans9pt7b", "Calendar", 24, False),
        ("menu", "row Settings", "FreeSans9pt7b", "Settings", 24, False),
        ("menu", "hint1", None, "BOOT next  PWR open", 12, False),
        ("menu", "hint2", None, "hold BOOT back", 12, False),

        ("settings", "version", None, "SKY 0.4.0", 12, False),
        ("settings", "ASR line", None, "ASR qwen-audio-3.1-asr-flash", 12, False),
        ("settings", "LLM line", None, "LLM qwen3.7-plus", 12, False),
        ("settings", "hint1", None, "PWR setup portal", 12, False),
        ("settings", "hint2", None, "hold BOOT back", 12, False),

        ("record", "status", None, "Hold BOOT to record", 12, False),
        ("record", "hint", None, "PWR back", 12, False),

        ("list", "hint1", None, "BOOT next  PWR play", 12, False),
        ("list", "hint2", None, "hold BOOT back", 12, False),
        ("list", "empty", "FreeSans9pt7b", "empty", 14, False),

        ("sync", "heading", None, "waiting to upload", 12, False),
        ("sync", "row name", None, "pending001", 18, False),
        ("sync", "row tries", None, "try 3/3", 120, False),
        ("sync", "hint1", None, "BOOT next  PWR play", 12, False),
        ("sync", "all synced", "FreeSans9pt7b", "all synced", 14, False),

        ("item", "SKY", "FreeSansBold9pt7b", "SKY", 14, False),
        ("item", "kind", "FreeSans9pt7b", "CALENDAR", 14, False),
        ("item", "due", None, "due 2026-11-11T15:30", 14, False),
        ("item", "NEXT", "FreeSansBold9pt7b", "NEXT", 14, False),

        ("saved", "saved", "FreeSans12pt7b", "saved", 0, True),
        ("saved", "kind", "FreeSansBold9pt7b", "CALENDAR", 0, True),
        ("saved", "id", "FreeSansBold12pt7b", "#004", 0, True),

        ("stage", "stage word", "FreeSansBold12pt7b", "TRANSCRIBING", 0, True),
        ("stage", "stage word2", "FreeSansBold12pt7b", "ORGANIZING", 0, True),
    ]

    problems = 0
    print(f"{'screen':10} {'element':12} {'font':20} {'width':>6} {'right':>6}  text")
    print("-" * 100)
    for screen, label, font, text, x, centered in cases:
        w = gfx_width(fonts.get(font), text) if font else gfx_width(None, text)
        if centered:
            left = (SCREEN_W - w) // 2
        else:
            left = x
        right = left + w
        flag = ""
        if right > SCREEN_W:
            flag = "  <-- CLIPPED"
            problems += 1
        elif right > SCREEN_W - 4:
            flag = "  <-- tight"
        print(f"{screen:10} {label:12} {(font or 'default'):20} {w:6} {right:6}  {text}{flag}")

    # CJK wrapping: the card and saved screens take as much as fits per line and
    # continue on the next. Verify each full title fits within two lines at the
    # given budget, which is what the firmware actually does.
    print()
    print("two-line wrapping (budget per line):")
    wrap_cases = [
        ("list", "short title", "预定明天会议室", 144),
        ("list", "long title", "明天下午三点开会讨论预算", 144),
        ("item", "medium title", "明天下午三点开会", 176),
        ("item", "long title", "明天下午三点开会讨论预算", 176),
        ("saved", "long title", "明天下午三点开会讨论预算", 176),
        ("saved", "very long", "明天下午三点开会讨论预算并确认参会人员名单", 176),
    ]
    for screen, label, text, budget in wrap_cases:
        per_line = budget // 16          # hanzi are 16 px
        need = (len(text) + per_line - 1) // per_line
        fits = need <= 2
        if not fits:
            problems += 1
        print(f"{screen:10} {label:14} {len(text):2} chars, {per_line} per line "
              f"-> {need} line(s)  {'ok' if fits else 'NEEDS 3+ LINES'}")

    print()
    print(f"{problems} clipping problem(s)")
    return 0 if problems == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
