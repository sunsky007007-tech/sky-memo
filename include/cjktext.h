#pragma once
#include <Adafruit_GFX.h>
#include <Arduino.h>

// 16x16 bitmap text drawing, used wherever Chinese has to appear on screen.
//
// Adafruit's built-in fonts are ASCII-only, so a transcript like
// "我现在开始录音啦" renders as garbage with c.print(). This module decodes
// UTF-8 and blits glyphs out of a generated table (see tools/gen_cjk_font.py).

static const int kCjkCellW = 16;
static const int kCjkCellH = 16;

// Large face, for screens where one title owns most of the panel. 24 px is
// noticeably easier to read on this e-paper panel than 16 px.
static const int kCjk24CellW = 24;
static const int kCjk24CellH = 24;
static const int kCjk24LineH = 26;

// Width in pixels if the string were drawn at the current scale. Falls back to
// 8 px for characters that are not in the table.
int cjkTextWidth(const char *utf8);
int cjkTextWidth24(const char *utf8);

// Draws `utf8` with its top-left at (x, y). Advances the cursor and, when
// `wrapWidth` is positive, wraps to the next line on overflow and returns the
// y coordinate after the last line drawn. Returns the final y either way.
int cjkDrawText(GFXcanvas1 &c, int x, int y, const char *utf8, int wrapWidth = 0,
                int lineHeight = kCjkCellH);

// Same, at 24 px. Used where legibility matters more than density.
int cjkDrawText24(GFXcanvas1 &c, int x, int y, const char *utf8, int wrapWidth = 0,
                  int lineHeight = kCjk24LineH);

// Clips to at most maxPixels of width, appending ".." when it had to cut.
// Writes into `out` (must hold at least maxPixels/8*4+8 bytes); safe with
// multi-byte input.
void cjkEllipsize(const char *utf8, char *out, size_t outLen, int maxPixels);

// Number of UTF-8 code points, i.e. how many cells the string occupies.
int cjkCharCount(const char *utf8);

// Copies as many characters as fit within maxPixels into `out`, stopping on a
// character boundary. Unlike cjkEllipsize it adds no trailing dots, which is
// what a wrapped paragraph needs. Returns how many bytes were consumed.
int cjkTakeFit(const char *utf8, char *out, size_t outLen, int maxPixels);
static const int kCjkLineH = kCjkCellH;

// Same, measured against the 24 px face so a wrapped large title breaks at the
// right place instead of overflowing.
int cjkTakeFit24(const char *utf8, char *out, size_t outLen, int maxPixels);

// Draws an 8px-wide ASCII digit/letter cell right-aligned so a column of
// numbers lines up. Used for the #NNN ids in the notes list.
int cjkDrawRightAligned(GFXcanvas1 &c, int right, int y, const char *ascii);
