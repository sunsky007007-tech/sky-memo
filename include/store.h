#pragma once
#include <Arduino.h>

static const int kMaxItems = 48;
static const int kTitleLen = 72;
static const int kSummaryLen = 192;
static const int kTopicsLen = 96;
static const int kActionsLen = 512;  // paired with dues[] (e.g. 10 punch rows)
static const int kFactsLen = 256;
static const int kDuesLen = 400;

// The four boxes from the filing decision tree. `note` is the catch-all for
// reference material. The string form is what the LLM returns and what the
// folder name is derived from.
enum class Kind { Calendar, Todo, Note, Any };

const char *kindKey(Kind k);        // "calendar" / "todo" / "note"
const char *kindFolder(Kind k);     // "calendar" / "todos" / "notes"
const char *kindLabel(Kind k);      // "CALENDAR" / "TODOS" / "NOTES"
Kind kindFromKey(const char *key);  // unknown -> Kind::Note

struct MemoItem {
    char file[24];   // base name without extension, e.g. "note005"
    char title[kTitleLen];
    char created[18];  // "2026-11-14T01:23", when the recording was made
    char due[20];    // earliest ISO due; empty when none
    // Derived from meta actions[{due,action}]: newline-separated ISO dues,
    // aligned 1:1 with actions[]. Also accepts legacy top-level dues[].
    char dues[kDuesLen];
    char summary[kSummaryLen];  // one sentence from the LLM
    char topics[kTopicsLen];    // comma-separated tags
    // Newline-separated labels from actions[].action (aligned with dues[]).
    char actions[kActionsLen];
    char facts[kFactsLen];      // newline-separated, reference only
    uint16_t doneMask;  // bit i = occurrence i Done (actions[i] / dues[i])
    bool someday;
    Kind kind;
};

// meta.json primary schedule is actions:[{due,action},...], loaded into the
// aligned dues[] + actions[] buffers. Helpers for Today / Tasks / Ask / web.
int memoNlFieldCount(const char *s);
bool memoNthNlField(const char *s, int idx, char *out, size_t n);
bool memoOccurrencesPaired(const MemoItem *m);
int memoOccurrenceCount(const MemoItem *m);
bool memoNthOccurrence(const MemoItem *m, int idx, char *dueOut, size_t dueN,
                       char *actOut, size_t actN);

// Mounts the card and builds the note index. With `resume` set (a deep-sleep
// wake) the index is first looked for in the snapshot storeSuspend() left, which
// takes milliseconds instead of the seconds a scan of the card does.
void storeBegin(bool resume = false);

// Saves the index for the next wake. Call just before deep sleep.
void storeSuspend();

// Number of entries filed under `kind`. Kind::Any counts everything.
int memoCount(Kind kind = Kind::Any);
const MemoItem *memoAt(Kind kind, int index);

bool addMemo(const char *file, const char *title, Kind kind, const char *due = "",
             bool someday = false, const char *summary = "", const char *topics = "",
             const char *actions = "", const char *facts = "", const char *created = "",
             const char *dues = "");

// True when `due` or any `dues` entry falls on the given YYYY-MM-DD.
bool memoActiveOnDate(const MemoItem *m, const char *isoDate);

// Ticks or unticks one action of a note and persists the change.
//
// Open/Done for the web & phone Today/Tasks UI. Stored in <base>.done as a
// decimal bitmask. Bit i means occurrence i is Done: preferably actions[i]
// paired with dues[i]; legacy timed-only notes use dues[i]. Kept out of
// meta.json so a rewrite cannot trash fields.
bool toggleAction(const char *base, Kind kind, int actionIndex);

// Reads the persisted Open/Done mask for a note (0 = all Open).
uint16_t doneMaskOf(const char *base, Kind kind);

bool sdReady();
const char *sdRoot();

// Full path for a note file. `ext` includes the dot, e.g. ".wav".
void notePath(char *out, size_t n, Kind kind, const char *base, const char *ext);

// Moves every file belonging to `base` from the flat directory (or wherever it
// currently is) into the folder for `kind`. Safe to call when files are already
// in place. Returns the number of files moved.
int noteFileKind(const char *base, char *outKind, size_t n);
int moveNoteToKind(const char *base, Kind kind, Kind from = Kind::Any);

