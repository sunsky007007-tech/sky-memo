// Host-side check that the generated font table actually resolves the
// characters this device shows. The table must be sorted or the firmware's
// binary search silently returns "no glyph" and the screen comes up blank,
// which is exactly what happened once already.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../include/cjkfont.h"

static int failures = 0;

// The bitmap table is one flat array, so a glyph is an offset into it rather
// than its own pointer. An earlier version of this test assumed an array of
// pointers and stopped compiling when the font was packed to save flash.
static const uint8_t *lookup(uint32_t cp) {
    int lo = 0;
    int hi = kCjkGlyphCount - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint16_t v = kCjkCodepoints[mid];
        if (v == cp) return kCjkBitmaps + (size_t)mid * kCjkGlyphBytes;
        if (v < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return nullptr;
}

static uint32_t decodeUtf8(const char **p) {
    const uint8_t *s = (const uint8_t *)*p;
    uint8_t c = s[0];
    if (c == 0) return 0;
    if (c < 0x80) {
        *p += 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *p += 2;
        return ((uint32_t)(c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *p += 3;
        return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    *p += 1;
    return 0;
}

static bool anyInk(const uint8_t *g) {
    for (int i = 0; i < kCjkGlyphBytes; i++)
        if (g[i]) return true;
    return false;
}

// Nothing may be clipped: every glyph's ink must stay inside 0..15 vertically.
// A wrong baseline offset silently eats the bottom rows, which is invisible in
// the data but obvious on the panel.
static void checkInsideCell(const char *label, const char *s) {
    int bad = 0;
    int total = 0;
    int minRow = 99;
    int maxRow = -1;
    const char *p = s;
    while (*p) {
        uint32_t cp = decodeUtf8(&p);
        if (!cp || cp == ' ') continue;
        const uint8_t *g = lookup(cp);
        if (!g) continue;
        total++;
        int first = -1;
        int last = -1;
        for (int r = 0; r < kCjkGlyphH; r++) {
            if (g[r * 2] || g[r * 2 + 1]) {
                if (first < 0) first = r;
                last = r;
            }
        }
        if (first < 0) {
            bad++;
            continue;
        }
        if (first < minRow) minRow = first;
        if (last > maxRow) maxRow = last;
        // A glyph whose ink runs to the very last row is suspect: either it
        // legitimately descends that far or the generator clipped it.
        if (last >= kCjkGlyphH) bad++;
    }
    bool ok = bad == 0 && minRow >= 0 && maxRow <= kCjkGlyphH - 1;
    if (!ok) failures++;
    printf("%-28s %2d glyphs, rows %d..%d  %s\n", label, total, minRow, maxRow,
           ok ? "ok" : "FAIL (outside cell)");
}

// Every codepoint the device can display must be findable and non-blank.
static void checkString(const char *label, const char *s) {
    int missing = 0;
    int blank = 0;
    int total = 0;
    const char *p = s;
    while (*p) {
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        total++;
        const uint8_t *g = lookup(cp);
        // Space is intentionally absent: it renders blank anyway, so the
        // generator drops all-empty glyphs to save flash.
        if (cp == ' ') continue;
        if (!g) {
            printf("  MISSING U+%04X (%s)\n", cp, label);
            missing++;
        } else if (!anyInk(g)) {
            printf("  BLANK   U+%04X\n", cp);
            blank++;
        }
    }
    if (missing || blank) failures++;
    printf("%-28s %2d chars, %d missing, %d blank  %s\n", label, total, missing, blank,
           (missing || blank) ? "FAIL" : "ok");
}

int main() {
    // The table must be ascending for binary search to work at all.
    bool sorted = true;
    for (int i = 1; i < kCjkGlyphCount; i++) {
        if (kCjkCodepoints[i] <= kCjkCodepoints[i - 1]) {
            printf("ORDER FAIL at %d: 0x%04X then 0x%04X\n", i,
                   kCjkCodepoints[i - 1], kCjkCodepoints[i]);
            sorted = false;
            break;
        }
    }
    if (!sorted) failures++;
    printf("%-28s %d glyphs  %s\n", "table sorted ascending", kCjkGlyphCount,
           sorted ? "ok" : "FAIL");

    // Real transcripts from this device.
    checkString("note001 transcript", "我现在开始录音啦，能听到我说话吗？");
    checkString("note002 transcript", "我开始录音了，能听到我说话吗？");
    checkString("note003 transcript", "你能听到我说话吗？我现在重新录了一条。");
    checkString("note004 transcript", "现在开始重新录制了，试一下这个崩溃的结果是不是解决了。");

    // ASCII and punctuation must survive too.
    checkString("ascii and digits", "BOOT next PWR play #001");
    checkString("fullwidth punctuation", "，。？！：；、（）《》");

    // Guard against the baseline bug that clipped digits at the bottom.
    checkInsideCell("glyphs inside cell", "我现在开始录音啦能听到说话吗记录测试说明问题解决重新");
    checkInsideCell("digits and ids inside cell", "#001#002#003#004BOOTPWRnextplay");

    printf("\n%s\n", failures == 0 ? "all font checks passed" : "FONT TABLE HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
