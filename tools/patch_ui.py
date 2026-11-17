#!/usr/bin/env python3
"""Replace uiDraw in src/ui.cpp with the four-box version.

Kept as a script because the function is ~5k of dense drawing code and doing it
with a text replace would be error-prone.
"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
PATH = os.path.join(HERE, "..", "src", "ui.cpp")

NEW = r'''
void uiDraw(GFXcanvas1 &c, Page page, int menuIndex, const char *status) {
    c.fillScreen(1);
    c.setTextWrap(false);
    c.setFont(NULL);
    c.setTextColor(0);
    c.setTextSize(1);

    if (page == Page::Home) {
        c.setFont(&FreeSansBold9pt7b);
        c.setCursor(14, 28);
        c.print("NOTE");
        drawBattery(c, 158, 14, batteryBars());

        char date[12] = "";
        c.setFont(&FreeSans9pt7b);
        if (readDate(date, sizeof(date))) {
            c.setCursor(14, 58);
            c.print(date);
        }
        c.setFont(&FreeSansBold18pt7b);
        c.setCursor(14, 96);
        c.print("TODAY");
        c.drawFastHLine(14, 110, 172, 0);

        // Upcoming commitments and open todos. Notes are reference material and
        // are not counted; see todayCount for the exact rule.
        c.setFont(&FreeSans9pt7b);
        c.setCursor(14, 142);
        c.print("CALENDAR");
        char num[8];
        snprintf(num, sizeof(num), "%d", todayCount("calendar"));
        printRight(c, 186, 142, num);
        c.setCursor(14, 172);
        c.print("TODO");
        snprintf(num, sizeof(num), "%d", todayCount("todo"));
        printRight(c, 186, 172, num);
        if (status && status[0]) {
            c.setFont(NULL);
            c.setCursor(14, 192);
            c.print(status);
        }
        return;
    }

    if (page == Page::Menu) {
        c.setFont(&FreeSans9pt7b);
        c.setCursor(14, 24);
        c.print("menu");
        for (int i = 0; i < kMenuCount; i++) {
            int y = 34 + i * 40;
            if (i == menuIndex) {
                c.fillRoundRect(12, y, 176, 34, 6, 0);
                c.setTextColor(1);
            } else {
                c.drawRoundRect(12, y, 176, 34, 6, 0);
                c.setTextColor(0);
            }
            c.setCursor(24, y + 23);
            c.print(menuName(i));
        }
        c.setTextColor(0);
        return;
    }

    if (page == Page::Settings) {
        header(c, "SETTINGS");
        c.setCursor(12, 44);
        c.print(kDeviceName);
        c.print(" ");
        c.print(kVersion);
        c.setCursor(12, 64);
        c.print(sdReady() ? "SD ok" : "SD missing");
        c.setCursor(12, 84);
        c.print(netOnline() ? "cloud ready" : "no uplink");
        c.setCursor(12, 104);
        c.print(status ? status : "");
        c.setCursor(12, 130);
        c.print("ASR ");
        c.print(kAsrModel);
        c.setCursor(12, 146);
        c.print("LLM ");
        c.print(kLlmModel);
        c.setCursor(12, 168);
        c.print("Portal on BOOT");
        c.setCursor(12, 186);
        c.print("PWR back");
        return;
    }

    if (page == Page::Record) {
        header(c, "RECORD");
        c.setCursor(12, 50);
        c.print(status && status[0] ? status : "Hold BOOT to record");
        c.setCursor(12, 74);
        c.print(sdReady() ? "Card ready" : "No SD card");
        c.setCursor(12, 186);
        c.print("PWR back");
        return;
    }

    // List is drawn by uiList, which needs the box and scroll position.
    header(c, "NOTE");
}

// One box's contents. Rows are numbered from 1 within the box, so #001 is the
// first calendar entry rather than the first note ever recorded.
void uiList(GFXcanvas1 &c, Kind kind, int selected, int scroll, int total) {
    header(c, kindLabel(kind));

    if (total == 0) {
        c.setFont(&FreeSans9pt7b);
        c.setCursor(14, 60);
        c.print("empty");
        c.setCursor(12, 166);
        c.print("PWR back");
        return;
    }

    const int rows = 5;
    for (int i = 0; i < rows; i++) {
        int idx = scroll + i;
        if (idx >= total) break;
        const MemoItem *m = memoAt(kind, idx);
        if (!m) break;

        // 19 px per row: 16 px glyph cell plus a little air.
        int rowY = 34 + i * 25;

        cjkDrawText(c, 6, rowY, idx == selected ? ">" : " ");

        char id[8];
        snprintf(id, sizeof(id), "#%03d", idx + 1);
        cjkDrawText(c, 16, rowY, id);

        // Second line carries the title, and the due date when there is one.
        char clipped[80];
        cjkEllipsize(m->title, clipped, sizeof(clipped), 148);
        cjkDrawText(c, 52, rowY, clipped);

        if (m->due[0]) {
            // Show just the date part; the time is only useful once opened.
            char d[16];
            snprintf(d, sizeof(d), "%s", m->due);
            c.setFont(NULL);
            c.setCursor(52, rowY + 20);
            c.print(d);
        } else if (m->someday) {
            c.setFont(NULL);
            c.setCursor(52, rowY + 20);
            c.print("someday");
        }
    }

    // Position indicator, useful once a box has more than one screen.
    c.setFont(NULL);
    char pos[16];
    snprintf(pos, sizeof(pos), "%d/%d", selected + 1, total);
    printRight(c, 186, 22, pos);

    c.setCursor(12, 176);
    c.print("BOOT next  PWR play");
    c.setCursor(12, 190);
    c.print("hold BOOT back");
}
'''


def main():
    src = open(PATH).read()
    i = src.index("void uiDraw(GFXcanvas1 &c, Page page")
    depth = 0
    began = False
    end = None
    for j in range(i, len(src)):
        if src[j] == "{":
            depth += 1
            began = True
        elif src[j] == "}":
            depth -= 1
            if began and depth == 0:
                end = j + 1
                break
    if end is None:
        raise SystemExit("could not find end of uiDraw")
    src = src[:i] + NEW.strip() + src[end:]
    open(PATH, "w").write(src)
    print("replaced uiDraw and added uiList")


if __name__ == "__main__":
    main()
