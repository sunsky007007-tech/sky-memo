#include "board.h"
#include "epd.h"
#include "ui.h"
#include "store.h"
#include "audio.h"
#include "net.h"
#include "cloud.h"
#include "clock.h"
#include "config.h"
#include "console.h"
#include "queue.h"
#include "wifistore.h"
#include "cjktext.h"

// True while the user is recording or the pipeline is running, so the pending
// queue does not start a competing upload that would fight for the radio.
static volatile bool userBusy = false;

#include <Adafruit_GFX.h>
#include <Arduino.h>
#include <SD_MMC.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <Preferences.h>
#include <string.h>
#include <WiFi.h>

static GFXcanvas1 canvas(EPD_W, EPD_H);
GFXcanvas1 &uiCanvas() { return canvas; }
static Page page = Page::Home;
static int menuIndex = 0;
static char recordStatus[48] = "";

// One recording pipeline has four stages: UPLOADING / TRANSCRIBING /
// ORGANIZING / SAVING. Every progress display and log must use the same
// denominator; a hard-coded 3 used to print "SAVING 4/3".
static const int kPipelineStages = 4;
static int memoIndex = 0;
static int currentSerial = 1;
static bool painted = false;

// ---------------------------------------------------------------- navigation

static Kind currentBox = Kind::Note;
static int listIndex = 0;
static int listScroll = 0;

// ---------------------------------------------------------------- ask state
//
// Double-tapping BOOT asks a fixed question about the stored notes.
//
// Kept as a page rather than a transient overlay so the answer can be paged with
// the normal keys and the device can be left on it. `askAnswer` holds the reply
// once it arrives; while the request is in flight it is empty and the page draws
// the working screen instead.
// Holds the Ask reply for paging and TTS. Sized for a long recite (transcript
// quote); short schedule answers only use a fraction of this.
static char askAnswer[6144] = "";
static int askPage = 1;
static int askPages = 1;
static char askStatus[20] = "";
static int askStep = 0;

// Non-zero when the speech task failed to start, so there is nothing to wait for.
static int askSpeakRc = 0;

// Which question the answer on screen came from, so a re-ask repeats it rather than
// silently switching to the other gesture's question.
// (AskKind is defined with the ask block further down.)
static int askKindIndex = 0;

// Set when BOOT was released recently, waiting to see whether a second tap follows.
//
// A tap is 260-310 ms and the gap between two taps of a deliberate double-tap is
// under this, so 400 ms separates "two taps" from "two separate presses" without
// making the user feel the device is slow.
static uint32_t lastBootTapAt = 0;
static bool bootTapPending = false;
static const uint32_t kDoubleTapMs = 400;

// Drill-down state for the today card view.
static Kind cardKind = Kind::Calendar;
static int cardIndex = 0;
// Drill-down only needs today's rows, not the whole card catalog.
static const int kMaxTodayCards = 256;
static const IndexNote *cardItems[kMaxTodayCards];
static TodayTask cardTasks[kMaxTodayCards];
static bool cardIsTasks = false;
static int cardTotal = 0;

// Home screen selection between the two counters. Declared in ui.h so uiDraw
// can highlight the right row.
int homeRow = 0;  // 0 = TASKS (today's calendar tasks), 1 = TODO

// Settings page feedback, separate from recordStatus because that one is shared
// with the home screen and would be clobbered on the way back. Cleared as soon
// as the network state it describes is settled.
static char settingsNote[40] = "";
static uint32_t settingsNoteAt = 0;
// True when the note describes a pending network switch. Such a note must stop
// being shown as soon as the link is up, because the address is then the more
// useful information. Other notes (hotspot confirmations) simply expire.
static bool settingsNoteIsSwitch = false;

// Repaint bookkeeping for the Settings page while a switch is pending.
static bool switchPaintPending = false;
static uint32_t switchPaintAt = 0;

// A link change arrived while the repaint throttle was still open. Set instead
// of dropping the event, so the panel always ends up matching the final state.
// Without this, a disconnect followed quickly by a reconnect repainted once for
// the drop and then skipped the "got IP" repaint, leaving the panel stuck on
// "not connected" while the device was actually online.
static bool linkPaintPending = false;

// Idle sleep state lives above as lastUseAt / idleSleepMs.

// Row 2 is MENU, which the caller handles before reaching here.
static Kind boxForHomeRow(int row) { return row == 0 ? Kind::Calendar : Kind::Todo; }

static int boxCount() { return memoCount(currentBox); }

static void loadCardItems();
static void showNotice(const char *title, const char *detail);
static bool keyEdgePending();
static void holdNotice();
static void powerOff();
static void askVoiceFromHold();

// Defined with the ask block below; present() repaints the answer page and needs
// these visible before that point.
static void askDraw(const char *status, int step, int steps, const char *answer);
static const char *askPageStart(int n);

// ---------------------------------------------------------------- key map
//
//   BOOT short     move the cursor / next item
//   BOOT long      go up one level (Home: record a note)
//   BOOT double    ASK today (fixed question from memory)
//   PWR  short     enter / play / back / portal
//   PWR  double    ASK week (Home only)
//   PWR  long      voice ASK: hold to talk, release to search memory
//   BOOT+PWR hold  power off (both keys, ~1.6 s)
//
// PWR long used to be power off. That conflicts with hold-to-talk, so power off
// moved to pressing both keys together. Recording a note stays on BOOT long;
// asking the machine a spoken question is PWR long.

static const uint32_t kLongPressMs = 450;
static const uint32_t kBothPowerOffMs = 1600;
static const int kMaxAskVoiceSeconds = 30;

// Opens the highlighted home row. Shared by the PWR handler and nothing else,
// since entering is always a short PWR press.
static void enterHomeRow() {
    if (homeRow == 2) {
        page = Page::Menu;
        return;
    }
    cardKind = boxForHomeRow(homeRow);
    cardIndex = 0;
    loadCardItems();
    if (cardTotal > 0) {
        page = Page::Item;
        return;
    }
    showNotice("Nothing today", homeRow == 0 ? "TASKS" : kindLabel(cardKind));
    holdNotice();
    page = Page::Home;
}

// True when the two short-press behaviours are identical for the page.
static int nextItemCount() {
    if (page == Page::Sync) return syncQueueCount();
    if (page == Page::List) return boxCount();
    if (page == Page::Item) return cardTotal;
    return 0;
}

// Loads today's items for `cardKind` into the card buffer.
static void loadCardItems() {
    if (cardKind == Kind::Calendar) {
        cardIsTasks = true;
        cardTotal = fillTodayCalendarTasks(cardTasks, kMaxTodayCards);
    } else if (cardKind == Kind::Todo) {
        // One card per undated todo task — same set as the Home TODOS counter.
        cardIsTasks = true;
        cardTotal = fillUndatedTodoTasks(cardTasks, kMaxTodayCards);
    } else {
        cardIsTasks = false;
        cardTotal = todayItems(cardKind, cardItems, kMaxTodayCards);
    }
    if (cardIndex >= cardTotal) cardIndex = cardTotal > 0 ? cardTotal - 1 : 0;
    if (cardIndex < 0) cardIndex = 0;
}

static void showPlaying(int number, const char *tag, const char *status);
static void showNotice(const char *title, const char *detail);
static void playSelected();
static void playPending();

// Draws the background-upload progress screen.
//
// Defined here rather than in queue.cpp because it needs the canvas and the panel,
// which live in this file. cloud.cpp calls it from the wait loop: that loop is the
// only code running while the queue is blocked on a 20 s upload, so painting from
// loop() is not an option there.
//
// Repaints are throttled by the caller to about one per second. Each refresh costs
// 1.84 s of panel time, so painting per stage change would spend more time drawing
// than the upload itself; a slow tick keeps the status legible without stealing the
// whole budget.
// True while the Sync progress / WAITING / SAVED screen owns the panel.
// Cleared when the pending queue is empty so WAITING cannot stick after the
// last note files, fails out, or Wi-Fi drops mid-gap.
static bool syncUiActive = false;

void showQueueProgress() {
    // The bar shows progress through the note in hand, not through the whole
    // backlog.
    //
    // Using the overall fraction meant the second note's bar started half full, so it
    // looked like the first one's progress was being reused rather than that a new
    // note had begun. Resetting per note makes each upload start from empty, and the
    // "2 / 4" counter carries the backlog position instead.
    static const int kStages = kPipelineStages;
    const char *stage = queueSyncStage();
    int step = 1;
    if (!strcmp(stage, "TRANSCRIBING") || !strncmp(stage, "ASR ", 4)) step = 2;
    else if (!strcmp(stage, "ORGANIZING")) step = 3;
    else if (!strcmp(stage, "SAVING")) step = 4;

    int total = queueSyncTotal();
    int done = queueSyncDone();
    // Counter is the note in hand: done + 1, clamped.
    int current = done + 1;
    if (current > total) current = total;
    float frac = (float)(step - 1) / (float)kStages;
    if (step == 2 && cloudAsrChunks() > 1 && cloudAsrChunk() > 0) {
        frac += ((float)cloudAsrChunk() / (float)cloudAsrChunks()) / (float)kStages;
    } else {
        frac = (float)step / (float)kStages;
    }

    syncUiActive = true;
    uiSyncProgress(canvas, current, total, stage, frac);
    epdShow(canvas.getBuffer());
}

// When the key press being handled began, or 0 when the repaint in progress was
// not caused by a key. Lets the log state the one number that matters to the
// person holding the device: press to picture.
static uint32_t keyPressedAt = 0;

// ---------------------------------------------------------------- black box
//
// A record of what the device did, kept on the device.
//
// Everything measured over the serial port is measured with a program attached
// to it, and that changes the answer: the port used to block when nobody read
// it, so the bench said 0.5 s for a press that took 8 s in the hand. This log is
// written whether or not anyone is listening and read back later ('E' on the
// console), so what it holds is what actually happened to the person pressing.
//
// In RTC memory, without initialisation, so it survives deep sleep, a crash and
// a reset -- the three ways a session can end before anyone looks.
enum : uint8_t {
    kEvBoot = 1,     // a = reset reason, b = wake cause, c = ms until ready
    kEvKey,          // a = key | page << 1, b = press -> screen ms, c = ms the press waited
    kEvGesture,      // a = 1 BOOT hold, 2 BOOT double, 3 PWR double, 4 PWR hold (off)
    kEvStall,        // a = where (1 net, 2 console, 3 other, 4 key handling), b = ms
    kEvSleep,        // a = 1 idle, 2 console test; b = idle seconds
    kEvOff,          // b = ms the key had been down
};
struct DiagEvent {
    uint32_t t;
    uint8_t type;
    uint8_t a;
    uint16_t b;
    uint32_t c;
};
static const uint32_t kDiagMagic = 0x44494147;
static const int kDiagEvents = 120;
struct DiagLog {
    uint32_t magic;
    uint32_t count;
    DiagEvent ev[kDiagEvents];
};
RTC_NOINIT_ATTR static DiagLog diag;

static void diagAdd(uint8_t type, uint8_t a, uint32_t b, uint32_t c) {
    if (diag.magic != kDiagMagic) {
        memset(&diag, 0, sizeof(diag));
        diag.magic = kDiagMagic;
    }
    DiagEvent &e = diag.ev[diag.count % kDiagEvents];
    e.t = millis();
    e.type = type;
    e.a = a;
    e.b = b > 65535 ? 65535 : (uint16_t)b;
    e.c = c;
    diag.count++;
}