// Next free serial within a box, i.e. one past the highest number in use.
// The name scheme is <kind><NNN>: calendar001, todo003, note012.
int nextSerialForKind(Kind kind);

// Files a note into its box: picks the next serial for `kind`, moves the files
// out of staging and renames them to <kind><NNN>. Searches the pending folder,
// the three box folders and the legacy flat root for the source. Writes the new
// base name into outBase. Returns the serial used, or -1 on failure.
int fileNoteAs(const char *fromBase, Kind kind, char *outBase, size_t n);

// ---------------------------------------------------------------- pending
//
// A recording is staged in /fieldnote/pending before anything is uploaded. The
// name is stable from the moment recording stops, so a note is traceable even
// if the upload never happens. Classification afterwards only renames it.
//
//   pending001.wav  -> calendar004.wav   on success
//   pending001.wav  -> failed001.wav     after too many failed attempts

void pendingPath(char *out, size_t n, const char *base, const char *ext);

// Moves a freshly recorded temp note into the pending folder and gives it a
// pendingNNN name. Writes the new base into outBase. Returns the serial or -1.
int stageToPending(const char *tmpBase, char *outBase, size_t n);

// How many times processing this pending note has failed.
int pendingFailures(const char *base);

// Records one more failure. Returns the new count.
int bumpPendingFailures(const char *base);

// Renames a pending note to failedNNN so it stops retrying forever.
int markPendingFailed(const char *base, char *outBase, size_t n);

// Collects pending base names, sorted by serial. Returns how many there are.
int listPending(char out[][24], int maxOut);

// Number of pending notes waiting to be uploaded.
int pendingCount();

// Renames existing notes to the <kind><NNN> scheme without moving them. Used
// once to bring an older card in line; returns how many were renamed.
int renameToKindScheme();

// Migrates everything in the old flat layout into per-kind folders. Uses each
// note's meta.json to decide the destination and defaults to `notes`.
// Returns how many notes were moved.
int migrateFlatFiles();

// Deletes files for one kind (or all kinds when Kind::Any). audio removes .wav,
// sidecars removes .txt/.json/.asr.json/.meta.json.
int deleteNoteFiles(bool audio, bool sidecars, Kind kind = Kind::Any);

// Rebuilds the in-RAM list by scanning the three folders.
int scanAudioFiles();

// Names of real notes in one box, read from the card and sorted by serial.
// Skips tts.wav, ask clips, and anything that is not <kind><digits>.wav.
// Returns how many names were written, at most maxOut.
int listKindAudio(Kind kind, char names[][24], int maxOut);

// How many real notes are on the card, across calendar, todos, and notes.
int countCardNotes();

// Fills one note from its files on the card (meta.json, transcript, .done).
// Does not use the in-RAM list, so it still works after that list is full.
bool loadNoteMeta(Kind kind, const char *stem, MemoItem *out);

void listNoteFiles(Print &out);
void dumpNoteFile(Print &out, const char *name, size_t maxBytes);
void parseAsrFile(Print &out, const char *name);

// Resolves a bare filename (e.g. "calendar004.wav") to its full path, searching
// the pending folder, the three box folders and the legacy root. Used by the web
// server to stream audio and serve downloads without knowing the layout.
bool resolveNoteFile(const char *name, char *out, size_t n);

// Deletes every file belonging to one note. Returns how many were removed.
int deleteNote(const char *base, Kind kind);

// Extracts the numeric part of a note name: "calendar004" -> 4, "pending012" -> 12.
// Exposed so the UI can show the serial from the filename rather than the row
// position, keeping screen and card consistent after deletions.
int serialOf(const char *base);

// Upcoming commitments (due today or later) and open todos, for the home
// screen counters. `kindKeyName` is "calendar" or "todo".
int todayCount(const char *kindKeyName);

// Today's items for a kind, in list order. Used by the home-screen drill-down
// so the counters can be opened and stepped through. Returns the number of
// items written into `out`, at most maxOut.
int todayItems(Kind kind, const MemoItem **out, int maxOut);
