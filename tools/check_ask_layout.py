#!/usr/bin/env python3
"""Check the two ASK layouts against the 200x200 panel.

uiAsk has two shapes and both have to fit:
  working  wordmark + ASK, one 12pt stage word, three-segment bar at y=150..162
  answer   wordmark + "n/total", FROM MEMORY caption, four 16px lines, NEXT/BACK

The answer layout is the dangerous one: four lines at an 18 px pitch starting at
y=70 end at 70 + 3*18 + 16 = 140 for the ink, and the footer rule is at 156, so
the margin is 16 px. If the line count or the pitch is ever raised, this catches
it before it is flashed and found on the glass.
"""
import sys

W = H = 200

# Geometry mirrored from ui.cpp.
HEADER_BASELINE = 30
RULE_Y = 42
BODY_TOP = 70          # top of the first 16 px cell
CELL_H = 16            # kCjkCellH
LINE_H = CELL_H + 2    # 18 px pitch
MAX_LINES = 4
CAPTION_BASELINE = 62
FOOTER_RULE = 156
FOOTER_BASELINE = 176
BAR_Y = 150
BAR_H = 12

# uiAsk wraps at textW = EPD_W - 2*14 = 172 px, and a hanzi cell is 16 px, so
# 10 cells per line. ASCII is narrower but the CJK cell width is what the wrap
# code measures, so 10 is the guaranteed count.
CELLS_PER_LINE = 172 // 16
CELLS_PER_PAGE = CELLS_PER_LINE * MAX_LINES


def check_working():
    problems = 0
    bar_bottom = BAR_Y + BAR_H
    if bar_bottom > H - 2:
        print(f"  working: bar bottom {bar_bottom} exceeds panel")
        problems += 1
    # The 12pt stage word is centred by baseline at y=100; the font's ascent plus
    # descent is about 18 px, so its ink band is roughly 84..104.
    if BAR_Y - 104 < 10:
        print(f"  working: stage word too close to the bar ({BAR_Y - 104}px)")
        problems += 1
    # ASK sits right-aligned on the header baseline, the wordmark left. Both are
    # 9pt bold; the rule is at 42 so the text must clear it.
    if RULE_Y - HEADER_BASELINE < 8:
        print("  working: header text collides with the rule")
        problems += 1
    print(f"{'working screen':34} bar {BAR_Y}..{bar_bottom}  "
          f"{'ok' if problems == 0 else str(problems) + ' problem(s)'}")
    return problems


def check_answer():
    problems = 0

    # Caption baseline, then the first body line. The caption is 9pt (~12 px tall),
    # so its ink ends near 62 and the first cell starts at 70.
    if BODY_TOP - CAPTION_BASELINE < 6:
        print(f"  answer: caption to body gap only "
              f"{BODY_TOP - CAPTION_BASELINE}px")
        problems += 1

    # Last line's ink bottom.
    last_top = BODY_TOP + (MAX_LINES - 1) * LINE_H
    ink_bottom = last_top + CELL_H
    margin = FOOTER_RULE - ink_bottom
    if margin < 0:
        print(f"  answer: body overruns the footer rule by {-margin}px")
        problems += 1
    elif margin < 8:
        print(f"  answer: only {margin}px between body and footer rule")

    if FOOTER_BASELINE > H - 2:
        print(f"  answer: footer baseline {FOOTER_BASELINE} past the panel")
        problems += 1

    print(f"{'answer screen':34} body {BODY_TOP}..{ink_bottom}  "
          f"rule {FOOTER_RULE}  margin {margin}px  "
          f"{'ok' if problems == 0 else str(problems) + ' problem(s)'}")
    return problems


def check_paging():
    """The page count has to match what the reader can actually see."""
    print(f"\npaging: {CELLS_PER_LINE} cells/line x {MAX_LINES} lines "
          f"= {CELLS_PER_PAGE} cells per page")
    # A 4-sentence answer of roughly 30 hanzi each is the length the prompt asks
    # for. Report how many pages that becomes, so an over-long prompt is visible.
    for cells in (60, 120, 240):
        pages = (cells + CELLS_PER_PAGE - 1) // CELLS_PER_PAGE
        print(f"  {cells:3} cells -> {pages} page(s)")
    return 0


def main():
    total = 0
    total += check_working()
    total += check_answer()
    check_paging()
    print("\n" + ("ask layout ok" if total == 0
                  else f"{total} problem(s) -- adjust uiAsk"))
    return 0 if total == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
