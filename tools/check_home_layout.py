#!/usr/bin/env python3
"""Check the home screen layout for vertical overlaps.

The home screen carries three selectable rows (TASKS, TODOS, MENU) below a
TODAY heading. There is no footer gesture line. Each row draws a highlight box
slightly taller than its text, so the boxes can collide even when the baselines
look fine. This computes the actual bands (keep in sync with src/ui.cpp).
"""
import sys

H = 200

# Header band, from ui.cpp: brand "SKY" in FreeSansBold9pt7b at baseline 28,
# Wi-Fi right-aligned, battery beside it.
HEADER_BASELINE = 28
HEADER_ASCENT = 11
WIFI_RIGHT = 150
WIFI_W = 26
WIFI_H = 24
WIFI_Y = 3
BATTERY_X = 158
BATTERY_W = 26
BATTERY_Y = 14
BATTERY_H = 12

# From ui.cpp Home: const int rowY[3] = {124, 154, 184}; rowH = 26;
# fillRoundRect(..., y - 16, ..., rowH, ...)
ROW_Y = [124, 154, 184]
BOX_UP = 16
BOX_DOWN = 10  # rowH 26 → bottom = baseline - 16 + 26
TEXT_ASCENT = 9  # FreeSansBold9pt7b ink above the baseline
STATUS_Y = 196   # unused on Home (no footer); kept for script compatibility
HEADER_RULE = 96
TITLE_BASELINE = 86
TITLE_ASCENT = 18


def check_header():
    """Confirms the header items do not collide.

    The Wi-Fi icon is right-anchored to 150 and the battery starts at 158, so
    there is an 8 px gap by construction; the check exists so a future tweak to
    either position cannot silently overlap them. The icon also has to clear the
    NOTE text, which is why the left edge is computed rather than assumed.
    """
    problems = 0
    note_right = 14 + 4 * 8          # "NOTE" at 18 px bold, roughly 8 px per cap
    icon_left = WIFI_RIGHT - WIFI_W
    icon_right = WIFI_RIGHT
    bat_right = BATTERY_X + BATTERY_W + 2   # +2 for the terminal nub

    print("header:")
    print(f"  NOTE text      x 14..{note_right}")
    print(f"  wifi icon      x {icon_left}..{icon_right}  y {WIFI_Y}..{WIFI_Y + WIFI_H - 1}")
    print(f"  battery        x {BATTERY_X}..{bat_right}  y {BATTERY_Y}..{BATTERY_Y + BATTERY_H - 1}")

    if icon_left <= note_right:
        print(f"  OVERLAP: icon starts at {icon_left}, NOTE reaches {note_right}")
        problems += 1
    if icon_right >= BATTERY_X:
        print(f"  OVERLAP: icon ends at {icon_right}, battery starts {BATTERY_X}")
        problems += 1
    if bat_right > H:                 # H reused as the panel width (square panel)
        print(f"  OVERFLOW: battery nub at {bat_right} past {H}")
        problems += 1
    if WIFI_Y + WIFI_H > HEADER_BASELINE + 4:
        print("  ICON TALL: extends below the header band")
        problems += 1
    if problems == 0:
        print("  no collisions, all inside the panel")
    return problems


def bands():
    out = []
    out.append(("TODAY title", TITLE_BASELINE - TITLE_ASCENT, TITLE_BASELINE))
    out.append(("rule", HEADER_RULE, HEADER_RULE))
    for i, y in enumerate(ROW_Y):
        # The highlight box, which is the tallest part of the row.
        out.append((f"row{i} box", y + BOX_UP - 22, y + BOX_UP - 1))
        out.append((f"row{i} text", y - TEXT_ASCENT, y))
    out.append(("status", STATUS_Y - 7, STATUS_Y))
    return out

def main():
    problems = check_header()
    print()
    b = bands()

    print(f"{'element':14} {'top':>4} {'bottom':>6}")
    print("-" * 28)
    for name, top, bot in b:
        print(f"{name:14} {top:4} {bot:6}")

    print("\noverlaps:")
    # Only compare distinct rows and the status line; the box and text of the
    # same row are expected to overlap.
    def row_of(name):
        return name.split()[0]

    for i in range(len(b)):
        for j in range(i + 1, len(b)):
            n1, t1, b1 = b[i]
            n2, t2, b2 = b[j]
            if row_of(n1) == row_of(n2):
                continue
            if t1 <= b2 and t2 <= b1:
                print(f"  {n1} [{t1},{b1}] overlaps {n2} [{t2},{b2}]")
                problems += 1
    if problems == 0:
        print("  none")

    print("\nbounds:")
    if min(x[1] for x in b) < 0:
        print("  something starts above the screen")
        problems += 1
    low = max(x[2] for x in b)
    if low >= H:
        print(f"  content reaches {low}, past {H}")
        problems += 1
    if problems == 0:
        print(f"  all content fits within 0..{H - 1}")

    print("\n" + ("home layout ok" if problems == 0 else f"{problems} problem(s)"))
    return 0 if problems == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
