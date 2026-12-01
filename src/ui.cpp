#include "ui.h"
#include "board.h"
#include "cjktext.h"
#include "clock.h"
#include "config.h"
#include "net.h"
#include "store.h"
#include "wifiicon.h"
#include <Arduino.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <WiFi.h>
#include <Wire.h>

static int bcd(uint8_t v) { return (v & 0x0F) + ((v >> 4) & 0x0F) * 10; }

static bool readDate(char *out, size_t n) {
    Wire.beginTransmission(0x51);
    Wire.write(0x04);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((uint8_t)0x51, (uint8_t)7) != 7) return false;
    uint8_t sec = Wire.read();
    Wire.read();
    Wire.read();
    uint8_t day = Wire.read();
    Wire.read();
    uint8_t month = Wire.read();
    if (sec & 0x80) return false;
    int d = bcd(day & 0x3F);
    int m = bcd(month & 0x1F);
    if (d < 1 || d > 31 || m < 1 || m > 12) return false;
    static const char *months[] = {
        "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
        "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"
    };
    snprintf(out, n, "%d %s", d, months[m - 1]);
    return true;
}

// Single-cell LiPo via the board divider. *2 undoes the half-scale ADC tap.
int batteryMilliVolts() {
    analogSetPinAttenuation(PIN_BAT_ADC, ADC_11db);
    return analogReadMilliVolts(PIN_BAT_ADC) * 2;
}

static int batteryBars() {
    int mv = batteryMilliVolts();
    if (mv < 3400) return 1;
    if (mv < 3600) return 2;
    if (mv < 3850) return 3;
    return 4;
}

