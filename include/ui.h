#pragma once
#include <Adafruit_GFX.h>

#include "store.h"

class GFXcanvas1;

// The four boxes plus the transient screens the flow passes through.
//
// Ask is its own page rather than a state of Sync: it is reached from anywhere by
// double-tapping BOOT, so it needs to be somewhere the page switch can return to
// and it must not be mistaken for a queue drain (different wording, different bar).
enum class Page { Home, Menu, List, Record, Settings, Sync, Item, Ask };

// Which home counter is highlighted, so PWR knows what to drill into. Set by
// main.cpp before drawing; 0 = TASKS (today's calendar tasks), 1 = TODOS.
extern int homeRow;

void uiDraw(GFXcanvas1 &c, Page page, int menuIndex, const char *status);
// List page for one box. `selected` is the row index, `scroll` the first row.
void uiList(GFXcanvas1 &c, Kind kind, int selected, int scroll, int total);
// Pending queue page, used by the Sync menu row.
void uiSync(GFXcanvas1 &c, int selected, int scroll, int total);
// Single-item card: box name, position, title, due date, NEXT / BACK hints.
// This is the drill-down from the TODAY counters on the home screen.
void uiItemCard(GFXcanvas1 &c, const char *kindName, int index, int total,
                const char *title, const char *due);
void uiNotice(GFXcanvas1 &c, const char *title, const char *detail);
void uiPlaying(GFXcanvas1 &c, int number, const char *tag, const char *status);

// ASK: a question about what is already stored, answered from memory.
//
// Two shapes, because the same page is used before and after the reply arrives:
//   status only  -> the working screen: wordmark and ASK in the header, the stage
//                   word alone (CONNECTING / THINKING / READING), segmented bar
//   answer       -> the reply: "n/total" in the header, FROM MEMORY above the text,
//                   then NEXT / BACK at the foot
//
// `answer` is NULL or empty while the request is in flight. `page` is 1-based.
void uiAsk(GFXcanvas1 &c, const char *status, int step, int steps, const char *answer,
           int page, int total);
void uiRecording(GFXcanvas1 &c);
void uiSaved(GFXcanvas1 &c, const char *kindName, int number, const char *title);
// Pipeline status card: wordmark and note number on top, the current stage in bold, then a segmented progress bar.
void uiStage(GFXcanvas1 &c, int number, const char *status, int step, int steps);

// Background upload progress: product name and SYNC in the header, "current / total"
// under the rule, one large status word, and a continuous progress bar. Used while
// the offline queue drains, so the device reports what it is doing instead of
// sitting on an unrelated screen for a minute.
//
// `current` is 1-based: the note being processed now, not the count already filed.
void uiSyncProgress(GFXcanvas1 &c, int current, int total, const char *status,
                    float fraction);
const char *menuName(int index);
// Maps a menu row to a box. Returns Kind::Any for Settings and Sync, which are
// handled separately by the caller.
Kind menuKind(int index);
// True for the Sync row, which lists pending notes instead of filed ones.
bool menuIsSync(int index);
static const int kMenuCount = 5;

// Diagnostic page: a per-row ruler plus sample glyphs.
void uiSelfTest(GFXcanvas1 &c);

// Battery (single-cell LiPo). Percent is 3.30 V→0% … 4.20 V→100%.
int batteryMilliVolts();
int batteryPercent();

// The one canvas the firmware draws into. Exposed so the serial console can
// repaint a diagnostic page without duplicating the buffer.
GFXcanvas1 &uiCanvas();