// Console 'E'. Oldest first; times are ms since the boot line above them.
void diagDump() {
    if (diag.magic != kDiagMagic || diag.count == 0) {
        Serial.println("[diag] empty");
        return;
    }
    const uint32_t n = diag.count < (uint32_t)kDiagEvents ? diag.count : kDiagEvents;
    Serial.printf("[diag] %lu event(s), showing the last %lu\n", (unsigned long)diag.count,
                  (unsigned long)n);
    for (uint32_t i = diag.count - n; i < diag.count; i++) {
        const DiagEvent &e = diag.ev[i % kDiagEvents];
        switch (e.type) {
        case kEvBoot:
            Serial.printf("[diag] ---- boot: reset=%u wake=%u ready=%lu ms\n", e.a, e.b,
                          (unsigned long)e.c);
            break;
        case kEvKey:
            Serial.printf("[diag] %8lu key %s page=%u screen=%u ms waited=%lu ms\n",
                          (unsigned long)e.t, (e.a & 1) ? "PWR " : "BOOT", e.a >> 1, e.b,
                          (unsigned long)e.c);
            break;
        case kEvGesture:
            Serial.printf("[diag] %8lu gesture %s\n", (unsigned long)e.t,
                          e.a == 1   ? "BOOT hold"
                          : e.a == 2 ? "BOOT double (ASK)"
                          : e.a == 3 ? "PWR double (ASK week)"
                          : e.a == 5 ? "PWR hold (voice ASK)"
                                     : "PWR hold");
            break;
        case kEvStall:
            Serial.printf("[diag] %8lu loop held %u ms in %s\n", (unsigned long)e.t, e.b,
                          e.a == 1 ? "net" : e.a == 2 ? "console" : e.a == 4 ? "key handling"
                                                                             : "other");
            break;
        case kEvSleep:
            Serial.printf("[diag] %8lu sleep (%s) after %u s idle\n", (unsigned long)e.t,
                          e.a == 2 ? "console test" : "idle", e.b);
            break;
        case kEvOff:
            Serial.printf("[diag] %8lu power off, PWR down for %u ms\n", (unsigned long)e.t,
                          e.b);
            break;
        default:
            break;
        }
    }
}

// Which key and page the press being handled belongs to, and when the loop got
// round to it; filled in where the press is picked up.
static uint8_t keyLogInfo = 0;
static uint32_t keyHandledAt = 0;

// Timing of the current loop() pass, for the stall entries.
static uint32_t loopNetEnd = 0, loopConsoleEnd = 0;
static bool loopPassKey = false;

// Seconds since the device was last used. Defined with the idle timer below.
static uint32_t idleSecondsNow();

static void logKeyLatency() {
    if (!keyPressedAt) return;
    const uint32_t ms = millis() - keyPressedAt;
    Serial.printf("[key] press -> screen %lu ms\n", (unsigned long)ms);
    diagAdd(kEvKey, keyLogInfo, ms, keyHandledAt - keyPressedAt);
    keyPressedAt = 0;
}

static void present() {
    const uint32_t drawT0 = millis();
    const char *status = "";
    if (page == Page::Record || page == Page::Home) status = recordStatus;
    if (page == Page::Settings) {
        // `status` here means "a transient message", not "the current state".
        // Falling back to netStatus() was a bug: that returns the IP address,
        // which is non-empty, and uiDraw treats any non-empty status as a switch
        // in progress, so a connected device displayed "switching network..."
        // forever. The address is drawn from netAddress() by the UI itself.
        bool stale = settingsNoteIsSwitch && netOnline();
        if (settingsNote[0] && !stale && (millis() - settingsNoteAt) < 45000) {
            status = settingsNote;
        } else {
            settingsNote[0] = 0;
            settingsNoteIsSwitch = false;
            switchPaintPending = false;
            status = "";
        }
    }
    if (page == Page::List) {
        int total = boxCount();
        // Keep the selection on screen and inside the box. The list shows four
        // rows, so scrolling follows that window.
        if (listIndex >= total) listIndex = total > 0 ? total - 1 : 0;
        if (listIndex < 0) listIndex = 0;
        if (listIndex < listScroll) listScroll = listIndex;
        if (listIndex >= listScroll + 4) listScroll = listIndex - 3;
        if (listScroll < 0) listScroll = 0;
        uiList(canvas, currentBox, listIndex, listScroll, total);
    } else if (page == Page::Sync) {
        int total = syncQueueCount();
        if (listIndex >= total) listIndex = total > 0 ? total - 1 : 0;
        if (listIndex < 0) listIndex = 0;
        if (listIndex < listScroll) listScroll = listIndex;
        // Four visible rows, matching uiSync's 34 px pitch.
        if (listIndex >= listScroll + 4) listScroll = listIndex - 3;
        if (listScroll < 0) listScroll = 0;
        uiSync(canvas, listIndex, listScroll, total);
    } else if (page == Page::Item) {
        loadCardItems();
        const char *title = "";
        const char *due = "";
        const char *boxName = kindLabel(cardKind);
        if (cardIsTasks) {
            boxName = (cardKind == Kind::Todo) ? "TODOS" : "TASKS";
            if (cardTotal > 0 && cardIndex < cardTotal) {
                const IndexNote *note = indexNoteAt(cardTasks[cardIndex].itemAt);
                if (note) title = note->title;
                due = cardTasks[cardIndex].due;
            }
        } else if (cardTotal > 0 && cardIndex < cardTotal && cardItems[cardIndex]) {
            title = cardItems[cardIndex]->title;
            due = cardItems[cardIndex]->due;
        }
        uiItemCard(canvas, boxName, cardIndex, cardTotal, title, due);
    } else if (page == Page::Ask) {
        // Draw only; present() owns the single epdShow below.
        //
        // Calling askDraw() here would refresh the panel inside this function and
        // then again at the end, doubling a 1840 ms full refresh for no reason and
        // making the answer page flicker visibly every time it repaints.
        uiAsk(canvas, askStatus, askStep, 3, askAnswer[0] ? askPageStart(askPage) : "",
              askPage, askPages);
    } else {
        uiDraw(canvas, page, menuIndex, status);
    }
    // Serve any waiting request before blocking the loop for the waveform.
    //
    // epdShow() cannot yield: the panel commands are a single
    // long SPI sequence followed by a busy-wait, and there is no way to interleave
    // handleClient() inside it. So a request that arrives a moment before a repaint
    // waits out the entire refresh -- which is what made the first page load look
    // like it had timed out. Draining first means the common case (press a key,
    // panel repaints) no longer delays a browser that happens to be open.
    //
    // Only when something is actually waiting: calling handleClient() unconditionally
    // here would add latency to every repaint for no benefit.
    if (netClientWaiting()) {
        netServePending();
    }

    // The driver picks the waveform: differential (no flash, ~460 ms) for
    // everything, page switches included. See epdShow().
    Serial.printf("[ui] page %d drawn in %lu ms\n", (int)page,
                  (unsigned long)(millis() - drawT0));
    epdShow(canvas.getBuffer());
    logKeyLatency();
    painted = true;
}

// Public repaint entry point for the console ('R' command). present() is static
// because everything else in this file is; this thin wrapper keeps that while
// letting a host ask for a redraw to check the UI without touching the keys.
void repaintNow() { present(); }

static void playSelected() {
    int total = boxCount();
    if (total <= 0) {
        showNotice("Empty", kindLabel(currentBox));
        holdNotice();
        return;
    }
    const IndexNote *m = memoAt(currentBox, listIndex);
    if (!m) {
        showNotice("Not found", "");
        holdNotice();
        return;
    }
    char path[64];
    notePath(path, sizeof(path), (Kind)m->kind, m->file, ".wav");
    if (!SD_MMC.exists(path)) {
        // Legacy flat layout, before notes were split into folders.
        snprintf(path, sizeof(path), "/fieldnote/%s.wav", m->file);
        if (!SD_MMC.exists(path)) {
            showNotice("No audio", m->file);
            holdNotice();
            return;
        }
    }
    showPlaying(listIndex + 1, m->title, "playing");
    int played = audioPlayWav(path);
    if (played == 0) showPlaying(listIndex + 1, m->title, "cannot play");
    else if (played < 0) showPlaying(listIndex + 1, m->title, "silent file");
}

// Plays the highlighted pending note. Same audio path as a filed note, just
// sourced from the pending folder so a queued recording can be previewed.
static void playPending() {
    char names[16][24];
    int n = listSyncQueue(names, 16);
    if (n <= 0) {
        showNotice("Nothing queued", "");
        holdNotice();
        return;
    }
    if (listIndex < 0 || listIndex >= n) listIndex = 0;

    char path[80];
    pendingPath(path, sizeof(path), names[listIndex], ".wav");
    if (!SD_MMC.exists(path)) {
        showNotice("No audio", names[listIndex]);
        holdNotice();
        return;
    }
    const char *tag =
        (!strncmp(names[listIndex], "failed", 6)) ? "failed" : "queued";
    showPlaying(listIndex + 1, names[listIndex], tag);
    int played = audioPlayWav(path);
    if (played == 0) showPlaying(listIndex + 1, names[listIndex], "cannot play");
    else if (played < 0) showPlaying(listIndex + 1, names[listIndex], "silent file");
}

static void openMenuRow() {    // Row order is Calendar, Todos, Notes, Sync, Settings.
    if (menuIndex == 4) {
        page = Page::Settings;
        return;
    }
    listIndex = 0;
    listScroll = 0;
    if (menuIsSync(menuIndex)) {
        page = Page::Sync;
        return;
    }
    currentBox = menuKind(menuIndex);
    page = Page::List;
}



// Key presses are captured by interrupt, not polled.
//
// Polling was unreliable because loop() contains blocking work: a panel refresh
// takes about half a second and a Wi-Fi scan about 1.6 s. A normal tap lasts
// 260-310 ms (measured), so a press that landed inside one of those windows was
// never seen -- the loop only checked the pin after the key had already been
// released. That produced the worst kind of bug: keys that work sometimes.
//
// The ISR runs on both edges and keeps three things per key: the time of a press
// that has not been handled yet (the flag the main loop consumes), whether the
// key is down, and when it was last released. The release time is what lets the
// main loop act on a press the moment it happens and still recognise, afterwards,
// whether that press turned into a hold or was followed by a second tap -- even
// though all of that happened while it was busy repainting.
//
// Contact bounce is filtered here, where the timing is known. A closing edge
// within kDebounceMs of an opening one is the same contact chattering, not a new
// press: nobody releases and re-presses a key in 25 ms. Such an edge registers
// nothing and cancels the release it followed.
static volatile uint32_t bootPressAt = 0;
static volatile uint32_t pwrPressAt = 0;

struct KeyTrack {
    volatile bool down;
    volatile uint32_t releaseAt;
    volatile uint32_t releasePrev;
    // Which press each of the last two releases belonged to.
    //
    // A double tap lands while the first tap's repaint is still running, and that
    // repaint is longer than the tap itself, so both the second press and its
    // release are already over by the time the gesture is judged. Keeping only
    // releaseAt then names the second release, the gap comes out negative and the
    // double tap is thrown away -- which is a second single tap, never ASK.
    volatile uint32_t pressStamp;
    volatile uint32_t lastClosedPress;
    volatile uint32_t lastClosedAt;
    volatile uint32_t prevClosedPress;
    volatile uint32_t prevClosedAt;
};
static KeyTrack bootTrack = {false, 0, 0};
static KeyTrack pwrTrack = {false, 0, 0};
static const uint32_t kDebounceMs = 25;

static inline __attribute__((always_inline)) void noteRelease(KeyTrack &k, uint32_t now) {
    k.releasePrev = k.releaseAt;
    k.releaseAt = now;
    k.prevClosedPress = k.lastClosedPress;
    k.prevClosedAt = k.lastClosedAt;
    k.lastClosedPress = k.pressStamp;
    k.lastClosedAt = now;
}

static inline __attribute__((always_inline)) void undoRelease(KeyTrack &k) {
    k.releaseAt = k.releasePrev;
    k.lastClosedPress = k.prevClosedPress;
    k.lastClosedAt = k.prevClosedAt;
}

static inline __attribute__((always_inline)) void keyEdge(int pin, volatile uint32_t &pressAt,
                                                          KeyTrack &k) {
    uint32_t now = millis();
    if (!now) now = 1;                      // 0 means "no press pending"
    if (digitalRead(pin) == LOW) {
        if (k.down) return;
        k.down = true;
        if (now - k.releaseAt >= kDebounceMs) {
            pressAt = now;
            k.pressStamp = now;
        } else {
            undoRelease(k);                 // chatter: that release never happened
        }
    } else if (k.down) {
        k.down = false;
        noteRelease(k, now);
    }
}

static void IRAM_ATTR onBootEdge() { keyEdge(PIN_BOOT, bootPressAt, bootTrack); }
static void IRAM_ATTR onPwrEdge() { keyEdge(PIN_PWR, pwrPressAt, pwrTrack); }

