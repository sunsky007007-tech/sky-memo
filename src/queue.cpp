#include "queue.h"
#include "cloud.h"
#include "net.h"
#include "store.h"

#include <Arduino.h>
#include <SD_MMC.h>

static bool busy = false;
static uint32_t lastAttempt = 0;

// Set when a drain finishes, so the main loop restores the normal screen.
//
// The progress page is painted from inside the upload wait loop, which exits as soon
// as the pipeline returns. Without this flag the panel stayed on the last stage
// ("ORGANIZING") forever: nothing repaints after the queue drains, so the device
// looked hung on a step that had already completed.
static volatile bool syncFinished = false;

// Progress of the note currently being processed, for the display.
//
// Written from the pipeline task through the stage callback and read by the main
// loop, so these are plain volatiles rather than anything more elaborate: the values
// are one word each, the worst case is the display showing a status one note stale.
static volatile int syncDone = 0;
static volatile int syncTotal = 0;
static volatile uint8_t syncStageStep = 0;

// Set for a moment after a note is filed, so the progress screen can show SAVED.
// Cleared at the start of the next note.
static volatile bool syncJustSaved = false;

int queueSyncDone() { return syncDone; }
int queueSyncTotal() { return syncTotal; }
bool queueLastSaved() { return syncJustSaved; }
void queueClearSaved() { syncJustSaved = false; }

// Human-readable stage for the progress screen.
const char *queueSyncStage() {
    if (syncJustSaved) return "SAVED";
    switch (syncStageStep) {
    case 1: return "UPLOADING";
    case 2:
        // Long notes: show which slice is in flight so a multi-minute ASR does
        // not look frozen on a single TRANSCRIBING label.
        if (cloudAsrChunks() > 1) {
            static char buf[16];
            snprintf(buf, sizeof(buf), "ASR %d/%d", cloudAsrChunk(), cloudAsrChunks());
            return buf;
        }
        return "TRANSCRIBING";
    case 3: return "ORGANIZING";
    case 4: return "SAVING";
    default: return "SYNCING";
    }
}

// Called by the pipeline on its own task. Deliberately only sets a variable: drawing
// from here would touch the panel from the wrong task and with a 28 KB stack.
static void onStage(const char *stage, uint8_t step) {
    syncStageStep = step;
    Serial.printf("[queue] stage %s (%u)\n", stage ? stage : "?", (unsigned)step);
}

// Space retries out so a permanently failing note cannot hammer the API (and
// burn tokens) on every loop iteration.
static const uint32_t kRetryGapMs = 30000;

bool queueBusy() { return busy; }

int queuePending() { return pendingCount(); }

// Completes a pending note that already has .meta.json (ASR+LLM done earlier)
// by renaming only — no cloud calls. Returns:
//   1  filed into a box
//   0  no meta yet (caller should run the pipeline)
//  -1  meta present but rename failed (caller bumps failures)
static int fileReadyPending(const char *base) {
    MemoItem note;
    if (!loadPendingMeta(base, &note)) return 0;

    Kind target = note.kind;
    if (target != Kind::Calendar && target != Kind::Todo && target != Kind::Note) {
        target = Kind::Note;
    }
    syncStageStep = 4;  // SAVING — the only step left
    char filed[24] = "";
    if (fileNoteAs(base, target, filed, sizeof(filed)) <= 0) {
        Serial.printf("[queue] %s rename-only failed (meta already present)\n", base);
        return -1;
    }
    Serial.printf("[queue] %s -> %s/%s (rename only, skipped ASR/LLM)\n", base,
                  kindFolder(target), filed);
    addMemo(filed, note.title[0] ? note.title : filed, target, note.due, note.someday,
            note.summary, note.topics, note.actions, note.facts, note.created, note.dues);
    cloudExpandExtraDues(target, note.title);
    return 1;
}

