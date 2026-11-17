#include "cjktext.h"
#include "cjkfont.h"
#include "cjkfont24.h"

#include <string.h>

// Decodes one code point from UTF-8 and advances *p. Invalid bytes come back
// as 0 so the caller can skip them instead of drawing noise.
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
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *p += 4;
        return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
               ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *p += 1;
    return 0;
}

// A resolved font face: the codepoint table, the bitmap blob and the geometry.
// Two sizes exist (16 px for dense lists, 24 px for the card) and the drawing
// code is shared, so the face is passed around instead of being hardcoded.
struct Face {
    const uint16_t *codes;
    const uint8_t *bits;
    int count;
    int size;    // px per cell
    int stride;  // bytes per row
};

static const Face kFace16 = {kCjkCodepoints, kCjkBitmaps, kCjkGlyphCount,
                             kCjkGlyphW, (kCjkGlyphW + 7) / 8};
static const Face kFace24 = {kCjk24Codepoints, kCjk24Bitmaps, kCjk24GlyphCount,
                             kCjk24GlyphW, (kCjk24GlyphW + 7) / 8};

// Binary search the sorted codepoint table.
static const uint8_t *lookup(const Face &f, uint32_t cp) {
    int lo = 0;
    int hi = f.count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint16_t v = f.codes[mid];
        if (v == cp) return f.bits + (size_t)mid * f.stride * f.size;
        if (v < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return nullptr;
}

// ASCII gets a narrow cell so latin text does not look scattered; everything
// else takes a full square, which is how CJK lays out anyway.
// Advance width for one code point.
//
// ASCII glyphs are generated into a half-cell box, but the ink does not fill it:
// 'i' occupies two of the eight columns, 'p' eight. Advancing by the full box left a
// conspicuous gap after narrow letters -- "pending001" rendered as "pendi ng001" --
// because the blank columns after 'i' were counted as part of it.
//
// For ASCII the advance is therefore the glyph's actual ink width plus one column of
// spacing, measured from the bitmap itself. CJK stays on a fixed full cell: those
// glyphs are designed to fill it, and a proportional face would break the grid that
// wrapped paragraphs rely on.
static int inkWidth(const Face &f, uint32_t cp, const uint8_t *g) {
    int left = f.size, right = -1;
    for (int row = 0; row < f.size; row++) {
        const uint8_t *rowBytes = g + row * f.stride;
        for (int col = 0; col < f.size; col++) {
            if (rowBytes[col / 8] & (0x80 >> (col % 8))) {
                if (col < left) left = col;
                if (col > right) right = col;
            }
        }
    }
    return right < 0 ? 0 : right - left + 1;
}

static int cellWidth(const Face &f, uint32_t cp) {
    if (cp >= 0x80) return f.size;
    const uint8_t *g = lookup(f, cp);
    if (!g) return f.size / 2;      // missing glyph: keep the old fixed advance
    int ink = inkWidth(f, cp, g);
    if (ink <= 0) return f.size / 4; // blank glyph (space): narrow but not zero
    // One column of gap, and never wider than the half cell the glyph was made in.
    int adv = ink + 1;
    int maxAdv = f.size / 2;
    return adv > maxAdv ? maxAdv : adv;
}

// Blits one glyph. Rows are stride-byte bit fields, MSB first, so sizes other
// than 16 px work without special cases.
static void blit(GFXcanvas1 &c, const Face &f, int x, int y, const uint8_t *g, uint32_t cp) {
    int w = cellWidth(f, cp);
    for (int row = 0; row < f.size; row++) {
        const uint8_t *rowBytes = g + row * f.stride;
        for (int col = 0; col < w; col++) {
            int byteIdx = col / 8;
            int bitIdx = 7 - (col % 8);
            if (byteIdx < f.stride && ((rowBytes[byteIdx] >> bitIdx) & 1)) {
                c.drawPixel(x + col, y + row, 0);
            }
        }
    }
}

int cjkTextWidth(const char *utf8) {
    if (!utf8) return 0;
    int w = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        w += cellWidth(kFace16, cp);
    }
    return w;
}

int cjkTextWidth24(const char *utf8) {
    if (!utf8) return 0;
    int w = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        w += cellWidth(kFace24, cp);
    }
    return w;
}