// Brings the tracker back in line with the pin if an edge was ever missed, so a
// key can never be left looking permanently held. Called when nothing is going on.
static void keyResync(int pin, KeyTrack &k) {
    if (k.down && digitalRead(pin) == HIGH) {
        k.down = false;
        noteRelease(k, millis());
    }
}

// True while the press being handled is still going: the key is down and has
// not been let go and pressed again since its flag was consumed.
static bool sameHold(int pin, volatile uint32_t &flag) {
    return digitalRead(pin) == LOW && flag == 0;
}

// When the press that began at `pressAt` was released. Falls back to "now" when
// that press is still held, or when it woke the device and so began before the
// interrupt was attached. A later tap's release must not answer for this one.
static uint32_t releaseTimeOf(const KeyTrack &k, uint32_t pressAt) {
    if (k.lastClosedPress == pressAt) return k.lastClosedAt;
    if (k.prevClosedPress == pressAt) return k.prevClosedAt;
    return millis();
}

// True when a press has been latched and not yet handled.
static bool keyEdgePending() { return bootPressAt != 0 || pwrPressAt != 0; }

// Keeps a notice on screen long enough to read, for the places where the normal
// page is repainted straight after it.
//
// Those places used to get this for free: the repaint that followed was a full
// refresh, and the notice stayed legible for most of its 1.86 s. A repaint is
// now under half a second, so without a pause the notice is gone before it has
// registered. Any key ends the wait, so it never holds up the next press.
static void holdNotice() {
    const uint32_t shownAt = millis();
    while (millis() - shownAt < 1200 && !keyEdgePending()) delay(10);
}

static void holdLatch() {
    pinMode(PIN_BAT_LATCH, OUTPUT);
    digitalWrite(PIN_BAT_LATCH, HIGH);
    pinMode(PIN_BOOT, INPUT_PULLUP);
    pinMode(PIN_PWR, INPUT_PULLUP);
    // A key can already be down here: it is what woke the device.
    bootTrack.down = digitalRead(PIN_BOOT) == LOW;
    pwrTrack.down = digitalRead(PIN_PWR) == LOW;
    attachInterrupt(digitalPinToInterrupt(PIN_BOOT), onBootEdge, CHANGE);
    attachInterrupt(digitalPinToInterrupt(PIN_PWR), onPwrEdge, CHANGE);
}

// Latches the battery rail across deep sleep.
//
// PIN_BAT_LATCH is the self-hold line on this board: it is what keeps the
// regulator enabled after the power button is released. Deep sleep floats every
// GPIO, so without a hold the line drops, the rail collapses and the RTC alarm
// dies with it -- the device would sleep and never wake again. This is the
// single most dangerous detail in the whole sleep path, which is why it is a
// named function rather than a line inside the sleeper.
static void latchHoldForSleep() {
    gpio_hold_en((gpio_num_t)PIN_BAT_LATCH);
    gpio_deep_sleep_hold_en();
}

// Deep sleep with an RTC timer, waking only on the timer or a key press.
//
// This is the only way to spend any appreciable time off-network without the
// radio eating the battery: an awake ESP32-S3 with the station failing costs
// ~110 mA, and nothing in software makes that cheap (no scheduled scan). Asleep
// it is ~10 uA, four orders of magnitude less, so the duty cycle is what matters
// rather than the cost of one wake.
//
// The panel keeps its image during sleep, so nothing is redrawn here: an
// e-paper frame costs far more energy than the sleep it would interrupt.
// Sleeps until a key is pressed.
//
// There is deliberately no RTC timer any more. The device used to wake every
// 20-60 seconds to hunt for Wi-Fi, which is what made the panel flash and what
// left it frozen on a stale "no wifi" frame; the wake-up decision now belongs to
// the user, exactly as it does on every e-ink reader.
//
// The panel keeps its image during sleep, so nothing is redrawn here: an e-paper
// frame costs far more energy than the sleep it would interrupt.
// Defined below, next to the nav-state struct. Declared here because the sleeper
// records the page it is leaving.
static void saveNavState();
// Also defined below. Power-off uses it to end the session deliberately.
static void clearNavState();

// Test aid for the wake path, set by the console 'Zt' command: the next sleep also
// arms a short timer, and the wake it causes is treated as a press of this key
// ('b', 'p', or 'n' for a wake with no key). Lets the whole sleep/wake/act path
// be exercised from a host with nobody there to press anything. Lives in RTC
// memory because it has to survive the sleep it configures.
RTC_DATA_ATTR static char testWakeKey = 0;

// Set by powerOff(). On USB power "off" is really a deep sleep, and the PWR press
// that ends it is a power-on, not a tap to be acted on.
RTC_DATA_ATTR static bool wasPoweredOff = false;

static void sleepUntilKey() {
    Serial.println("[sleep] until key");
    diagAdd(kEvSleep, testWakeKey ? 2 : 1, idleSecondsNow(), 0);
    // Remember the page before the CPU goes away, so the next key press returns
    // the user to where they were instead of the home screen.
    saveNavState();
    // flush() with a zero timeout throws the pending text away instead of sending
    // it, so give it a moment here. Costs 50 ms at most when nobody is reading.
    Serial.setTxTimeoutMs(50);
    Serial.flush();
    Serial.setTxTimeoutMs(0);

    // Nobody has touched the device for minutes, so this is the free moment to
    // drive out whatever ghosting the differential updates left behind.
    epdCleanForSleep();

    // Keep the note index for the wake, so the key that ends this sleep is not
    // kept waiting while the card is read all over again.
    storeSuspend();

    // Cut the panel rail. Leaving it energised keeps the controller clocked for
    // the whole sleep. The image is held by the bistable medium, not by power,
    // and the driver remembers it so the wake does not have to repaint.
    epdPowerOff();

    // The radio must be off before sleeping, otherwise it stays associated and
    // draws current instead of entering low power.
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    delay(80);

    esp_sleep_enable_ext1_wakeup((1ULL << PIN_PWR) | (1ULL << PIN_BOOT),
                                 ESP_EXT1_WAKEUP_ANY_LOW);
    if (testWakeKey) esp_sleep_enable_timer_wakeup(3ULL * 1000000ULL);
    latchHoldForSleep();
    esp_deep_sleep_start();
}

// Console 'Zt': sleep now and wake in three seconds as if `key` had been pressed.
void testSleepWake(char key) {
    testWakeKey = (key == 'b' || key == 'p') ? key : 'n';
    sleepUntilKey();
}

static void enterSleep() {
    // The user asked for sleep, not for a reset: keep the page they were on.
    saveNavState();
    canvas.fillScreen(1);
    canvas.setTextColor(0);
    canvas.setCursor(12, 90);
    canvas.print("Asleep");
    epdForceFull(canvas.getBuffer());
    epdHibernate();
    epdPowerOff();
    // No timer: this is the user asking for sleep, so it must last until a key
    // is pressed. latchHoldForSleep keeps the rail up so the keys still work.
    esp_sleep_enable_ext1_wakeup((1ULL << PIN_PWR) | (1ULL << PIN_BOOT), ESP_EXT1_WAKEUP_ANY_LOW);
    latchHoldForSleep();
    esp_deep_sleep_start();
}

