#pragma once
#include <Arduino.h>

// Compact on-screen catalog row (IndexNote), not a full MemoItem (~1.6 KB).
// Authoritative copy lives on SD as `/fieldnote/.catalog.idx` (CrossPoint-style).
// PSRAM holds a grow-on-demand working cache of that catalog + rrule pool.
// Long fields stay in meta.json and are read when a page actually needs them.
// Absolute caps are safety rails (PSRAM / uint16 ruleAt), not a planned ceiling.
static const int kMaxItems = 32767;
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
    uint16_t doneMask;  // unused for ticks (legacy); Open/Done is due-keyed in .done
    bool someday;
    Kind kind;
};

// One recurrence in the RAM pool. 24 bytes, aligned. "Does this fall on a
// given day?" is computed from these fields, so a daily rule still matches
// after the first fortnight and after a sleep snapshot.
// freq: 0 once, 1 daily, 2 weekly, 3 monthly, 4 yearly.
// byday_mask bit0 = Sunday .. bit6 = Saturday. hour/minute -1 = all-day or fuzzy.
// count 0 and until_ts 0 both mean "no limit".
// fuzzy_period: 0 none, 1 MORNING, 2 NOON, 3 AFTERNOON, 4 EVENING, 5 NIGHT.
struct RruleIndex {
    uint32_t dtstart_ts;
    uint32_t until_ts;
    uint16_t interval;
    uint16_t count;
    uint8_t freq;
    uint8_t byday_mask;
    int8_t byday_nth;
    int8_t bymonthday;
    uint8_t bymonth;
    int8_t bysetpos;
    int8_t hour;
    int8_t minute;
    uint8_t fuzzy_period;
    uint8_t task_idx;
};

static const int kMaxRules = 65535;  // IndexNote.ruleAt is uint16_t
static const int kRulesPerNote = 12;

// One row of the e-paper catalog. The rules themselves live in one pool;
// `ruleAt`/`nRules` point into it. `due` is the next time to show.
struct IndexNote {
    char file[20];
    char title[64];
    char due[20];
    char created[18];  // recording time, "YYYY-MM-DDTHH:MM"
    uint16_t ruleAt;
    uint16_t doneMask;
    uint16_t durSec;  // wav length in seconds, stored in .catalog.idx
    uint8_t kind;
    uint8_t someday;
    uint8_t nRules;
};