int cjkDrawRightAligned(GFXcanvas1 &c, int right, int y, const char *ascii) {
    int w = cjkTextWidth(ascii);
    int x = right - w;
    if (x < 0) x = 0;
    cjkDrawText(c, x, y, ascii);
    return x;
}

int cjkCharCount(const char *utf8) {
    if (!utf8) return 0;
    int n = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        n++;
    }
    return n;
}

static int drawIn(GFXcanvas1 &c, const Face &f, int x, int y, const char *utf8,
                  int wrapWidth, int lineHeight) {
    if (!utf8) return y;
    int cx = x;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        if (cp == '\n') {
            cx = x;
            y += lineHeight;
            continue;
        }
        int w = cellWidth(f, cp);
        if (wrapWidth > 0 && cx + w > x + wrapWidth) {
            cx = x;
            y += lineHeight;
        }
        const uint8_t *g = lookup(f, cp);
        if (g) blit(c, f, cx, y, g, cp);
        cx += w;
    }
    return y + lineHeight;
}

int cjkDrawText(GFXcanvas1 &c, int x, int y, const char *utf8, int wrapWidth, int lineHeight) {
    return drawIn(c, kFace16, x, y, utf8, wrapWidth, lineHeight);
}

int cjkDrawText24(GFXcanvas1 &c, int x, int y, const char *utf8, int wrapWidth,
                  int lineHeight) {
    return drawIn(c, kFace24, x, y, utf8, wrapWidth, lineHeight);
}

static int takeFitIn(const Face &f, const char *utf8, char *out, size_t outLen,
                     int maxPixels) {
    if (!out || outLen == 0) return 0;
    out[0] = 0;
    if (!utf8) return 0;

    // A leading newline is its own break: consume it and return an empty chunk
    // so paragraph callers can skip to the next visual line without drawing.
    if (*utf8 == '\n' || *utf8 == '\r') {
        int n = 1;
        if ((utf8[0] == '\r' && utf8[1] == '\n') || (utf8[0] == '\n' && utf8[1] == '\r'))
            n = 2;
        return n;
    }

    int width = 0;
    const char *p = utf8;
    const char *lastGood = utf8;
    while (*p) {
        const char *start = p;
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        // Soft wrap only; hard line breaks stay out of the chunk so a single
        // cjkDrawText call cannot step y and collide with the next row.
        if (cp == '\n' || cp == '\r') {
            p = start;
            break;
        }
        int w = cellWidth(f, cp);
        if (width + w > maxPixels) {
            p = start;
            break;
        }
        width += w;
        lastGood = p;
        if ((size_t)(p - utf8) >= outLen - 1) break;
    }

    size_t n = (size_t)(lastGood - utf8);
    if (n > outLen - 1) n = outLen - 1;
    memcpy(out, utf8, n);
    out[n] = 0;
    return (int)n;
}

int cjkTakeFit(const char *utf8, char *out, size_t outLen, int maxPixels) {
    return takeFitIn(kFace16, utf8, out, outLen, maxPixels);
}

int cjkTakeFit24(const char *utf8, char *out, size_t outLen, int maxPixels) {
    return takeFitIn(kFace24, utf8, out, outLen, maxPixels);
}

void cjkEllipsize(const char *utf8, char *out, size_t outLen, int maxPixels) {    if (!out || outLen == 0) return;
    out[0] = 0;
    if (!utf8) return;

    // Two dots of budget for the ellipsis itself.
    const int dotsW = 4;
    int budget = maxPixels - dotsW;
    if (budget < 0) budget = 0;

    size_t used = 0;
    int width = 0;
    const char *p = utf8;
    const char *lastGood = utf8;
    while (*p && width <= budget) {
        const char *start = p;
        uint32_t cp = decodeUtf8(&p);
        if (!cp) continue;
        int w = cellWidth(kFace16, cp);
        if (width + w > budget) {
            p = start;
            break;
        }
        width += w;
        lastGood = p;
        (void)used;
        if (p - utf8 >= (int)outLen - 1) break;
    }

    size_t n = (size_t)(lastGood - utf8);
    if (n > outLen - 1) n = outLen - 1;
    memcpy(out, utf8, n);
    out[n] = 0;
    if (*lastGood) strncat(out, "..", outLen - n - 1);
}