static void powerOff() {
    canvas.fillScreen(1);
    canvas.setTextColor(0);
    canvas.setCursor(12, 90);
    canvas.print("Off");
    // Full waveform: this frame stays on the glass until the next power-on, and
    // nobody is waiting on it.
    epdForceFull(canvas.getBuffer());
    epdHibernate();
    epdPowerOff();
    // Going off is an explicit end to the session, so do not come back to the
    // page that was open. A power cycle should start at the home screen.
    clearNavState();
    // Release any hold from a previous sleep, otherwise the latch keeps the
    // rail up and "off" leaves the board running.
    gpio_hold_dis((gpio_num_t)PIN_BAT_LATCH);
    gpio_deep_sleep_hold_dis();
    digitalWrite(PIN_BAT_LATCH, LOW);
    delay(200);
    // On battery the rail is gone by now, or goes the moment PWR is let go. On
    // USB the chip stays powered whatever the latch says, and it used to sleep
    // here with no wake source at all: the panel said "Off", no key did anything,
    // and only pulling the cable brought the device back. So PWR wakes it. The key
    // has to be up first, or the hold that turned the device off would turn it
    // straight back on.
    const uint32_t t0 = millis();
    while (digitalRead(PIN_PWR) == LOW && millis() - t0 < 8000) delay(10);
    delay(150);
    wasPoweredOff = true;
    esp_sleep_enable_ext1_wakeup(1ULL << PIN_PWR, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_deep_sleep_start();
}



static bool bootHeld() { return digitalRead(PIN_BOOT) == LOW; }
static bool pwrHeld() { return digitalRead(PIN_PWR) == LOW; }

static void waitRelease(int pin);

// ---------------------------------------------------------------- gestures
//
// Where a single tap and a double tap do different things, the single tap waits
// until the double-tap window has closed -- the same rule UIKit / Android use
// for onSingleTapConfirmed. Otherwise a double tap would first paint the single
// tap's result and then tear it down for ASK.
//
// Order of recognition on BOOT (and on Home for PWR):
//
//   still down at kLongPressMs    hold -- decided during the press itself
//   a second tap in the window    double tap -- ASK
//   window closed, nothing came   single tap
//
// A plain single tap therefore costs the finger's own hold (~0.3 s) plus the
// window (0.4 s on BOOT, 0.7 s on Home PWR) before the panel starts to refresh.
// That is the price of a double tap that does not flash the wrong page first.
//
// Pages where PWR has no double tap still act on the press (or on the release,
// for play / hotspot), so those navigations stay as fast as the panel allows.
static const uint32_t kPwrDoubleTapMs = 700;

// Waits for `pin` to be released, lets the contact settle, then discards any
// press latched meanwhile. For the paths that deliberately swallow input.
// Returns the time of the release.
static uint32_t settleRelease(int pin, volatile uint32_t &flag, uint32_t maxWaitMs) {
    const uint32_t t0 = millis();
    while (digitalRead(pin) == LOW && millis() - t0 < maxWaitMs) delay(5);
    delay(20);
    flag = 0;
    return millis();
}

// True when the BOOT press that began at `pressAt` is a hold. Returns as soon as
// the key comes up, or once it has been down for kLongPressMs.
static bool bootIsHold(uint32_t pressAt) {
    while (sameHold(PIN_BOOT, bootPressAt) && millis() - pressAt < kLongPressMs) delay(5);
    return sameHold(PIN_BOOT, bootPressAt);
}

static bool pwrIsHold(uint32_t pressAt) {
    while (sameHold(PIN_PWR, pwrPressAt) && millis() - pressAt < kLongPressMs) delay(5);
    return sameHold(PIN_PWR, pwrPressAt);
}

// Power off only when BOTH keys stay down. Keeps PWR long free for voice ASK.
static bool bothKeysPowerOff() {
    if (digitalRead(PIN_BOOT) != LOW || digitalRead(PIN_PWR) != LOW) return false;
    const uint32_t t0 = millis();
    while (digitalRead(PIN_BOOT) == LOW && digitalRead(PIN_PWR) == LOW &&
           millis() - t0 < kBothPowerOffMs) {
        delay(5);
    }
    if (digitalRead(PIN_BOOT) != LOW || digitalRead(PIN_PWR) != LOW) return false;
    diagAdd(kEvOff, 0, millis() - t0, 0);
    Serial.println("[key] BOOT+PWR hold, power off");
    powerOff();
    return true;  // unreachable
}

// True when a second press of the same key landed inside the window that began
// at `releasedAt`. Waits only for whatever is left of the window, and gives up
// early if the other key is pressed so that press is not held up.
static bool secondTap(int pin, volatile uint32_t &flag, volatile uint32_t &otherFlag,
                      uint32_t releasedAt, uint32_t windowMs) {
    while (flag == 0 && otherFlag == 0 && millis() - releasedAt < windowMs) delay(5);
    const uint32_t at = flag;
    if (at == 0) return false;
    // A press outside the window is a new press; leave it for loop() to handle.
    const int32_t gap = (int32_t)(at - releasedAt);
    if (gap < 0 || gap > (int32_t)windowMs) return false;
    Serial.printf("[key] %s double tap (gap %ld ms)\n", pin == PIN_BOOT ? "BOOT" : "PWR",
                  (long)gap);
    // The second tap is part of the gesture: wait it out and swallow it.
    flag = 0;
    const uint32_t t0 = millis();
    while (digitalRead(pin) == LOW && millis() - t0 < 1000) delay(5);
    return true;
}

// Waits for a key to be released, with a deadline.
//
// The original loop had no timeout: `while (digitalRead(pin) == LOW) delay(10)`.
// If the pin ever reads low continuously -- a stuck key, a wiring fault, or an
// interrupt flag that was consumed without the level being re-read -- that loop
// never returns and the whole device appears dead while the main loop is inside it.
// A key that is genuinely held still gets released long before this deadline.
static void waitRelease(int pin) {
    const uint32_t deadline = millis() + 1000;
    while (digitalRead(pin) == LOW && (int32_t)(deadline - millis()) > 0) delay(10);
    delay(40);
}

static void showNotice(const char *title, const char *detail) {
    uiNotice(canvas, title, detail);
    epdShow(canvas.getBuffer());
    logKeyLatency();
}

static void showPlaying(int number, const char *tag, const char *status) {
    uiPlaying(canvas, number, tag, status);
    epdShow(canvas.getBuffer());
    logKeyLatency();
}

static void showRecording() {
    uiRecording(canvas);
    epdShow(canvas.getBuffer());
    logKeyLatency();
}

static void stageCb(const char *stage, uint8_t step) {
    char label[16];
    const char *s = stage;
    if (stage && !strcmp(stage, "TRANSCRIBING") && cloudAsrChunks() > 1) {
        snprintf(label, sizeof(label), "ASR %d/%d", cloudAsrChunk(), cloudAsrChunks());
        s = label;
    }
    Serial.printf("[stage] %s %u/%d\n", s ? s : "?", (unsigned)step, kPipelineStages);
    uiStage(canvas, currentSerial, s, step, kPipelineStages);
    epdShow(canvas.getBuffer());
}

// Clears userBusy on every exit path, including the early returns.
struct BusyGuard {
    BusyGuard() { userBusy = true; }
    ~BusyGuard() { userBusy = false; }
};

// ---------------------------------------------------------------- ask
//
// Three ways into memory ASK:
//
//   double-tap BOOT     today     fixed "what should I do today"
//   double-tap PWR      week      fixed "next 7 days after today"
//   long-press PWR      voice     hold to talk, release; ASR becomes the question
//
// Voice ASK shares the answer screen with the fixed gestures. Power off is not on
// PWR alone anymore (that fought hold-to-talk); hold BOOT and PWR together instead.
//
// Written in Chinese because the notes are Chinese and the answer follows the
// question's language. An English question produced English answers about Chinese
// notes ("buy M4 screws with cash"), which reads like a translation of the user's own
// life rather than a reply to it.
enum class AskKind { Today = 0, Week = 1 };

static const char *kAskQuestions[] = {
    // Today is dated work only. An open todo with no day (买牛奶, 重读红楼)
    // stays in the TODOS row; this gesture must not treat it as due today.
    "根据这些笔记，我今天有哪些安排？分成两部分说：先说今天时间已经过去的，再说还没到完成时间的，两部分不要混在一起。两部分都要说。有具体时间就必须说出来，包括几点几分，以及凌晨、早上、上午、中午、下午、傍晚、晚上、今晚。没有写日期的待办不要提。如果今天没有任何安排，就直接说没有。",
    // Week: next 7 days after today (tomorrow .. today+7). Excludes today
    // (BOOT covers that) and anything beyond day+7.
    "根据这些笔记，我未来7天有哪些安排？范围是从明天起连续7天，不含今天，也不含7天以后。"
    "按时间顺序列出有截止日期的事情。没有写日期的待办不要提。"
    "如果这7天里没有安排，就直接说没有。",
};
static const int kAskQuestionCount = 2;

// Splits the reply into pages that fit the answer screen.
//
// Two things were wrong with counting a fixed number of characters per page:
//
//   1. Capacity was measured in hanzi cells, so a mostly-ASCII answer was split
//      into six pages where three would do. An ASCII glyph is 8 px against the CJK
//      cell's 16 px, so the same 172 px line holds 21 Latin characters or 10 hanzi.
//
//   2. Cutting on a character boundary still splits words: "and" became "a|nd",
//      "due" became "d|ue". On an e-paper screen with no scrolling, a word broken
//      across a page boundary is the difference between readable and not.
//
// So this measures the actual pixel width and prefers a break at a space. The page
// count is still computed up front, because the header needs it before the first
// page is drawn ("1/4") and there is no way to ask the panel afterwards.
static const int kAskLineW = 176;   // matches ui chrome: EPD_W - 2*12
static const int kAskLines = 5;

// Where the next page begins. Must match uiAsk's row loop: same cjkTakeFit width
// and newline rules. A hand-rolled ASCII=8px walk drifted from proportional
// glyph advances and let answer newlines step y inside one row — stacked ink.
static const char *advancePage(const char *p, int maxW) {
    char chunk[128];
    for (int line = 0; line < kAskLines && p && *p; line++) {
        while (*p == '\n' || *p == '\r') p++;
        if (!*p) break;
        int used = cjkTakeFit(p, chunk, sizeof(chunk), maxW);
        if (used <= 0) break;
        // Empty chunk means a lone newline was consumed by cjkTakeFit.
        if (!chunk[0]) {
            p += used;
            line--;  // do not spend a visual row on a blank break alone
            continue;
        }
        p += used;
        if (*p == '\n' || *p == '\r') {
            if (*p == '\r' && p[1] == '\n') p += 2;
            else if (*p == '\n' && p[1] == '\r') p += 2;
            else p++;
        }
    }
    return p;
}

static int askCountPages() {
    if (!askAnswer[0]) return 1;
    int pages = 0;
    const char *p = askAnswer;
    while (*p && pages < 99) {
        p = advancePage(p, kAskLineW);
        pages++;
    }
    return pages < 1 ? 1 : pages;
}

// Returns a pointer to the first character of page `n` (1-based).
static const char *askPageStart(int n) {
    const char *p = askAnswer;
    for (int i = 1; i < n && *p; i++) p = advancePage(p, kAskLineW);
    return p;
}

static void askDraw(const char *status, int step, int steps, const char *answer) {
    uiAsk(canvas, status, step, steps, answer, askPage, askPages);
    epdShow(canvas.getBuffer());
    logKeyLatency();
}

static void askStageCb(const char *stage, uint8_t step) {
    Serial.printf("[ask] stage %s %u/3\n", stage, (unsigned)step);
    strncpy(askStatus, stage && stage[0] ? stage : "THINKING", sizeof(askStatus) - 1);
    askStatus[sizeof(askStatus) - 1] = 0;
    askStep = step;
    askDraw(askStatus, askStep, 3, "");
}

static void askShowError(const char *why) {
    askAnswer[0] = 0;
    askPages = 1;
    askPage = 1;
    char detail[48];
    snprintf(detail, sizeof(detail), "%s", why && why[0] ? why : "see serial log");
    uiNotice(canvas, "Ask failed", detail);
    epdShow(canvas.getBuffer());
}

// Runs the whole ask: connect, ask, page the reply.
//
// Network handling mirrors captureFromHold: the key wake deliberately skips
// netBegin(), so the station is usually down here and the connect has to happen
// before the request rather than being assumed.
static void askFromMemory(AskKind kind) {
    BusyGuard guard;
    if (audioReady()) audioBeep();

    if ((int)kind < 0 || (int)kind >= kAskQuestionCount) kind = AskKind::Today;
    askKindIndex = (int)kind;
    Serial.printf("[ask] kind=%s\n", kind == AskKind::Week ? "week" : "today");

    // Drop any press edge that arrived while the request was in flight.
    //
    // The ISR keeps recording taps during the 5-15 s this function blocks, and the
    // second tap of the very gesture that opened this screen is often still in the
    // flag. Left there, the next loop pass would read it as a fresh double-tap and
    // fire another request as soon as this one returns -- which looks like the
    // device asking twice for no reason.
    struct EdgeGuard {
        EdgeGuard() { bootPressAt = 0; }
        ~EdgeGuard() {
            bootPressAt = 0;
            pwrPressAt = 0;
        }
    } edgeGuard;

    // Every early exit is logged as well as shown.
    //
    // The screen is the right place for the user, but it is the wrong place to debug
    // from: "it showed an error" does not say which guard fired, and each of these
    // has a completely different fix. One line per branch on the serial log removes
    // the guesswork.
    if (!sdReady()) {
        Serial.println("[ask] bail: no SD card");
        askShowError("No SD card");
        return;
    }
    int stored = countCardNotes();
    Serial.printf("[ask] %d note(s) on the card\n", stored);
    if (stored <= 0) {
        Serial.println("[ask] bail: nothing stored");
        askShowError("no notes stored");
        return;
    }
    if (!keyConfigured()) {
        Serial.println("[ask] bail: no api key");
        askShowError("no api key");
        return;
    }

    askAnswer[0] = 0;
    askPage = 1;
    askPages = 1;

    if (!netOnline()) {
        // CONNECTING is its own stage on the working screen: it is the step most
        // likely to fail, and lumping it in with THINKING made a Wi-Fi problem
        // look like a model problem.
        Serial.println("[ask] offline, connecting first");
        strncpy(askStatus, "CONNECTING", sizeof(askStatus) - 1);
        askStatus[sizeof(askStatus) - 1] = 0;
        askStep = 1;
        page = Page::Ask;
        askDraw(askStatus, askStep, 3, "");
        netConnectAny();
    }
    if (!netOnline()) {
        Serial.println("[ask] bail: still offline after connecting");
        askShowError("no Wi-Fi");
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    page = Page::Ask;
    strncpy(askStatus, "THINKING", sizeof(askStatus) - 1);
    askStatus[sizeof(askStatus) - 1] = 0;
    askStep = 2;
    askDraw(askStatus, askStep, 3, "");

    // One answer file per question, so a stale reply from the other gesture can
    // never be shown: the two are written and read independently.
    const char *answerPath =
        (kind == AskKind::Week) ? "/fieldnote/ask_week.txt" : "/fieldnote/ask_today.txt";
    Serial.println("[ask] sending");
    int rc = cloudAskMemoryOnTask(kAskQuestions[(int)kind], answerPath, askStageCb);
    if (rc != 0) {
        Serial.printf("[ask] failed rc=%d (%s)\n", rc, cloudError());
        askShowError(cloudError());
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    int n = cloudLoadAnswer(answerPath, askAnswer, sizeof(askAnswer));
    Serial.printf("[ask] reply %d bytes\n", n);
    if (n <= 0) {
        askShowError("empty reply");
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    askPages = askCountPages();
    askPage = 1;
    strncpy(askStatus, "READING", sizeof(askStatus) - 1);
    askStatus[sizeof(askStatus) - 1] = 0;
    // READY marks the third segment so the bar completes; the caption switches to
    // FROM MEMORY at the same time and the bar is hidden on that layout.
    askStep = 3;
    page = Page::Ask;

    // Kick TTS cache during the panel refresh; play from SD after present
    // (settle after speech — waiting on settle delayed first audio).
    const bool speak = audioReady() && netOnline();
    if (speak) {
        Serial.println("[ask] speaking (cache during refresh, SD play)");
        askSpeakRc = cloudSpeakTextStreamingStart(askAnswer);
        if (askSpeakRc != 0) {
            Serial.printf("[ask] speak start failed %d\n", askSpeakRc);
        }
    } else {
        Serial.printf("[ask] no playback (audio=%d net=%d)\n", (int)audioReady(),
                      (int)netOnline());
    }

    present();
    if (speak && askSpeakRc == 0) cloudSpeakTextStreamingAllowPlay();

    if (!speak || askSpeakRc != 0) {
        epdSettle();
        return;
    }

    // Join the playback task. This returns only when the last sample has been
    // written (or a key interrupted it), so silence is not mistaken for completion.
    int prc = cloudSpeakTextStreamingWait();
    Serial.printf("[ask] speech finished rc=%d\n", prc);
    epdSettle();

    // Playback treats a key press as "stop talking", so the press that ended it is
    // still sitting in the ISR flag. Without clearing it here, loop() sees a fresh
    // BOOT edge on the very next pass and starts a second ask -- which is exactly
    // what the log showed: two full runs for one double tap.
    bootPressAt = 0;
    pwrPressAt = 0;
    waitRelease(PIN_BOOT);
    waitRelease(PIN_PWR);
}

// Entry point for the console 'A' command: today's answer.
void askFromConsole() { askFromMemory(AskKind::Today); }

// Entry point for the console 'A2' command: the week answer, for testing the second
// gesture without pressing keys.
void askWeekFromConsole() { askFromMemory(AskKind::Week); }

// Hold-to-talk ASK: record while PWR is down, turn speech into a question, answer
// from the notes already on the card. Same answer screen as the fixed gestures.
static void askVoiceFromHold() {
    BusyGuard guard;
    diagAdd(kEvGesture, 5, 0, 0);
    Serial.println("[ask] voice (PWR hold)");

    struct EdgeGuard {
        ~EdgeGuard() {
            bootPressAt = 0;
            pwrPressAt = 0;
        }
    } edgeGuard;

    if (audioReady()) audioBeep();
    if (!sdReady()) {
        askShowError("No SD card");
        settleRelease(PIN_PWR, pwrPressAt, 1000);
        return;
    }
    if (!audioReady()) {
        askShowError("Mic not ready");
        settleRelease(PIN_PWR, pwrPressAt, 1000);
        return;
    }
    int stored = countCardNotes();
    if (stored <= 0) {
        askShowError("no notes stored");
        settleRelease(PIN_PWR, pwrPressAt, 1000);
        return;
    }
    if (!keyConfigured()) {
        askShowError("no api key");
        settleRelease(PIN_PWR, pwrPressAt, 1000);
        return;
    }

    // Listening screen: same black panel as note recording so hold-to-talk is obvious.
    showRecording();
    if (!pwrHeld()) {
        showNotice("Too short", "Hold PWR and speak");
        settleRelease(PIN_PWR, pwrPressAt, 1000);
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    const char *wavPath = "/fieldnote/ask_voice.wav";
    size_t nbytes = audioRecordWhile(pwrHeld, wavPath, kMaxAskVoiceSeconds);
    settleRelease(PIN_PWR, pwrPressAt, 500);
    if (!nbytes) {
        showNotice("Too short", "Hold PWR and speak");
        holdNotice();
        page = Page::Home;
        present();
        return;
    }
    Serial.printf("[ask] voice wav %u bytes\n", (unsigned)nbytes);

    if (!netOnline()) {
        strncpy(askStatus, "CONNECTING", sizeof(askStatus) - 1);
        askStatus[sizeof(askStatus) - 1] = 0;
        askStep = 1;
        page = Page::Ask;
        askDraw(askStatus, askStep, 3, "");
        netConnectAny();
    }
    if (!netOnline()) {
        askShowError("no Wi-Fi");
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    page = Page::Ask;
    strncpy(askStatus, "LISTENING", sizeof(askStatus) - 1);
    askStatus[sizeof(askStatus) - 1] = 0;
    askStep = 1;
    askDraw(askStatus, askStep, 3, "");

    static char question[600];
    int trc = cloudTranscribeOnTask(wavPath, question, sizeof(question));
    if (trc != 0 || !question[0]) {
        Serial.printf("[ask] voice asr failed rc=%d (%s)\n", trc, cloudError());
        askShowError(cloudError()[0] ? cloudError() : "no speech");
        holdNotice();
        page = Page::Home;
        present();
        return;
    }
    Serial.printf("[ask] voice q: %s\n", question);

    askAnswer[0] = 0;
    askPage = 1;
    askPages = 1;
    askKindIndex = 0;  // BOOT double on the answer re-asks today; fine as fallback
    strncpy(askStatus, "THINKING", sizeof(askStatus) - 1);
    askStatus[sizeof(askStatus) - 1] = 0;
    askStep = 2;
    askDraw(askStatus, askStep, 3, "");

    const char *answerPath = "/fieldnote/ask_voice.txt";
    int rc = cloudAskMemoryOnTask(question, answerPath, askStageCb);
    if (rc != 0) {
        Serial.printf("[ask] voice failed rc=%d (%s)\n", rc, cloudError());
        askShowError(cloudError());
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    int n = cloudLoadAnswer(answerPath, askAnswer, sizeof(askAnswer));
    if (n <= 0) {
        askShowError("empty reply");
        holdNotice();
        page = Page::Home;
        present();
        return;
    }

    askPages = askCountPages();
    askPage = 1;
    strncpy(askStatus, "READING", sizeof(askStatus) - 1);
    askStatus[sizeof(askStatus) - 1] = 0;
    askStep = 3;
    page = Page::Ask;

    const bool speak = audioReady() && netOnline();
    if (speak) {
        Serial.println("[ask] voice speaking (cache during refresh, SD play)");
        askSpeakRc = cloudSpeakTextStreamingStart(askAnswer);
        if (askSpeakRc != 0) Serial.printf("[ask] speak start failed %d\n", askSpeakRc);
    }
    present();
    if (speak && askSpeakRc == 0) cloudSpeakTextStreamingAllowPlay();
    if (!speak || askSpeakRc != 0) {
        epdSettle();
        return;
    }
    int prc = cloudSpeakTextStreamingWait();
    Serial.printf("[ask] voice speech finished rc=%d\n", prc);
    epdSettle();
    bootPressAt = 0;
    pwrPressAt = 0;
    waitRelease(PIN_BOOT);
    waitRelease(PIN_PWR);
}

static void captureFromHold() {
    BusyGuard guard;
    if (audioReady()) audioBeep();
    if (!sdReady()) {
        showNotice("No SD card", "Insert a FAT32 card");
        settleRelease(PIN_BOOT, bootPressAt, 1000);
        holdNotice();
        page = Page::Home;
        present();
        return;
    }
    if (!audioReady()) {
        showNotice("Mic not ready", "");
        settleRelease(PIN_BOOT, bootPressAt, 1000);
        holdNotice();
        page = Page::Home;
        present();
        return;
    }
    showRecording();
    if (!bootHeld()) {
        showNotice("Too short", "Hold a little longer");
        settleRelease(PIN_BOOT, bootPressAt, 1000);
        holdNotice();
        page = Page::Home;
        strncpy(recordStatus, "Hold a little longer", sizeof(recordStatus));
        present();
        return;
    }

    // Record under a temp name, then immediately move into pending/ so the note
    // has a stable, traceable name the instant recording stops. Classification
    // later only renames it, so a failed upload never loses the recording.
    int serial = 1;
    char tmpBase[20];
    char baseName[24];
    char path[64];
    bool slotFound = false;
    for (serial = 1; serial <= 999; serial++) {
        snprintf(tmpBase, sizeof(tmpBase), "tmp%03d", serial);
        notePath(path, sizeof(path), Kind::Note, tmpBase, ".wav");
        if (!SD_MMC.exists(path)) { slotFound = true; break; }
    }
    if (!slotFound) {
        // The old loop broke out at 998 with tmp999 still pointing at an
        // existing file, so a full card silently overwrote a recording.
        showNotice("Card full", "No free temp slot");
        delay(1200);
        strncpy(recordStatus, "No free temp slot", sizeof(recordStatus));
        recordStatus[sizeof(recordStatus) - 1] = 0;
        page = Page::Home;
        present();
        return;
    }

    // Capture the wall-clock time before recording starts, so it reflects when
    // the user began speaking rather than when the upload finished.
    char startedAt[18] = "";
    clockNowIso(startedAt, sizeof(startedAt));

    size_t nbytes = audioRecordWhile(bootHeld, path, kMaxNoteSeconds);
    if (!nbytes) {
        showNotice("Too short", "Hold a little longer");
        settleRelease(PIN_BOOT, bootPressAt, 1000);
        holdNotice();
        page = Page::Home;
        strncpy(recordStatus, "Hold a little longer", sizeof(recordStatus));
        present();
        return;
    }

    waitRelease(PIN_BOOT);

    bool staged = stageToPending(tmpBase, baseName, sizeof(baseName)) > 0;
    if (!staged) {
        // Could not even stage it; keep the temp file rather than delete audio.
        // Path construction below must stay on notes/tmp*, not pending/.
        snprintf(baseName, sizeof(baseName), "%s", tmpBase);
        Serial.printf("[note] staging failed, kept %s in notes/\n", baseName);
    }

    // Try to get online before deciding the note has to be queued.
    //
    // A key wake deliberately skips netBegin() so recording starts immediately,
    // which means the station is down even when a known network is right there.
    // Without this the device would queue every note recorded after a key wake,
    // and the user would see "Queued offline" while standing next to their
    // router. One probe is cheap and only runs once per recording.
    // Try every reachable saved network, not just the first match.
    if (!netOnline()) {
        showNotice("Connecting", "");
        netConnectAny();
    }

    if (!netOnline()) {
        // Prefer a pending name when staging worked; otherwise the WAV is still
        // under notes/tmp* and the queue will not see it until it is staged.
        Serial.printf("[note] offline, %s queued\n", baseName);
        // Stash the time so the queue can write it later.
        cloudSetCreatedAt(startedAt);
        showNotice("No Wi-Fi", "Queued");
        delay(900);
        scanAudioFiles();
        page = Page::Home;
        strncpy(recordStatus, "Queued offline", sizeof(recordStatus));
        present();
        return;
    }

    if (!keyConfigured()) {
        Serial.printf("[note] api key missing, %s queued\n", baseName);
        // Same as offline: keep the speaking time for a later drain.
        cloudSetCreatedAt(startedAt);
        showNotice("No API key", "Queued");
        delay(1500);
        scanAudioFiles();
        page = Page::Home;
        strncpy(recordStatus, "No API key", sizeof(recordStatus));
        present();
        return;
    }

    uiStage(canvas, serial, "CONNECTING", 1, kPipelineStages);
    epdShow(canvas.getBuffer());
    Serial.printf("[note] %s serial=%d wav=%u bytes\n", baseName, serial, (unsigned)nbytes);

    // Hand the recording time to the pipeline so meta.json carries it.
    cloudSetCreatedAt(startedAt);

    currentSerial = serial;
    if (staged) pendingPath(path, sizeof(path), baseName, ".wav");
    else notePath(path, sizeof(path), Kind::Note, baseName, ".wav");
    int rc = cloudProcessNoteOnTask(path, baseName, stageCb);
    currentSerial = 1;
    if (rc != 0) {
        showNotice("Cloud failed", cloudError());
        delay(1200);
        strncpy(recordStatus, cloudError(), sizeof(recordStatus) - 1);
        recordStatus[sizeof(recordStatus) - 1] = 0;
        int tries = bumpPendingFailures(baseName);
        Serial.printf("[note] %s kept pending (attempt %d)\n", baseName, tries);
        scanAudioFiles();
        page = Page::Home;
        present();
        return;
    }

    // Success: file it into its box and rename to <kind><NNN>, then show the
    // real box and serial. Filing must happen first: the id on screen has to be
    // the one the file actually got, not the recording-time counter.
    Kind target = kindFromKey(cloudLastKind());
    char filedBase[24] = "";
    int filedSerial = serialOf(baseName);
    if (fileNoteAs(baseName, target, filedBase, sizeof(filedBase)) > 0) {
        filedSerial = serialOf(filedBase);
        strncpy(recordStatus, "Saved", sizeof(recordStatus));
        recordStatus[sizeof(recordStatus) - 1] = 0;
        Serial.printf("[note] filed as %s/%s\n", kindFolder(target), filedBase);
    } else {
        // The cloud calls succeeded but the note is still in pending/. Showing
        // "Saved" and indexing it here created a phantom card while the queue
        // reprocessed the same recording as a duplicate. Leave it pending,
        // count the failure and let queueLoop own the bounded retry.
        snprintf(filedBase, sizeof(filedBase), "%s", baseName);
        Serial.printf("[note] filing failed, kept %s pending\n", filedBase);
        int tries = bumpPendingFailures(baseName);
        Serial.printf("[note] %s filing failure %d recorded\n", baseName, tries);
        strncpy(recordStatus, "Filing failed - will retry", sizeof(recordStatus));
        recordStatus[sizeof(recordStatus) - 1] = 0;
        showNotice("Not saved", "Will retry sync");
        delay(1200);
        scanAudioFiles();
        page = Page::Home;
        present();
        return;
    }

    // Saved card: box name, serial, and the note's title so the result is
    // readable at a glance.
    const char *listTitle = cloudLastTitle();
    if (!listTitle[0]) listTitle = cloudLastTranscript();
    uiSaved(canvas, kindLabel(target), filedSerial, listTitle);
    epdShow(canvas.getBuffer());

    addMemo(filedBase, listTitle[0] ? listTitle : filedBase, target, cloudLastDue(),
            cloudLastSomeday(), cloudLastSummary(), cloudLastTopics(), cloudLastActions(),
            cloudLastFacts(), cloudCreatedAt(), cloudLastDues());
    cloudExpandExtraDues(target, listTitle);
    scanAudioFiles();
    page = Page::Home;
    present();
}

// ---------------------------------------------------------------- idle sleep
//
// When to sleep is decided by USE, not by network state.
//
// The first version keyed the sleep on "no Wi-Fi": the device dropped into deep
// sleep a few seconds after losing its network, then woke on an RTC timer every
// minute to look for it again. That got the power numbers right and the behaviour
// wrong. Wi-Fi and idleness are different things, and every shipping e-ink device
// treats them that way -- reMarkable 2, for instance, enters light sleep after 20
// minutes of *inactivity* and deep sleep after 3 hours, disconnecting Wi-Fi only
// once asleep.
//
// Two concrete failures came from getting this backwards:
//
//   * Losing the hotspot put the device to sleep while the user was holding it,
//     freezing the panel on whatever it last drew.
//   * Coming back to a network meant waiting up to a minute for a timer wake,
//     with the screen showing a stale "no wifi" icon the whole time.
//
// So: stay awake while there is any sign of use, and check the network on a plain
// interval while awake. Sleep only after a stretch with no input at all. Waking
// from sleep is the user's job -- one key press -- which is also how every e-ink
// reader on the market behaves.
//
// Consequence, accepted deliberately: a pending recording is NOT uploaded while
// asleep. Notes sync the next time the device is awake. That is the same
// "sync on purpose" model the e-ink reviews recommend, and it removes the whole
// timer-wake path along with the bugs it carried.

// Idle time before deep sleep. Configurable from the serconsole and stored in NVS;
// the constant is only the fallback used when nothing has been stored.
static const uint32_t kIdleSleepDefaultMs = 3UL * 60UL * 1000UL;
static uint32_t idleSleepMs = kIdleSleepDefaultMs;

// Reads the stored idle timeout, if any.
static void loadIdleSleep() {
    Preferences p;
    if (!p.begin("fieldnote", true)) return;
    uint32_t stored = p.getUInt("idleMs", 0);
    p.end();
    // Clamp to something sane: below a minute the device would sleep while the
    // user is still reading the screen, and above an hour it is not saving much.
    if (stored >= 30000UL && stored <= 3600000UL) idleSleepMs = stored;
}

void setIdleSleepSeconds(uint32_t seconds) {
    if (seconds < 30) seconds = 30;
    if (seconds > 3600) seconds = 3600;
    idleSleepMs = seconds * 1000UL;
    Preferences p;
    if (p.begin("fieldnote", false)) {
        p.putUInt("idleMs", idleSleepMs);
        p.end();
    }
    Serial.printf("[sleep] idle timeout now %lu s\n", (unsigned long)seconds);
}

uint32_t idleSleepSeconds() { return idleSleepMs / 1000UL; }

// Last moment the device saw any use: a key press, a web request, a recording.
static uint32_t lastUseAt = 0;

// Called for any input so the idle timer restarts.
void noteUse() { lastUseAt = millis(); }

static uint32_t idleSecondsNow() { return (millis() - lastUseAt) / 1000UL; }

// How often to re-check the network while awake. Independent of the sleep policy:
// this only decides how quickly a returning hotspot is noticed while the device is
// already awake and being used.
static const uint32_t kNetRecheckMs = 20000;
static uint32_t lastNetCheck = 0;

// ------------------------------------------------------------- session memory
//
// Where the user was, kept across deep sleep.
//
// Deep sleep powers the CPU down completely, so every wake is a cold start: the
// firmware returns to the home screen and whatever page the user was reading is
// gone. The panel still shows that page, though -- e-paper keeps its image with
// no power -- so the device looks like it is showing a note while the software
// believes it is on the home screen. The next key press then redraws the home
// screen and the note vanishes.
//
// The fix is a few bytes of RTC memory: enough to come back to the same page.
// This is the cheap version of what reMarkable does with light sleep (stay
// suspended with RAM intact and resume instantly); it costs no extra current
// beyond the boot that already happens, at the price of a ~0.4 s wake.
//
// Pointers cannot be stored, so only indices are saved; the items arrays are
// rebuilt from the card on restore.
struct NavState {
    uint32_t magic;
    uint8_t page;
    uint8_t homeRow;
    uint8_t menuIndex;
    uint8_t cardKind;
    uint8_t currentBox;
    int16_t cardIndex;
    int16_t listIndex;
    int16_t listScroll;
};

// Bumped whenever the layout of NavState changes, so a stale blob from older
// firmware is ignored instead of being reinterpreted as garbage indices.
static const uint32_t kNavMagic = 0x4E415601;

RTC_DATA_ATTR static NavState savedNav;

static void saveNavState() {
    savedNav.magic = kNavMagic;
    savedNav.page = (uint8_t)page;
    savedNav.homeRow = (uint8_t)homeRow;
    savedNav.menuIndex = (uint8_t)menuIndex;
    savedNav.cardKind = (uint8_t)cardKind;
    savedNav.currentBox = (uint8_t)currentBox;
    savedNav.cardIndex = (int16_t)cardIndex;
    savedNav.listIndex = (int16_t)listIndex;
    savedNav.listScroll = (int16_t)listScroll;
}

// Restores the page the user was on before sleeping. Returns false when there is
// nothing usable to restore, in which case the caller keeps the defaults.
static bool restoreNavState() {
    if (savedNav.magic != kNavMagic) return false;
    // Ask is a real page (after Item in the enum). Rejecting anything past Item
    // made a sleep on the answer screen fail restore and drop back to Home while
    // the panel still showed the Ask image.
    if (savedNav.page > (uint8_t)Page::Ask) return false;
    page = (Page)savedNav.page;
    homeRow = savedNav.homeRow % 3;
    menuIndex = savedNav.menuIndex % kMenuCount;
    cardKind = (Kind)savedNav.cardKind;
    currentBox = (Kind)savedNav.currentBox;
    cardIndex = savedNav.cardIndex;
    listIndex = savedNav.listIndex;
    listScroll = savedNav.listScroll;
    // Rebuild the pointer array for the card view; without this the Item page has
    // titles but no items to step through.
    if (page == Page::Item) loadCardItems();
    return true;
}

// Forgets the stored position. Called on a cold boot so a power cycle always
// starts at the home screen, and so a firmware change cannot revive an old blob.
static void clearNavState() { savedNav.magic = 0; }

// How long the last boot took to reach loop(), and what caused it. Reported by
// the console because the log lines of a wake are usually gone before a host has
// re-attached to the USB port.
static uint32_t bootReadyMs = 0;
static int bootWakeCause = 0;

void setup() {
    // The log must never be able to hold up the device.
    //
    // This port is the chip's built-in USB serial. With the cable in a computer
    // but no program reading the port, every print waited for the host to take
    // the data: up to 2 s per call (20 x 100 ms inside HWCDC::write) once the
    // 256-byte buffer was full. A key press logs four lines, so a press that
    // takes 0.49 s with a monitor attached took 8.0 s without one, and a wake
    // took 6.4 s instead of 0.4 s -- the device looked dead exactly when nobody
    // was watching the log. With a zero timeout a line that does not fit is
    // dropped instead; the buffer is large enough to hold a whole boot log for
    // a monitor that is attached. The console raises the timeout while it
    // answers a command, since a command proves somebody is reading.
    Serial.setTxBufferSize(8192);
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);
    // Why did we wake? Asked first, because it decides how the rest of the boot
    // is paced.
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    // Give the host a moment to attach; without this the first lines are lost
    // when the serial monitor connects after reset. Only on a cold boot: after a
    // deep-sleep wake somebody has just pressed a key and is waiting on it, and
    // 300 ms spent on a serial monitor that is usually not there is 300 ms of
    // the device looking dead.
    if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) delay(300);
    Serial.printf("\n[boot] %s %s\n", kDeviceName, kVersion);
    Serial.printf("[boot] key %s\n", keyConfigured() ? "configured" : "MISSING (edit include/config.h)");
    Serial.printf("[boot] asr=%s llm=%s lang=%s\n", kAsrModel, kLlmModel, kNoteLang[0] ? kNoteLang : "auto");
    Serial.printf("[boot] asr endpoint %s\n", kAsrUrl);

    Serial.printf("[boot] wake=%d\n", (int)cause);

    holdLatch();
    // Sleep leaves the rail latched; releasing the hold hands control back to the
    // normal GPIO so powerOff() can actually cut power.
    gpio_hold_dis((gpio_num_t)PIN_BAT_LATCH);
    gpio_deep_sleep_hold_dis();
    digitalWrite(PIN_BAT_LATCH, HIGH);

    const uint32_t tStart = millis();
    epdBegin();
    const uint32_t tEpd = millis();
    // After a deep-sleep wake the note index comes back from the snapshot taken
    // on the way down, not from a scan of the card.
    storeBegin(cause != ESP_SLEEP_WAKEUP_UNDEFINED);
    // Interrupted notes/tmpNNN.wav stay on the card until the user explicitly
    // stages them (console `u tmp`). Auto-recover on boot used to push half-
    // finished takes into the upload queue without confirmation.
    wifiStoreBegin();
    const uint32_t tStore = millis();
    audioBegin();
    const uint32_t tAudio = millis();

    // Restore the page the user left, or forget it on a cold boot.
    //
    // Only a key wake can restore something: a cold boot has no previous session,
    // and power-off deliberately wipes the record so the device always comes up at
    // the home screen. Restoring before the first present() means the panel is
    // repainted with the page the panel was already showing, so the user sees no
    // change at all between the frame that was frozen on the glass and the one
    // drawn after waking.
    bool keyWake = (cause == ESP_SLEEP_WAKEUP_EXT1);
    // Which key it was. The wake press is handed to loop() as an ordinary press
    // once setup is done -- see the end of this function.
    char wakeKey = 0;
    if (keyWake) {
        const uint64_t pins = esp_sleep_get_ext1_wakeup_status();
        if (pins & (1ULL << PIN_BOOT)) wakeKey = 'b';
        else if (pins & (1ULL << PIN_PWR)) wakeKey = 'p';
    } else if (cause == ESP_SLEEP_WAKEUP_TIMER && testWakeKey) {
        // Console-driven wake test: stands in for a key wake.
        keyWake = true;
        wakeKey = (testWakeKey == 'n') ? 0 : testWakeKey;
    }
    testWakeKey = 0;
    if (wasPoweredOff) {
        // Powering on is not a tap: start at the home screen and do not open
        // whatever row happens to be selected.
        wasPoweredOff = false;
        wakeKey = 0;
        Serial.println("[boot] powered on by PWR");
    }
    if (keyWake && restoreNavState()) {
        Serial.printf("[boot] resumed page %d\n", (int)page);
    } else {
        clearNavState();
    }

    // Network comes up after the page state is settled. A key wake still skips the
    // blocking scan so a press meant to record is not swallowed by a 1.6 s probe;
    // loop() retries on its own interval and starts the server when the station
    // associates. A cold boot needs the server immediately, so it connects now.
    if (!keyWake) netBegin();

    clockBegin();
    lastUseAt = millis();
    loadIdleSleep();
    Serial.printf("[boot] idle sleep %lu s\n", (unsigned long)(idleSleepMs / 1000));
    Serial.printf("[boot] wifi %s sd %s\n", netOnline() ? "online" : "offline", sdReady() ? "ok" : "missing");
    if (netOnline()) Serial.printf("[boot] ip %s\n", netAddress());
    {
        char today[16] = "";
        clockDateIso(today, sizeof(today));
        Serial.printf("[boot] clock %s (%s) %s\n", today[0] ? today : "unknown",
                      clockWeekday(), clockValid() ? "valid" : "no sntp");
    }
    // Draw the restored page, whatever the network is doing.
    //
    // This used to special-case "key wake and no network" into a full-screen
    // "NO WI-FI" notice. That was wrong twice over: a key wake deliberately skips
    // netBegin() so recording can start immediately, which means netOnline() is
    // always false on that path -- so every key press showed the notice even when
    // the router was right there. It also covered up the page restore, so the
    // device looked like it had lost the user's place.
    //
    // The offline state is already visible in the header icon, and the Settings
    // page explains it. A full-screen takeover is not warranted for something the
    // device recovers from by itself within twenty seconds.
    // Cold boot with nothing configured: land on Settings.
    //
    // A device that has never been set up has exactly one useful screen, and it is
    // not the home page -- there is nothing to record into the cloud and no obvious
    // reason for a hotspot to be broadcasting. Opening Settings means the token and
    // the address are on screen from the first frame, so the user can join the
    // hotspot and finish setup without navigating a menu they have not learned yet.
    if (!netAnyProfileSaved()) {
        page = Page::Settings;
    }

    // Paint the restored page -- unless a key is about to be handled. That key's
    // own repaint covers everything this one would, and doing both puts a second
    // half-second refresh between the press and its result. (When nothing on the
    // page has changed since the sleep, the driver skips the repaint anyway.)
    const uint32_t tPaint = millis();
    if (!wakeKey) present();

    // The press that woke the device is a real press.
    //
    // E-paper looks the same asleep as awake, so the user cannot know the device
    // was sleeping: they pressed a key expecting it to do what it always does. A
    // tap is over before the interrupt handler is even attached, so it used to be
    // spent on waking alone -- the screen flashed through a full refresh of the
    // page it was already showing and nothing else happened, and the user had to
    // press again. Raising the edge here lets loop() handle it like any other
    // press; a key that is still held is seen by its level as before.
    if (wakeKey == 'b' && !bootPressAt) bootPressAt = millis();
    if (wakeKey == 'p' && !pwrPressAt) pwrPressAt = millis();

    bootReadyMs = millis();
    bootWakeCause = (int)cause;
    diagAdd(kEvBoot, (uint8_t)esp_reset_reason(), (uint32_t)cause, bootReadyMs);
    Serial.printf("[boot] ready at %lu ms%s\n", (unsigned long)bootReadyMs,
                  wakeKey == 'b' ? ", woken by BOOT" : wakeKey == 'p' ? ", woken by PWR" : "");
    // Where the time went. Kept in the log because a slow wake is felt as a dead
    // key, and the only way to fix one is to know which stage it was.
    Serial.printf("[boot] start %lu, epd %lu, store %lu, audio %lu, net+clock %lu, paint %lu ms\n",
                  (unsigned long)tStart, (unsigned long)(tEpd - tStart),
                  (unsigned long)(tStore - tEpd), (unsigned long)(tAudio - tStore),
                  (unsigned long)(tPaint - tAudio), (unsigned long)(bootReadyMs - tPaint));
    consoleBegin();
}

// Heartbeat switch, toggled by the console 'h' command. Used to tell "the main
// loop is stuck" apart from "the key press is not reaching the GPIO".
bool gLoopHeartbeat = false;

void loop() {
    // How long the previous pass held the loop, and where. A pass that takes long
    // is a pass during which no key is read, so each one is worth a line in the
    // black box. Key handling has its own, higher bar: it legitimately spans the
    // repaint and the wait that tells a tap from a hold or a double tap.
    {
        static uint32_t passStart = 0;
        const uint32_t now = millis();
        if (passStart) {
            const uint32_t total = now - passStart;
            const uint32_t net = loopNetEnd - passStart;
            const uint32_t con = loopConsoleEnd - loopNetEnd;
            const uint32_t rest = total - net - con;
            if (loopPassKey) {
                if (total >= 1500) diagAdd(kEvStall, 4, total, 0);
            } else if (net >= 300) {
                diagAdd(kEvStall, 1, net, 0);
            } else if (con >= 300) {
                diagAdd(kEvStall, 2, con, 0);
            } else if (rest >= 600) {
                diagAdd(kEvStall, 3, rest, 0);
            }
        }
        passStart = now;
        loopNetEnd = loopConsoleEnd = now;
        loopPassKey = false;
    }
    static uint32_t lastBeat = 0;
    if (gLoopHeartbeat && millis() - lastBeat > 1000) {
        lastBeat = millis();
        Serial.printf("[loop] page=%d row=%d menu=%d list=%d total=%d box=%d raw boot=%d pwr=%d idle=%lu\n",
                      (int)page, homeRow, menuIndex, listIndex, boxCount(),
                      (int)currentBox,
                      digitalRead(PIN_BOOT), digitalRead(PIN_PWR),
                      (unsigned long)(millis() - lastUseAt));
    }

    netLoop();
    loopNetEnd = millis();
    clockLoop();
    consoleLoop();
    loopConsoleEnd = millis();

    // Idle sleep. The only condition is that nothing has used the device for a
    // while -- specifically not "the network is down", which is what it used to
    // be. See the note above kIdleSleepDefaultMs for why that distinction matters.
    //
    // Guarded so it never fires mid-recording or mid-upload: a note that is half
    // written is worse than a flat battery.
    bool busy = userBusy || queueBusy() || netPortalOpen();
    if (busy) {
        lastUseAt = millis();
    } else if (millis() - lastUseAt > idleSleepMs) {
        Serial.printf("[sleep] idle %lu s\n", (unsigned long)(idleSleepMs / 1000));
        sleepUntilKey();
    }

    // Re-check the network on an interval while awake.
    //
    // This is what replaces the timer wake: the device notices a returning hotspot
    // without sleeping on a schedule. It runs while awake, so the cost is bounded
    // by how long the user keeps the device on, and the result is visible within
    // one interval instead of "whenever the next timer wake happens".
    //
    // Not while keys are being pressed: the scan blocks this loop for a second or
    // more, and a press that lands in it sits there until the scan is over. A few
    // quiet seconds is a cheap price for never doing that mid-navigation.
    // The attempt runs in steps (netReconnectTick below), so the loop keeps reading
    // the keys throughout. The blocking netConnectAny() used here before held it for
    // 5.1 s with the router in range, and ~3 s every 20 s with no known network.
    if (!netOnline() && !netPortalOpen() && !netReconnectBusy() &&
        millis() - lastNetCheck > kNetRecheckMs && !keyEdgePending()) {
        lastNetCheck = millis();

        // Nothing configured yet: reopen the setup hotspot rather than scanning for
        // networks it has no credentials for. The portal closes itself after five
        // idle minutes, so a device left alone comes back to a state where the user
        // can finish setup without hunting for the Settings page.
        if (!netAnyProfileSaved()) {
            Serial.println("[wifi] still unconfigured, reopening setup portal");
            netStartPortal();
            linkPaintPending = true;
            return;
        }

        // Walk every reachable network so one bad password does not block the rest.
        netReconnectStart();
    }
    if (netReconnectBusy()) {
        int r = netReconnectTick();
        if (r != 0) lastNetCheck = millis();
        if (r > 0) {
            Serial.printf("[wifi] reconnected to \"%s\" at %s\n", WiFi.SSID().c_str(),
                          netAddress());
            linkPaintPending = true;
        }
    }


    // Repaint when the link state changes. Without this the panel kept showing
    // the pre-connection frame (an e-paper keeps its image indefinitely), so a
    // connected device could display "0.0.0.0" until the next key press.
    //
    // Throttled: a failing connection fires several disconnect events per second,
    // each followed by a reconnect attempt, and repainting on all of them would
    // make the panel flicker continuously and wear the display. An event that
    // lands inside the throttle window is remembered rather than discarded, so
    // the final state is always the one drawn.
    if (netTakeLinkChanged()) linkPaintPending = true;
    // Not while a key is waiting: its own repaint shows the new state anyway, and
    // painting here first would put 0.46 s in front of it.
    if (linkPaintPending && !keyEdgePending()) {
        static uint32_t lastLinkPaint = 0;
        uint32_t now = millis();
        if (!lastLinkPaint || (now - lastLinkPaint) > 2000) {
            lastLinkPaint = now;
            linkPaintPending = false;
            if (page == Page::Settings || page == Page::Home) present();
        }
    }

    // Repaint while a network switch is pending, regardless of the current page.
    //
    // Gating this on `page == Page::Settings` meant a switch started from the
    // Settings page and then abandoned (or completed after navigating away) left
    // the panel frozen on "switching network..." even though the device was
    // online. The pending flag is the real condition; the page only decides what
    // gets drawn, and present() handles that.
    if (switchPaintPending) {
        if (millis() - switchPaintAt > 2500) {
            switchPaintAt = millis();
            if (netOnline()) {
                // Link is up: drop the note so the address shows again, then
                // repaint once more so the panel reflects the settled state.
                int idx = wifiActiveProfile();
                WifiProfile active;
                bool matched = idx >= 0 && wifiGetProfile(idx, &active) &&
                               WiFi.SSID() == String(active.ssid);
                if (matched) {
                    Serial.printf("[wifi] switch complete: %s (%s)\n", active.ssid,
                                  netAddress());
                    switchPaintPending = false;
                    settingsNote[0] = 0;
                    if (page == Page::Settings) present();
                }
            }
        }
    }

    // Keep the Settings page honest while a note is showing: the SSID line and
    // the address are both things the driver can change on its own.
    if (page == Page::Settings && settingsNote[0]) {
        static uint32_t lastPaint = 0;
        if (millis() - lastPaint > 4000) {
            lastPaint = millis();
            present();
        }
    }

    // Drain any notes left in pending by an earlier failure or an offline
    // recording. Guarded so it never runs while a manual recording is active.
    if (!queueBusy() && !userBusy) queueLoop();

    // A note was just filed: show SAVED.
    //
    // This has to happen before the finished-drain check below, and that check must
    // not run while more notes are still waiting: it used to fire after every note,
    // repainting the normal page over the SAVED screen. The result was SAVED flashing
    // for a moment and then the home screen appearing mid-batch, as if the queue had
    // finished when it had only done one of two.
    if (!queueBusy() && queueLastSaved()) {
        syncUiActive = true;
        uiSyncProgress(canvas, queueSyncDone(), queueSyncTotal(), "SAVED", 1.0f);
        epdShow(canvas.getBuffer());
        queueClearSaved();
    }

    // Sync UI owns the panel and the queue is empty: restore the normal page.
    //
    // Driven by syncUiActive rather than only queueTakeSyncFinished(): the finished
    // flag is raised once per note, and can already have been consumed, or never set
    // if the last pending note left the queue outside queueLoop (e.g. failed rename
    // elsewhere). Without this, WAITING/SAVING stayed on the panel after the backlog
    // was gone.
    if (syncUiActive && !queueBusy() && queuePending() == 0) {
        syncUiActive = false;
        (void)queueTakeSyncFinished();
        if (!userBusy && (page == Page::Home || page == Page::Menu ||
                          page == Page::List || page == Page::Item ||
                          page == Page::Sync || page == Page::Settings)) {
            present();
        }
    } else if (queuePending() == 0 && queueTakeSyncFinished()) {
        // Drain ended without ever painting Sync UI (or after we already cleared).
        if (!userBusy && (page == Page::Home || page == Page::Menu ||
                          page == Page::List || page == Page::Item ||
                          page == Page::Sync || page == Page::Settings)) {
            present();
        }
    }

    // Between notes the queue is idle for kRetryGapMs with more work still waiting.
    // The progress page from the previous note would otherwise sit there saying
    // "SAVING" while nothing happens; redraw it as waiting so the backlog is still
    // visible and the device does not look stalled.
    if (!queueBusy() && queuePending() > 0 && queueSyncTotal() > 0 &&
        queueSyncDone() < queueSyncTotal()) {
        static uint32_t lastWaitPaint = 0;
        static int shownDone = -1;
        if (queueSyncDone() != shownDone && millis() - lastWaitPaint > 3000) {
            lastWaitPaint = millis();
            shownDone = queueSyncDone();
            // Next note about to start, so the counter points at it and the bar is
            // empty again: the previous note's progress must not carry over.
            int total = queueSyncTotal();
            int current = queueSyncDone() + 1;
            if (current > total) current = total;
            syncUiActive = true;
            uiSyncProgress(canvas, current, total, "WAITING", 0.0f);
            epdShow(canvas.getBuffer());
        }
    }

    // Any key press counts as use, so it postpones idle sleep.
    //
    // The interrupt flag is the primary signal: it is set the moment a key closes,
    // even if the loop was busy drawing. The level check is only a fallback for a
    // key that is down with no press on record.
    const uint32_t bootAt = bootPressAt;
    const uint32_t pwrAt = pwrPressAt;
    if (!bootAt && !pwrAt && digitalRead(PIN_BOOT) == HIGH && digitalRead(PIN_PWR) == HIGH) {
        // Nothing to do for the user, so the panel gets its housekeeping.
        keyResync(PIN_BOOT, bootTrack);
        keyResync(PIN_PWR, pwrTrack);
        epdIdle();
        return;
    }

    // Which key. With both on record, the one pressed first; the other keeps its
    // flag and is handled on the next pass.
    bool isPwr;
    if (bootAt && pwrAt) {
        isPwr = (int32_t)(pwrAt - bootAt) < 0;
    } else if (bootAt || pwrAt) {
        isPwr = pwrAt != 0;
    } else {
        // Level only. Make sure it is a key and not a glitch before acting on it.
        delay(10);
        const bool b = digitalRead(PIN_BOOT) == LOW;
        const bool p = digitalRead(PIN_PWR) == LOW;
        if (!b && !p) return;
        isPwr = p;
        (isPwr ? pwrTrack : bootTrack).down = true;
    }
    noteUse();
    Serial.printf("[key] %s down, page=%d\n", isPwr ? "PWR" : "BOOT", (int)page);
    keyLogInfo = (uint8_t)((isPwr ? 1 : 0) | ((int)page << 1));
    keyHandledAt = millis();
    loopPassKey = true;

    // Power off is both keys together, so PWR long can be hold-to-talk ASK.
    if (digitalRead(PIN_BOOT) == LOW && digitalRead(PIN_PWR) == LOW) {
        bothKeysPowerOff();
    }

    if (isPwr) {
        const uint32_t pressAt = pwrAt ? pwrAt : millis();
        pwrPressAt = 0;
        keyPressedAt = pressAt;

        // Hold → voice ASK (hold to talk). Must be decided before the double-tap
        // window, same order as BOOT.
        if (pwrIsHold(pressAt)) {
            askVoiceFromHold();
            return;
        }

        // Home is the only page where a PWR double tap means something else
        // (ASK week), so its single tap waits for that window. Everywhere else
        // PWR has no double tap: navigation can still act on the press, and the
        // actions that change the world (play, hotspot) wait for the release.
        const Page was = page;
        if (was == Page::Home) {
            if (secondTap(PIN_PWR, pwrPressAt, bootPressAt, releaseTimeOf(pwrTrack, pressAt),
                          kPwrDoubleTapMs)) {
                diagAdd(kEvGesture, 3, 0, 0);
                askFromMemory(AskKind::Week);
                return;
            }
            enterHomeRow();
            present();
            return;
        }

        bool drawn = false;
        switch (page) {
        case Page::Menu:
            openMenuRow();
            break;
        case Page::List:
            playSelected();
            break;
        case Page::Sync:
            playPending();
            break;
        case Page::Item:
            // BACK: previous card, wrapping to the last.
            if (cardTotal > 0) cardIndex = (cardIndex - 1 + cardTotal) % cardTotal;
            break;
        case Page::Ask:
            // BACK through the answer, wrapping to the last page.
            if (askAnswer[0]) {
                if (askPage > 1) askPage--;
                else askPage = askPages;
                askDraw(askStatus, askStep, 3, askPageStart(askPage));
                drawn = true;
            } else {
                // Still working: PWR leaves instead of paging, so a slow request
                // can be abandoned without waiting it out.
                page = Page::Home;
            }
            break;
        case Page::Settings:
            // Toggle the setup portal. Starting it is how the network and API key
            // are configured when there is no network at all; pressing again
            // closes it, so the hotspot does not have to stay up burning power.
            if (netPortalOpen()) {
                Serial.println("[wifi] closing setup portal");
                netStopPortal();
                strncpy(settingsNote, "Hotspot stopped", sizeof(settingsNote));
                settingsNoteAt = millis();
                settingsNoteIsSwitch = false;
            } else {
                Serial.println("[wifi] starting setup portal, join AP 'FieldNote' / 'fieldnote'");
                netStartPortal();
                Serial.printf("[wifi] portal up at %s\n", netStatus());
                strncpy(settingsNote, "Hotspot on 192.168.4.1", sizeof(settingsNote));
                settingsNoteAt = millis();
                settingsNoteIsSwitch = false;
            }
            break;
        default:
            break;
        }
        if (!drawn) present();
        // Swallow the rest of this press so a finger still down cannot also be
        // read as a hold on the next loop pass.
        settleRelease(PIN_PWR, pwrPressAt, 1000);
        return;
    }

    // ---- BOOT ----
    //
    // Everything is timed from the press itself, not from when the loop got here:
    // a key that went down while the panel was repainting has already been held
    // for that long.
    const uint32_t pressAt = bootAt ? bootAt : millis();
    bootPressAt = 0;
    keyPressedAt = pressAt;

    // Up one level, for a hold anywhere but home. Waits the key out afterwards:
    // several of these land on the home screen, where a BOOT that is still down
    // means "record".
    auto upOneLevel = []() {
        switch (page) {
        case Page::Menu: page = Page::Home; break;
        case Page::List:
        case Page::Sync: page = Page::Menu; break;
        case Page::Settings: page = Page::Menu; break;
        case Page::Item: page = Page::Home; break;
        case Page::Ask: page = Page::Home; break;
        default: break;
        }
        present();
        const uint32_t t0 = millis();
        while (sameHold(PIN_BOOT, bootPressAt) && millis() - t0 < 15000) delay(5);
    };

    // Hold, double tap, then single tap -- never the single tap first. BOOT's
    // double tap is ASK on every page that has a single-tap action, so every
    // one of those singles waits for the window.
    const Page was = page;
    if (bootIsHold(pressAt)) {
        diagAdd(kEvGesture, 1, 0, 0);
        Serial.printf("[key] BOOT hold, page=%d\n", (int)was);
        if (was == Page::Home || was == Page::Record) captureFromHold();
        else upOneLevel();
        return;
    }

    if (secondTap(PIN_BOOT, bootPressAt, pwrPressAt, releaseTimeOf(bootTrack, pressAt),
                  kDoubleTapMs)) {
        diagAdd(kEvGesture, 2, 0, 0);
        // From an answer screen, ask the same question again so a stale answer
        // can be refreshed; from anywhere else, today's.
        askFromMemory(was == Page::Ask ? (AskKind)askKindIndex : AskKind::Today);
        return;
    }

    // Confirmed single tap.
    if (was == Page::Record) return;
    if (was == Page::Ask && !askAnswer[0]) return;

    if (was == Page::Settings) {
        // Switch to the next saved network. This is the only way to change
        // networks without a browser, which matters when the current one does
        // not work and no page can be reached.
        //
        // The status line is set from the target profile, not from the driver:
        // WiFi.SSID() keeps reporting the old network until the new association
        // completes, so relying on it would leave the screen looking unresponsive
        // for several seconds after the press.
        int idx = netCycleProfile();
        if (idx >= 0) {
            WifiProfile wp;
            if (wifiGetProfile(idx, &wp)) {
                snprintf(settingsNote, sizeof(settingsNote), "Connecting to %s", wp.ssid);
                settingsNoteAt = millis();
                settingsNoteIsSwitch = true;
                // Arm the repaint loop. Setting the note alone was not enough:
                // the loop keys off this flag, so without it the panel stayed
                // frozen on whatever was drawn before the press.
                switchPaintPending = true;
                switchPaintAt = millis();
            }
        } else {
            strncpy(settingsNote, "No saved networks", sizeof(settingsNote));
            settingsNoteAt = millis();
            settingsNoteIsSwitch = false;
        }
        present();
        return;
    }

    switch (was) {
    case Page::Home:
        homeRow = (homeRow + 1) % 3;
        break;
    case Page::Menu:
        menuIndex = (menuIndex + 1) % kMenuCount;
        break;
    case Page::Item:
        if (cardTotal > 0) cardIndex = (cardIndex + 1) % cardTotal;
        break;
    case Page::List:
    case Page::Sync: {
        int total = nextItemCount();
        if (total > 0) listIndex = (listIndex + 1) % total;
        break;
    }
    case Page::Ask:
        // NEXT. Past the last page wraps to the first: with two keys there is no
        // "next" to disable, and wrapping is less surprising than a dead key.
        askPage = (askPage < askPages) ? askPage + 1 : 1;
        break;
    default:
        break;
    }
    if (was == Page::Ask) askDraw(askStatus, askStep, 3, askPageStart(askPage));
    else present();
}

// ------------------------------------------------------------ console hooks
//
// Simulated key presses, for driving the UI from a host.
//
// The pin itself is pulled low through its open-drain output, which is
// electrically what the button does: the same falling edge reaches the same
// interrupt handler and every digitalRead() in the firmware sees the same level.
// Nothing in the key handling knows the difference, so what this exercises is
// the real path, not a parallel one. It runs on its own task because the main
// loop is blocked inside a panel refresh for most of a key press, and the
// second tap of a double tap has to land while it is.
//
//   b  BOOT tap, 120 ms      p  PWR tap, 120 ms      ,  pause 0.3 s
//   n  BOOT tap, 300 ms      m  PWR tap, 300 ms      B  BOOT hold, 0.7 s
//
// The 300 ms taps are the ones to measure with: that is how long a finger
// actually keeps a key down, and it matters, because anything that waits for
// the release before acting is 300 ms slower in the hand than on the bench.
//
// There is deliberately no long PWR: that powers the device off, and nothing on
// the host side can turn it back on.
static char simSeq[24];
static volatile bool simRunning = false;

static void simPress(int pin, uint32_t holdMs) {
    gpio_set_level((gpio_num_t)pin, 0);
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT_OUTPUT_OD);
    vTaskDelay(pdMS_TO_TICKS(holdMs));
    gpio_set_level((gpio_num_t)pin, 1);
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT);
}

static void simTask(void *) {
    for (const char *p = simSeq; *p; p++) {
        switch (*p) {
        case 'b': simPress(PIN_BOOT, 120); break;
        case 'p': simPress(PIN_PWR, 120); break;
        case 'n': simPress(PIN_BOOT, 300); break;
        case 'm': simPress(PIN_PWR, 300); break;
        case 'B': simPress(PIN_BOOT, 700); break;
        case ',': vTaskDelay(pdMS_TO_TICKS(300)); continue;
        default: continue;
        }
        vTaskDelay(pdMS_TO_TICKS(130));
    }
    simRunning = false;
    vTaskDelete(nullptr);
}

void simulateKeys(const char *seq) {
    if (simRunning) {
        Serial.println("[sim] busy");
        return;
    }
    for (const char *p = seq; *p; p++) {
        if (!strchr("bpnmB,", *p)) {
            Serial.println("[sim] usage: K <keys>   b/n=BOOT tap 120/300 ms  p/m=PWR tap  B=BOOT hold  ,=pause");
            return;
        }
    }
    snprintf(simSeq, sizeof(simSeq), "%s", seq);
    simRunning = true;
    Serial.printf("[sim] keys \"%s\"\n", simSeq);
    if (xTaskCreate(simTask, "simkeys", 3072, nullptr, 3, nullptr) != pdPASS) {
        simRunning = false;
        Serial.println("[sim] task failed");
    }
}

// One line describing where the UI is, for a host script following along.
void printUiState() {
    Serial.printf("[state] page=%d row=%d menu=%d list=%d/%d card=%d/%d ask=%d/%d "
                  "bootReady=%lums wake=%d idle=%lus\n",
                  (int)page, homeRow, menuIndex, listIndex, nextItemCount(), cardIndex,
                  cardTotal, askPage, askPages, (unsigned long)bootReadyMs, bootWakeCause,
                  (unsigned long)((millis() - lastUseAt) / 1000));
}