// Processes one pending note. Returns true when the queue should keep going.
static bool processOne() {
    char names[16][24];
    int n = listPending(names, 16);
    if (n <= 0) return false;

    // Oldest first, so a backlog drains in recording order.
    const char *base = names[0];
    int tries = pendingFailures(base);

    if (tries >= kMaxTries) {
        char failed[24];
        if (markPendingFailed(base, failed, sizeof(failed)) > 0) {
            Serial.printf("[queue] %s gave up after %d tries -> %s\n", base, tries, failed);
        }
        return true;
    }

    char wav[80];
    pendingPath(wav, sizeof(wav), base, ".wav");
    if (!SD_MMC.exists(wav)) {
        // Orphaned sidecars with no audio; drop the record so it stops looping.
        Serial.printf("[queue] %s has no wav, skipping\n", base);
        bumpPendingFailures(base);
        return true;
    }

    // If a previous pass already paid for ASR+LLM but fileNoteAs failed, only
    // retry the rename. Needs no network and must not re-bill the APIs.
    int filedOnly = fileReadyPending(base);
    if (filedOnly == 1) {
        syncJustSaved = true;
        return true;
    }
    if (filedOnly < 0) {
        int now = bumpPendingFailures(base);
        Serial.printf("[queue] %s filing retry failed (%d/%d)\n", base, now, kMaxTries);
        return true;
    }

    if (!netOnline() || !keyConfigured()) return false;

    // .txt means ASR already finished (LLM may still be missing). Skip the
    // upload/ASR bill and only re-run organizing when needed.
    char txt[80];
    pendingPath(txt, sizeof(txt), base, ".txt");
    const bool skipAsr = SD_MMC.exists(txt);

    Serial.printf("[queue] retrying %s (attempt %d%s)\n", base, tries + 1,
                  skipAsr ? ", skip ASR" : "");
    syncStageStep = skipAsr ? 3 : 1;
    // Drop any sticky recording timestamp from a previous note. Without this,
    // cloudProcessNote keeps the last createdAt (it only reloads when empty) and
    // relative dates for note N+1 resolve against note N's day.
    cloudSetCreatedAt("");
    int rc = cloudProcessNoteOnTask(wav, base, onStage, skipAsr);
    if (rc != 0) {
        int now = bumpPendingFailures(base);
        Serial.printf("[queue] %s failed (%d/%d): %s\n", base, now, kMaxTries, cloudError());
        return true;
    }

    // Filed: rename into the box the LLM chose.
    Kind target = kindFromKey(cloudLastKind());
    char filed[24] = "";
    if (fileNoteAs(base, target, filed, sizeof(filed)) > 0) {
        Serial.printf("[queue] %s -> %s/%s\n", base, kindFolder(target), filed);
        addMemo(filed, cloudLastTitle()[0] ? cloudLastTitle() : filed, target, cloudLastDue(),
                cloudLastSomeday(), cloudLastSummary(), cloudLastTopics(), cloudLastActions(),
                cloudLastFacts(), cloudCreatedAt(), cloudLastDues());
        cloudExpandExtraDues(target, cloudLastTitle());
    } else {
        // ASR + LLM already succeeded, but the note is still in pending/. Do not
        // report success: without a failure bump this note would be retried every
        // 30 s forever. Next pass hits fileReadyPending() and renames only.
        int now = bumpPendingFailures(base);
        Serial.printf("[queue] %s filed but rename failed (%d/%d), kept pending\n",
                      base, now, kMaxTries);
        return true;
    }
    // One note done. Flag it so the progress screen can show SAVED rather than
    // jumping straight from SAVING to the next item, which looked like the final
    // step never happened.
    syncJustSaved = true;
    return true;
}

void queueLoop() {
    if (busy) return;
    // Nothing to do unless there is a connection and a key.
    if (!netOnline() || !keyConfigured()) return;
    if (pendingCount() <= 0) return;

    uint32_t now = millis();
    if (lastAttempt && (now - lastAttempt) < kRetryGapMs) return;
    lastAttempt = now;

    busy = true;
    // Start a new batch only when this is not a continuation.
    //
    // queueLoop runs once per note with a 30 s gap between, so resetting the totals
    // here on every pass made each note look like its own batch: the second of two
    // read "1 / 1", and the counter restarted instead of advancing. A batch is
    // "still work left from the batch I started", which is exactly the condition
    // below.
    if (syncTotal <= 0 || syncDone >= syncTotal) {
        syncTotal = pendingCount();
        syncDone = 0;
    }
    syncStageStep = 1;
    // One per pass, not two.
    //
    // Processing a note is a blocking audio upload plus two API round trips: about
    // 20 s for a short note, a minute for a long one. Draining two in a row meant the
    // main loop could be unavailable for over a minute, during which the browser gets
    // no response at all and the keys do nothing. One per pass at least returns to
    // loop() between notes, and the retry gap spaces the rest out.
    bool progressed = processOne();
    if (progressed && pendingCount() < syncTotal) syncDone = syncTotal - pendingCount();
    scanAudioFiles();
    busy = false;
    syncStageStep = 0;
    // Ask for a repaint so the progress screen does not outlive the work it describes.
    syncFinished = true;
}

// True once per finished drain. Consumed by the caller.
bool queueTakeSyncFinished() {
    if (!syncFinished) return false;
    syncFinished = false;
    return true;
}