// 3.30 V empty → 4.20 V full. Coarse, but readable on Settings / Setup.
int batteryPercent() {
    int pct = (batteryMilliVolts() - 3300) * 100 / 900;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static void drawBattery(GFXcanvas1 &c, int x, int y, int bars) {
    c.drawRoundRect(x, y, 24, 12, 2, 0);
    c.fillRect(x + 24, y + 3, 2, 6, 0);
    for (int i = 0; i < 4; i++) {
        if (i < bars) c.fillRect(x + 2 + i * 5, y + 2, 4, 8, 0);
    }
}

// Wi-Fi state icon for the header.
//
// Two states only, which is all the home screen needs to say: connected, or not.
// Wi-Fi state icon for a header.
//
// Two states only, which is all these screens need to say: connected, or not. A
// struck-through icon is the convention phones use, so it needs no label.
// Anchored by its right edge, so it keeps a fixed gap from the battery whatever
// the bitmap width.
static void drawWifiIcon(GFXcanvas1 &c, int right, int y, bool online) {
    const int x = right - kWifiIconW;
    const uint8_t *bm = online ? (const uint8_t *)kWifiIconOn
                               : (const uint8_t *)kWifiIconOff;
    c.drawBitmap(x, y, bm, kWifiIconW, kWifiIconH, 0);
}

static void printRight(GFXcanvas1 &c, int right, int baseline, const char *text) {
    int16_t x, y;
    uint16_t w, h;
    c.getTextBounds(text, 0, 0, &x, &y, &w, &h);
    c.setCursor(right - (int)w, baseline);
    c.print(text);
}

// Shared page chrome for the 200x200 panel.
//
// Every interactive page uses the same top band so titles, rules and right-side
// status line up when flipping screens: Bold 9pt wordmark, optional right text
// or wifi+battery, then one rule at a fixed y. Body content starts below that.
static const int kMx = 12;
static const int kHeaderBase = 22;
static const int kRuleY = 30;
static const int kRuleW = 176;       // 200 - 2*12
static const int kRight = 188;
static const int kBodyTop = 38;      // first content baseline / row top under rule
static const int kHint1Y = 178;
static const int kHint2Y = 190;
static const int kBatX = 162;
static const int kBatY = 10;
static const int kWifiRight = 156;   // 6 px gap before the battery

static void drawRule(GFXcanvas1 &c, int y = kRuleY) {
    c.drawFastHLine(kMx, y, kRuleW, 0);
}

static void drawHints(GFXcanvas1 &c, const char *line1, const char *line2 = nullptr) {
    c.setFont(NULL);
    c.setTextColor(0);
    c.setTextSize(1);
    c.setCursor(kMx, line2 ? kHint1Y : kHint2Y);
    if (line1) c.print(line1);
    if (line2) {
        c.setCursor(kMx, kHint2Y);
        c.print(line2);
    }
}

// Clears the canvas and draws the shared header. `rightText` and status icons
// are mutually exclusive: icons win when `statusIcons` is set.
static void header(GFXcanvas1 &c, const char *title, const char *rightText = nullptr,
                   bool statusIcons = false) {
    c.fillScreen(1);
    c.setTextWrap(false);
    c.setTextColor(0);
    c.setTextSize(1);
    c.setFont(&FreeSansBold9pt7b);
    c.setCursor(kMx, kHeaderBase);
    if (title) c.print(title);
    if (statusIcons) {
        drawWifiIcon(c, kWifiRight, 4, netOnline());
        drawBattery(c, kBatX, kBatY, batteryBars());
    } else if (rightText && rightText[0]) {
        printRight(c, kRight, kHeaderBase, rightText);
    }
    drawRule(c);
}

void uiSelfTest(GFXcanvas1 &c) {
    c.fillScreen(1);
    c.setFont(NULL);
    c.setTextSize(1);
    c.setCursor(2, 8);
    c.print("SELFTEST");

    // Row ruler: every 16th row gets a long tick, others a short one, so a
    // clipped glyph can be measured off the panel instead of guessed at.
    for (int y = 0; y < EPD_H; y += 4) {
        int len = (y % 16 == 0) ? 10 : 5;
        for (int x = 0; x < len; x++) c.drawPixel(x, y, 0);
    }

    // Glyph plus a marker bar right beneath its cell. If the character loses
    // its bottom strokes while the bar survives, the clip is in the text
    // renderer; if the bar is gone too, it is the panel refresh.
    cjkDrawText(c, 40, 10, "录");
    for (int x = 40; x < 56; x++) c.drawPixel(x, 26, 0);
    cjkDrawText(c, 40, 34, "录音测试");
    for (int x = 40; x < 104; x++) c.drawPixel(x, 50, 0);

    // Same glyph at increasing y, to see exactly where it stops appearing.
    for (int i = 0; i < 7; i++) {
        int y = 60 + i * 19;
        cjkDrawText(c, 140, y, "我");
        for (int x = 138; x < 160; x++) c.drawPixel(x, y + 16, 0);
    }
}

const char *menuName(int index) {
    switch (index) {
    case 0: return "CALENDAR";
    case 1: return "TODOS";
    case 2: return "NOTES";
    case 3: return "SYNC";
    default: return "SETTINGS";
    }
}

// Maps a menu row to the box it opens. Settings and Sync are handled by the
// caller, so they return Kind::Any.
Kind menuKind(int index) {
    switch (index) {
    case 0: return Kind::Calendar;
    case 1: return Kind::Todo;
    case 2: return Kind::Note;
    default: return Kind::Any;
    }
}

bool menuIsSync(int index) { return index == 3; }

static void printCenter(GFXcanvas1 &c, int baseline, const char *text) {
    int16_t x, y;
    uint16_t w, h;
    c.getTextBounds(text, 0, baseline, &x, &y, &w, &h);
    c.setCursor((EPD_W - (int)w) / 2 - x, baseline);
    c.print(text);
}

void uiRecording(GFXcanvas1 &c) {
    c.fillScreen(0);
    c.fillCircle(EPD_W / 2, EPD_H / 2, 22, 1);
}

static void thickLine(GFXcanvas1 &c, int x0, int y0, int x1, int y1) {
    c.drawLine(x0, y0, x1, y1, 0);
    c.drawLine(x0 + 1, y0, x1 + 1, y1, 0);
    c.drawLine(x0, y0 + 1, x1, y1 + 1, 0);
}

// Confirmation card. Shows the box the note was filed into, its serial within
// that box, and the title, so the user sees the outcome rather than just
// "saved". `kindName` is "CALENDAR" / "TODOS" / "NOTES".
void uiSaved(GFXcanvas1 &c, const char *kindName, int number, const char *title) {
    header(c, kDeviceName);

    const int cx = EPD_W / 2;
    const int cy = 52;
    c.drawCircle(cx, cy, 14, 0);
    c.drawCircle(cx, cy, 13, 0);
    thickLine(c, cx - 7, cy + 1, cx - 2, cy + 6);
    thickLine(c, cx - 2, cy + 6, cx + 8, cy - 5);

    c.setFont(&FreeSans12pt7b);
    printCenter(c, 86, "saved");

    c.setFont(&FreeSansBold9pt7b);
    printCenter(c, 106, kindName ? kindName : "");

    char id[8];
    if (number < 0) number = 0;
    if (number > 999) number = 999;
    snprintf(id, sizeof(id), "#%03d", number);
    c.setFont(&FreeSansBold12pt7b);
    printCenter(c, 128, id);

    drawRule(c, 138);
    if (title && title[0]) {
        const int textW = EPD_W - kMx * 2;
        int ty = 146;
        const char *p = title;
        for (int line = 0; line < 2 && *p; line++) {
            char chunk[96];
            int used = cjkTakeFit(p, chunk, sizeof(chunk), textW);
            if (used <= 0) break;
            cjkDrawText(c, kMx, ty, chunk);
            p += used;
            ty += kCjkLineH + 2;
        }
    }
}

void uiStage(GFXcanvas1 &c, int number, const char *status, int step, int steps) {
    if (steps < 1) steps = 1;
    if (step < 0) step = 0;
    if (step > steps) step = steps;

    char id[8];
    if (number < 1) number = 1;
    if (number > 999) number = 999;
    snprintf(id, sizeof(id), "#%03d", number);
    header(c, kDeviceName, id);

    const char *line = (status && status[0]) ? status : "CONNECTING";
    c.setFont(&FreeSansBold12pt7b);
    printCenter(c, 100, line);

    const int segs = steps;
    const int gap = 8;
    const int barH = 12;
    const int barY = 150;
    int totalGap = gap * (segs - 1);
    int segW = (kRuleW - totalGap) / segs;
    if (segW < 8) segW = 8;
    int x = kMx;
    for (int i = 0; i < segs; i++) {
        if (i < step) c.fillRect(x, barY, segW, barH, 0);
        else c.drawRect(x, barY, segW, barH, 0);
        x += segW + gap;
    }
}

// Upload progress for the background sync queue.
//
// Layout follows the reference the user supplied: product name and mode in the
// header, the item counter on the left under the rule, one large status word in the
// middle, and a continuous bar near the bottom. Distinct from uiStage(), which shows
// a single note with a segmented per-stage bar: the queue is a different thing to
// report -- how far through a backlog, not how far through one note.
//
// `current` is the 1-based index of the note being processed right now and `total`
// how many were waiting when the drain started. Counting the item in progress rather
// than the items already filed reads as "this is the second of two" for the whole of
// the second note, which is what the user expects; counting completed work showed
// "1 / 2" throughout the first upload, as if it were already done.
//
// `fraction` is overall progress, 0..1.
void uiSyncProgress(GFXcanvas1 &c, int current, int total, const char *status,
                    float fraction) {
    header(c, kDeviceName, "SYNC");

    if (total < 1) total = 1;
    if (current < 1) current = 1;
    if (current > total) current = total;
    char count[16];
    snprintf(count, sizeof(count), "%d / %d", current, total);
    c.setFont(&FreeSansBold12pt7b);
    c.setCursor(kMx, 66);
    c.print(count);

    const char *line = (status && status[0]) ? status : "SYNCING";
    c.setFont(&FreeSansBold12pt7b);
    printCenter(c, 112, line);

    const int barX = kMx, barY = 148, barW = kRuleW, barH = 14;
    c.drawRect(barX, barY, barW, barH, 0);
    if (fraction < 0) fraction = 0;
    if (fraction > 1) fraction = 1;
    int fill = (int)((barW - 4) * fraction);
    if (fill > 0) c.fillRect(barX + 2, barY + 2, fill, barH - 4, 0);

    drawHints(c, "hold PWR to stop");
}

void uiPlaying(GFXcanvas1 &c, int number, const char *tag, const char *status) {
    char id[8];
    if (number < 0) number = 0;
    if (number > 999) number = 999;
    snprintf(id, sizeof(id), "#%03d", number);
    header(c, id);

    // Title under the rule in the CJK face so Chinese is not garbled; clipped
    // to the full content width so long titles stay on-panel.
    if (tag && tag[0]) {
        char clipped[64];
        cjkEllipsize(tag, clipped, sizeof(clipped), kRuleW);
        cjkDrawText(c, kMx, kBodyTop - 2, clipped);
    }

    c.fillCircle(64, 100, 8, 0);
    c.fillCircle(100, 100, 8, 0);
    c.fillCircle(136, 100, 8, 0);

    const char *line = (status && status[0]) ? status : "not synced";
    c.setFont(&FreeSans9pt7b);
    printCenter(c, 138, line);

    const int bw = 52;
    const int bh = 36;
    const int bx = (EPD_W - bw) / 2;
    const int by = 152;
    c.fillRoundRect(bx, by, bw, bh, 10, 0);
    const int tw = 16;
    const int th = 18;
    const int tx = bx + (bw - tw) / 2 + 2;
    const int ty = by + (bh - th) / 2;
    c.fillTriangle(tx, ty, tx, ty + th, tx + tw, ty + th / 2, 1);
}

void uiNotice(GFXcanvas1 &c, const char *title, const char *detail) {
    header(c, kDeviceName);

    if (title && title[0]) {
        char clipped[64];
        cjkEllipsize(title, clipped, sizeof(clipped), kRuleW);
        // Prefer the 24 px face when the clipped string still fits; otherwise
        // fall back to 16 px so long Chinese titles stay fully on-panel.
        if (cjkTextWidth24(clipped) <= kRuleW) {
            int tw = cjkTextWidth24(clipped);
            int tx = (EPD_W - tw) / 2;
            if (tx < kMx) tx = kMx;
            cjkDrawText24(c, tx, 48, clipped);
        } else {
            cjkEllipsize(title, clipped, sizeof(clipped), kRuleW);
            int tw = cjkTextWidth(clipped);
            int tx = (EPD_W - tw) / 2;
            if (tx < kMx) tx = kMx;
            cjkDrawText(c, tx, 56, clipped);
        }
    }

    if (detail && detail[0]) {
        c.setFont(&FreeSans9pt7b);
        // Ellipsize ASCII detail so it cannot run past the right margin.
        char d[40];
        snprintf(d, sizeof(d), "%s", detail);
        int16_t x, y;
        uint16_t w, h;
        c.getTextBounds(d, 0, 0, &x, &y, &w, &h);
        while (w > (uint16_t)kRuleW && strlen(d) > 3) {
            d[strlen(d) - 1] = 0;
            c.getTextBounds(d, 0, 0, &x, &y, &w, &h);
        }
        c.setCursor(kMx, 100);
        c.print(d);
    }
}

void uiAsk(GFXcanvas1 &c, const char *status, int step, int steps, const char *answer,
           int page, int total) {
    const bool haveAnswer = answer && answer[0];
    char right[16];
    if (haveAnswer) {
        if (total < 1) total = 1;
        if (page < 1) page = 1;
        if (page > total) page = total;
        snprintf(right, sizeof(right), "%d/%d", page, total);
    } else {
        snprintf(right, sizeof(right), "ASK");
    }
    header(c, kDeviceName, right);

    if (!haveAnswer) {
        const char *line = (status && status[0]) ? status : "THINKING";
        c.setFont(&FreeSansBold12pt7b);
        printCenter(c, 100, line);

        if (steps < 1) steps = 1;
        if (step < 0) step = 0;
        if (step > steps) step = steps;
        const int gap = 8;
        const int barH = 12;
        const int barY = 150;
        int segW = (kRuleW - gap * (steps - 1)) / steps;
        if (segW < 8) segW = 8;
        int x = kMx;
        for (int i = 0; i < steps; i++) {
            if (i < step) c.fillRect(x, barY, segW, barH, 0);
            else c.drawRect(x, barY, segW, barH, 0);
            x += segW + gap;
        }
        return;
    }

    c.setFont(&FreeSansBold9pt7b);
    c.setCursor(kMx, 52);
    c.print("FROM MEMORY");

    const int textW = kRuleW;
    const int bodyTop = 62;
    const int lineH = kCjkCellH + 2;
    // Five rows; must stay in lockstep with main.cpp advancePage (cjkTakeFit +
    // newline handling) or pages bleed and lines stack on the same pixels.
    int y = bodyTop;
    const char *p = answer;
    for (int line = 0; line < 5 && *p; ) {
        while (*p == '\n' || *p == '\r') p++;
        if (!*p) break;
        char chunk[128];
        int used = cjkTakeFit(p, chunk, sizeof(chunk), textW);
        if (used <= 0) break;
        p += used;
        if (!chunk[0]) continue;  // consumed a lone newline
        cjkDrawText(c, kMx, y, chunk);
        if (*p == '\n' || *p == '\r') {
            if (*p == '\r' && p[1] == '\n') p += 2;
            else if (*p == '\n' && p[1] == '\r') p += 2;
            else p++;
        }
        y += lineH;
        line++;
    }

    drawRule(c, 156);
    c.setFont(&FreeSansBold9pt7b);
    c.setCursor(kMx, 176);
    c.print("NEXT");
    printRight(c, kRight, 176, "BACK");
}

void uiDraw(GFXcanvas1 &c, Page page, int menuIndex, const char *status) {
    if (page == Page::Home) {
        // No footer line: the physical bezel clips the bottom ~8 px, so any
        // hint drawn near y=196 was half-eaten. ASK gestures stay on the keys;
        // the freed band is used to space the three rows evenly.
        header(c, kDeviceName, nullptr, true);

        char date[12] = "";
        c.setFont(&FreeSans9pt7b);
        if (readDate(date, sizeof(date))) {
            c.setCursor(kMx, 52);
            c.print(date);
        }
        // HH:MM on the same line as the date (right). clockNowIso is the
        // authoritative local time; skip when the clock has not locked yet.
        char nowIso[24] = "";
        if (clockNowIso(nowIso, sizeof(nowIso)) && strlen(nowIso) >= 16) {
            char hm[6];
            memcpy(hm, nowIso + 11, 5);
            hm[5] = '\0';
            printRight(c, kRight, 52, hm);
        }
        c.setFont(&FreeSansBold18pt7b);
        c.setCursor(kMx, 86);
        c.print("TODAY");
        drawRule(c, 96);

        // Three taller rows, last baseline ~182 so the highlight stays clear of
        // the bezel. Bold 9 pt matches the shared header face.
        c.setFont(&FreeSansBold9pt7b);
        const int rowY[3] = {124, 154, 184};
        const int rowH = 26;

        char num[8];
        for (int i = 0; i < 3; i++) {
            int y = rowY[i];
            if (homeRow == i) c.fillRoundRect(kMx - 2, y - 16, kRuleW + 4, rowH, 5, 0);
            c.setTextColor(homeRow == i ? 1 : 0);

            if (i == 2) {
                c.setCursor(kMx + 6, y);
                c.print("MENU");
            } else {
                const char *label = (i == 0) ? "TASKS" : "TODOS";
                const char *key = (i == 0) ? "calendar" : "todo";
                c.setCursor(kMx + 6, y);
                c.print(label);
                snprintf(num, sizeof(num), "%d", todayCount(key));
                printRight(c, kRight - 4, y, num);
            }
        }
        c.setTextColor(0);
        (void)status;
        return;
    }

    if (page == Page::Menu) {
        header(c, "MENU");
        c.setFont(&FreeSans9pt7b);
        // Five rows under the shared rule; room left for the two hint lines.
        for (int i = 0; i < kMenuCount; i++) {
            int y = 36 + i * 26;
            if (i == menuIndex) {
                c.fillRoundRect(kMx, y, kRuleW, 22, 5, 0);
                c.setTextColor(1);
            } else {
                c.drawRoundRect(kMx, y, kRuleW, 22, 5, 0);
                c.setTextColor(0);
            }
            c.setCursor(kMx + 10, y + 16);
            c.print(menuName(i));

            if (menuIsSync(i)) {
                char n[8];
                int c2 = syncQueueCount();
                if (c2 > 0) {
                    snprintf(n, sizeof(n), "%d", c2);
                    printRight(c, kRight - 6, y + 16, n);
                }
            }
        }
        c.setTextColor(0);
        drawHints(c, "BOOT next  PWR open", "hold BOOT back");
        return;
    }

    if (page == Page::Settings) {
        header(c, "SETTINGS", nullptr, true);

        int y = kBodyTop;
        c.setFont(NULL);

        // ================= 1. Wi-Fi =================
        c.setCursor(kMx, y);
        c.print("WI-FI ");
        const char *addr = netAddress();
        bool online = addr[0] != 0;
        if (status && status[0] && !online) {
            c.print(status);
        } else if (online) {
            char ssid[22];
            snprintf(ssid, sizeof(ssid), "%s", WiFi.SSID().c_str());
            c.print(ssid);
        } else {
            c.print("none");
        }
        y += 12;

        if (online) {
            c.setCursor(kMx, y);
            c.print(addr);
            y += 12;
            c.setCursor(kMx, y);
            c.print("token ");
            c.print(netAccessToken());
            y += 11;
            c.setCursor(kMx, y);
            c.print("?t= in the URL");
            y += 10;
        } else if (netPortalOpen()) {
            c.setCursor(kMx, y);
            c.print("token ");
            c.print(netAccessToken());
            y += 11;
            c.setCursor(kMx, y);
            c.print("192.168.4.1/?t=");
            y += 10;
        } else if (status && status[0]) {
            c.setCursor(kMx, y);
            c.print("switching network...");
            y += 12;
        } else {
            c.setCursor(kMx, y);
            c.print("not connected");
            y += 12;
        }
        drawRule(c, y);
        y += 12;

        // ================= 2. Hotspot =================
        c.setCursor(kMx, y);
        c.print("HOTSPOT");
        printRight(c, kRight, y, netPortalOpen() ? "ON" : "off");
        y += 12;

        if (netPortalOpen()) {
            c.setCursor(kMx, y);
            c.print("FieldNote  /  fieldnote");
            y += 11;
            c.setCursor(kMx, y);
            c.print("192.168.4.1");
            y += 11;
        } else {
            c.setCursor(kMx, y);
            c.print("PWR starts it");
            y += 11;
        }
        drawRule(c, y);
        y += 12;

        // ================= 3. Card =================
        c.setCursor(kMx, y);
        c.print("CARD");
        printRight(c, kRight, y, sdReady() ? "ok" : "missing");
        y += 12;

        // ================= 4. Battery =================
        c.setCursor(kMx, y);
        c.print("BATTERY");
        {
            char bat[12];
            snprintf(bat, sizeof(bat), "%d%%", batteryPercent());
            printRight(c, kRight, y, bat);
        }
        y += 12;

        drawRule(c, y);
        y += 12;
        c.setCursor(kMx, y);
        c.print("PWR   ");
        c.print(netPortalOpen() ? "stop hotspot" : "start hotspot");
        y += 12;
        c.setCursor(kMx, y);
        c.print("hold PWR  ask memory");
        y += 12;
        c.setCursor(kMx, y);
        c.print("BOOT+PWR  power off");
        y += 12;
        c.setCursor(kMx, y);
        c.print("hold BOOT  back");
        return;
    }

    if (page == Page::Record) {
        header(c, "RECORD");
        c.setFont(NULL);
        c.setCursor(kMx, 50);
        c.print(status && status[0] ? status : "Hold BOOT to record");
        c.setCursor(kMx, 74);
        c.print(sdReady() ? "Card ready" : "No SD card");
        drawHints(c, "hold BOOT back");
        return;
    }

    // List is drawn by uiList, which needs the box and scroll position.
    header(c, kDeviceName);
}

// Single-item card for the home drill-down: box name top-left, position
// top-right, then the item itself with its due date, then NEXT / BACK.
//
// The box name replaces the device wordmark here on purpose: on this screen the
// useful label is which box you are stepping through, not the product name.
void uiItemCard(GFXcanvas1 &c, const char *kindName, int index, int total,
                const char *title, const char *due) {
    if (total < 1) total = 1;
    if (index < 0) index = 0;
    if (index >= total) index = total - 1;

    char pos[16];
    snprintf(pos, sizeof(pos), "%d/%d", index + 1, total);
    header(c, kindName ? kindName : "", pos);

    int tyAfterTitle = kBodyTop;
    if (title && title[0]) {
        const int textW = kRuleW;
        int ty = kBodyTop;
        const char *p = title;
        for (int line = 0; line < 3 && *p; line++) {
            char chunk[96];
            int used = cjkTakeFit24(p, chunk, sizeof(chunk), textW);
            if (used <= 0) break;
            cjkDrawText24(c, kMx, ty, chunk);
            p += used;
            ty += kCjk24LineH;
        }
        tyAfterTitle = ty;
    }

    if (due && due[0]) {
        c.setFont(&FreeSans9pt7b);
        c.setCursor(kMx, tyAfterTitle + 14);
        c.print(due);
    }

    drawRule(c, 156);
    c.setFont(&FreeSansBold9pt7b);
    c.setCursor(kMx, 176);
    c.print("NEXT");
    printRight(c, kRight, 176, "BACK");
}

void uiSync(GFXcanvas1 &c, int selected, int scroll, int total) {
    char pos[16];
    if (total > 0) snprintf(pos, sizeof(pos), "%d/%d", selected + 1, total);
    else pos[0] = 0;
    header(c, "SYNC", total > 0 ? pos : nullptr);

    if (total == 0) {
        c.setFont(&FreeSans9pt7b);
        c.setCursor(kMx, 56);
        c.print("all synced");
        c.setFont(NULL);
        c.setCursor(kMx, 78);
        c.print("nothing waiting");
        drawHints(c, "hold BOOT back");
        return;
    }

    const int rows = 4;
    char names[16][24];
    int n = listSyncQueue(names, 16);

    for (int i = 0; i < rows; i++) {
        int idx = scroll + i;
        if (idx >= total || idx >= n) break;
        int rowY = kBodyTop - 2 + i * 34;

        cjkDrawText(c, 4, rowY, idx == selected ? ">" : " ");

        char clipped[80];
        cjkEllipsize(names[idx], clipped, sizeof(clipped), kRight - 18);
        cjkDrawText(c, 18, rowY, clipped);

        char t[20];
        if (!strncmp(names[idx], "failed", 6)) {
            snprintf(t, sizeof(t), "failed");
        } else {
            int tries = pendingFailures(names[idx]);
            if (tries > 0) snprintf(t, sizeof(t), "try %d/3", tries + 1);
            else snprintf(t, sizeof(t), "new");
        }
        c.setFont(NULL);
        c.setCursor(18, rowY + 17);
        c.print(t);
    }

    drawHints(c, "BOOT next  PWR play", "hold BOOT back");
}

void uiList(GFXcanvas1 &c, Kind kind, int selected, int scroll, int total) {
    char pos[16];
    if (total > 0) snprintf(pos, sizeof(pos), "%d/%d", selected + 1, total);
    else pos[0] = 0;
    header(c, kindLabel(kind), total > 0 ? pos : nullptr);

    if (total == 0) {
        c.setFont(&FreeSans9pt7b);
        c.setCursor(kMx, 60);
        c.print("nothing here");
        drawHints(c, "hold BOOT back");
        return;
    }

    const int rows = 4;
    for (int i = 0; i < rows; i++) {
        int idx = scroll + i;
        if (idx >= total) break;
        const IndexNote *m = memoAt(kind, idx);
        if (!m) break;

        int rowY = kBodyTop - 2 + i * 34;

        cjkDrawText(c, 4, rowY, idx == selected ? ">" : " ");

        char id[8];
        snprintf(id, sizeof(id), "#%03d", serialOf(m->file));
        c.setFont(NULL);
        c.setCursor(14, rowY + 11);
        c.print(id);

        // Title uses the remaining width after the serial; ellipsize so CJK
        // never paints past the right margin.
        char clipped[80];
        cjkEllipsize(m->title, clipped, sizeof(clipped), kRight - 46);
        cjkDrawText(c, 46, rowY, clipped);

        if (m->due[0]) {
            char d[20];
            snprintf(d, sizeof(d), "%s", m->due);
            c.setFont(NULL);
            c.setCursor(46, rowY + 17);
            c.print(d);
        } else if (m->someday) {
            c.setFont(NULL);
            c.setCursor(46, rowY + 17);
            c.print("someday");
        }
    }

    drawHints(c, "BOOT next  PWR play", "hold BOOT back");
}
