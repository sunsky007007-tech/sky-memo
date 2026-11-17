#!/usr/bin/env python3
"""Check the notes list layout for vertical overlaps.

The list draws two lines per note (title on a 16 px glyph cell, due date
beneath), so a too-small row pitch makes a date collide with the next title.
This computes the actual pixel bands and reports any collision, which is faster
than flashing and squinting at a 200 px screen.
"""
import sys

H = 200
ROWS = 4
ROW_PITCH = 34
FIRST_ROW_Y = 32
GLYPH_H = 16
SMALL_FONT_H = 8      # FreeSans9pt7b is roughly 8 px of ink
DATE_OFFSET = 17      # from row top
HINT_1_Y = 178
HINT_2_Y = 190
HEADER_RULE_Y = 28


def bands():
    out = []
    for i in range(ROWS):
        y = FIRST_ROW_Y + i * ROW_PITCH
        out.append((f"row{i+1} title", y, y + GLYPH_H - 1))
        out.append((f"row{i+1} date ", y + DATE_OFFSET, y + DATE_OFFSET + SMALL_FONT_H - 1))
    out.append(("hints line 1", HINT_1_Y - SMALL_FONT_H, HINT_1_Y - 1))
    out.append(("hints line 2", HINT_2_Y - SMALL_FONT_H, HINT_2_Y - 1))
    return out


def main():
    b = bands()
    problems = 0

    print(f"{'element':14} {'top':>4} {'bottom':>6}")
    print("-" * 28)
    for name, top, bot in b:
        print(f"{name:14} {top:4} {bot:6}")

    print("\noverlaps:")
    for i in range(len(b)):
        for j in range(i + 1, len(b)):
            n1, t1, b1 = b[i]
            n2, t2, b2 = b[j]
            if t1 <= b2 and t2 <= b1:
                print(f"  {n1} [{t1},{b1}] overlaps {n2} [{t2},{b2}]")
                problems += 1
    if problems == 0:
        print("  none")

    print("\nbounds:")
    if b[0][1] < HEADER_RULE_Y + 1:
        print(f"  first row starts at {b[0][1]}, above the header rule at {HEADER_RULE_Y}")
        problems += 1
    last = max(x[2] for x in b)
    if last >= H:
        print(f"  content reaches {last}, past the {H} px screen")
        problems += 1
    if problems == 0:
        print(f"  all content fits between {HEADER_RULE_Y + 1} and {H}")

    print("\n" + ("layout ok" if problems == 0 else f"{problems} layout problem(s)"))
    return 0 if problems == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