// Compact recurrence rule for Calendar web (not stored on every MemoItem —
// that blew the 48-note RAM budget and the loopTask stack).
struct RepeatRule {
    bool valid;
    char freq[12];  // "daily" | "weekly" | "monthly" | "yearly"
    char from[11];
    char until[11];
    char times[48];  // newline-joined HH:MM; empty = all-day
    char action[kTitleLen];
    char byDay[28];      // comma-joined MO..SU for weekly; else empty
    char monthdays[24];  // comma-joined 1..31 for monthly (multi-day)
    char dates[40];      // comma-joined MM-DD for yearly (multi-date)
    int monthday;  // legacy single day; 0 when monthdays/dates used
    int month;     // legacy single month for yearly; else 0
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
const IndexNote *memoAt(Kind kind, int index);
const IndexNote *indexNoteByFile(const char *file);

// Calendar date match from rrule_set (RAM catalog), not from expanded dues[].
bool indexActiveOnDate(const IndexNote *it, const char *isoDate);
bool indexHasOccurrenceAfter(const IndexNote *it, const char *isoDate);
// True when any rrule hits a day in (fromDate+1 .. fromDate+days), inclusive.
// Used by Ask Week: "未来7天" = tomorrow through today+7, never today.
bool indexHasOccurrenceInNextDays(const IndexNote *it, const char *fromDate, int days);
int indexHitsOnDate(const IndexNote *it, const char *isoDate, char dues[][20], int maxOut);
// Collect dues for fromDate+1 .. fromDate+days (chronological). Returns count.
int indexHitsInNextDays(const IndexNote *it, const char *fromDate, int days,
                        char dues[][20], int maxOut);

bool addMemo(const char *file, const char *title, Kind kind, const char *due = "",
             bool someday = false, const char *summary = "", const char *topics = "",
             const char *actions = "", const char *facts = "", const char *created = "",
             const char *dues = "");

// True when this note has a calendar rrule that hits YYYY-MM-DD.
bool memoActiveOnDate(const MemoItem *m, const char *isoDate);

// Open/Done for web Today/Tasks. Stored in <base>.done as newline-separated
// occurrence keys (YYYY-MM-DD or YYYY-MM-DDTHH:MM) from rrule hits. Kept out
// of meta.json so a rewrite cannot trash ticks.
bool occurrenceIsDone(const char *base, Kind kind, const char *dueIso);
bool toggleOccurrence(const char *base, Kind kind, const char *dueIso);
// Mark one occurrence done (no toggle-off). True when the key was newly added.
bool markOccurrenceDone(const char *base, Kind kind, const char *dueIso);

// Legacy decimal bitmask reader (always 0 for new files). Kept so older call
// sites compile; new UI must use occurrenceIsDone.
uint16_t doneMaskOf(const char *base, Kind kind);
bool toggleAction(const char *base, Kind kind, int actionIndex);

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

// Manually stages notes/tmpNNN.wav (interrupted takes) into pending/.
// Not called on boot: the user must confirm (console `u tmp` or the web UI)
// before upload. Returns how many were staged; call scanAudioFiles() afterwards.
int recoverTempRecordings();

// Lists interrupted notes/tmpNNN stems (without .wav), newest-ish disk order.
int listTempRecordings(char out[][24], int maxOut);

// Stages one tmp stem into pending/. Returns the pending serial, or -1.
int stageTempRecording(const char *tmpBase, char *outPending, size_t n);

// How many times processing this pending note has failed.
int pendingFailures(const char *base);

// Records one more failure. Returns the new count.
int bumpPendingFailures(const char *base);

// Renames a pending note to failedNNN so it stops retrying forever.
int markPendingFailed(const char *base, char *outBase, size_t n);

// Collects pending base names, sorted by serial. Returns how many there are.
// Auto-queue only — does not include failed*.
int listPending(char out[][24], int maxOut);

// Number of pending notes waiting to be uploaded.
int pendingCount();

// Sync screen / web: pending* first, then failed* (given-up recordings that
// still have audio on the card). Queue draining still uses listPending only.
int listSyncQueue(char out[][24], int maxOut);
int syncQueueCount();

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

// Reads only the optional meta.repeat object. Used by the Calendar page so it
// can paint every day in from..until without embedding hundreds of dues.
bool loadNoteRepeat(Kind kind, const char *stem, RepeatRule *out);

// Projects a filing document that contains "tasks" into the aligned due /
// dues / actions buffers the Today list already reads. Returns false when
// the document has no tasks array (legacy actions/repeat notes).
bool projectTasksBody(const String &body, char *due, size_t dueN, char *dues, size_t duesN,
                      char *actions, size_t actionsN);

// Calendar paint for notes filed with tasks[]. Recurring tasks become one
// RepeatRule each (capped at maxOut). One-shot tasks are newline-joined into
// shotDues/shotActs. *hasTasks is set when the array is present, including
// when it is empty. Returns the number of recurring rules.
int loadNoteSchedules(Kind kind, const char *stem, RepeatRule *out, int maxOut,
                      char *shotDues, size_t shotDuesN, char *shotActs, size_t shotActsN,
                      bool *hasTasks);

// Newline-joined tasks[].human_readable_summary from meta.json. Used by the
// Memories card so a recurring note shows one line per logical task instead of
// every expanded occurrence. Returns how many non-empty summaries were copied.
int loadTaskHumanSummaries(Kind kind, const char *stem, char *out, size_t n);

// Reads /fieldnote/pending/<base>.meta.json into a MemoItem. Used when ASR+LLM
// already succeeded but fileNoteAs failed: the queue can rename without calling
// the cloud again. Returns false when the sidecar is missing or unreadable.
bool loadPendingMeta(const char *base, MemoItem *out);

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

// Home TODAY counters. `calendar` counts every calendar task that falls on
// today (one rrule / one-shot per hit, matching web Today rows). `todo` counts
// every undated todo task (dtstart null / no schedule), one per tasks[] row.
int todayCount(const char *kindKeyName);

// Today's notes of a kind (one row per note). Web Today uses this as the
// calendar candidate set, then splits each note into per-task rows.
int todayItems(Kind kind, const IndexNote **out, int maxOut);

// One calendar task that falls on today, or one undated todo task.
// `itemAt` indexes the RAM catalog. `due` is empty for undated todos.
struct TodayTask {
    uint16_t itemAt;
    char due[20];
};

// Undated todo tasks for Home TODOS drill-down (same set as todayCount("todo")).
int fillUndatedTodoTasks(TodayTask *out, int maxOut);

const IndexNote *indexNoteAt(int i);
const RruleIndex *indexRuleAt(const IndexNote *it, int i);

// Wav length in seconds from the catalog. 0 when the file is empty or unknown.
int indexWavDurationSec(const char *file);

// One rrule / one-shot against YYYY-MM-DD. Writes due as YYYY-MM-DD or
// YYYY-MM-DDTHH:MM when the rule carries a clock time.
bool indexRuleHitsDate(const RruleIndex *r, const char *isoDate);
void indexRuleDueOnDate(const RruleIndex *r, const char *isoDate, char *out, size_t n);
// First due on or after fromDay (inclusive). False when none within maxDays.
bool indexRuleNextDue(const RruleIndex *r, const char *fromDay, char *out, size_t n,
                      int maxDays = 366);
// First incomplete due for a series, walking from the rule start (skips keys
// already in <base>.done). Used by web Tasks advance-on-click.
bool indexRuleFirstOpenDue(const RruleIndex *r, const char *base, Kind kind, char *out,
                           size_t n, int maxDays = 4000);

// Fills today's calendar tasks, sorted by due. Same hit rule as web Today:
// every calendar task on the card whose date is today. Returns the count.
int fillTodayCalendarTasks(TodayTask *out, int maxOut);

// Upcoming calendar task instances from rrules (not the 16-row dues window).
// Days covered: today .. today+daySpan-1. Sorted by due. Caps at maxOut.
int fillUpcomingCalendarTasks(TodayTask *out, int maxOut, int daySpan);
