#include "store.h"
#include "board.h"
#include "clock.h"
#include "cloud.h"
#include <Arduino.h>
#include <SD_MMC.h>
#include <cstring>

// Files live in one of three folders under /fieldnote, chosen by the note's
// filed kind. Keeping them apart means the UI can list a box without reading
// every file, and it makes the card browsable from a computer.
static const char *kRoot = "/fieldnote";
static const char *kPendingDir = "/fieldnote/pending";

static MemoItem items[kMaxItems];
static int nItems = 0;
static bool sdOk = false;

bool sdReady() { return sdOk; }
const char *sdRoot() { return "/sdcard/fieldnote"; }

const char *kindKey(Kind k) {
    switch (k) {
    case Kind::Calendar: return "calendar";
    case Kind::Todo: return "todo";
    case Kind::Note: return "note";
    default: return "";
    }
}

const char *kindFolder(Kind k) {
    switch (k) {
    case Kind::Calendar: return "calendar";
    case Kind::Todo: return "todos";
    case Kind::Note: return "notes";
    default: return "notes";
    }
}

const char *kindLabel(Kind k) {
    switch (k) {
    case Kind::Calendar: return "CALENDAR";
    case Kind::Todo: return "TODOS";
    case Kind::Note: return "NOTES";
    default: return "NOTES";
    }
}

Kind kindFromKey(const char *key) {
    if (!key) return Kind::Note;
    if (!strcmp(key, "calendar")) return Kind::Calendar;
    if (!strcmp(key, "todo")) return Kind::Todo;
    if (!strcmp(key, "note")) return Kind::Note;
    return Kind::Note;
}

static void copyTitle(char *dst, const char *src) {
    if (!src) src = "";
    size_t n = strlen(src);
    if (n > kTitleLen - 1) {
        // Back off to a UTF-8 lead byte so a multi-byte character is never
        // split in half; the e-paper font would render the fragment as junk.
        n = kTitleLen - 1;
        while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

// Copies `src` into a fixed buffer, cutting on a UTF-8 character boundary.
//
// The five text fields (summary, topics, actions, facts, and anything added later)
// are all Chinese in practice, where one character is three bytes. A plain strncpy
// to a 96-byte buffer therefore lands mid-character roughly two times out of three,
// leaving an invalid trailing sequence. That is not cosmetic:
//
//   - The e-paper font renders the orphan bytes as a junk glyph.
//   - The JSON sent to the model becomes malformed, so the whole request is
//     rejected with "Required body invalid" and no indication of which field broke.
//
// The last one is how this was found: ASK failed with a 400 while every other part
// of the request was correct. Truncating at a boundary fixes all three cases at once,
// which is why this is a shared helper rather than a fix in the ask path.
static void copyUtf8(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        // Walk back over continuation bytes (10xxxxxx) to the lead byte, then drop
        // the lead byte as well: a lead byte without its continuations is just as
        // invalid as a continuation without its lead.
        size_t cut = n;
        while (cut > 0 && ((uint8_t)src[cut] & 0xC0) == 0x80) cut--;
        // `cut` now indexes the lead byte of the character that did not fit.
        n = cut;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static bool endsWith(const char *name, const char *ext) {
    if (!name || !ext) return false;
    size_t n = strlen(name);
    size_t m = strlen(ext);
    if (n < m) return false;
    for (size_t i = 0; i < m; i++) {
        char a = name[n - m + i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static bool isNoteAudio(const char *name) { return endsWith(name, ".wav"); }
static bool isNoteSidecar(const char *name) {
    if (!strcmp(name, "planner.txt")) return false;
    return endsWith(name, ".txt") || endsWith(name, ".json");
}

// ---------------------------------------------------------------- paths

void notePath(char *out, size_t n, Kind kind, const char *base, const char *ext) {
    snprintf(out, n, "%s/%s/%s%s", kRoot, kindFolder(kind), base, ext);
}

// Reads kind/due/someday/title out of a note's meta.json.
struct Meta {
    Kind kind = Kind::Note;
    char due[20] = "";
    char dues[kDuesLen] = "";
    bool someday = false;
    char title[kTitleLen] = "";
    char summary[kSummaryLen] = "";
    char topics[kTopicsLen] = "";
    char actions[kActionsLen] = "";
    char facts[kFactsLen] = "";
    char created[18] = "";
};

// Pulls `"dues":["a","b"]` into a newline-joined buffer (same shape as lastDues).
static void fieldDuesArray(const String &body, char *out, size_t n) {
    out[0] = 0;
    int at = body.indexOf("\"dues\":[");
    if (at < 0) return;
    at += 8;
    size_t o = 0;
    while (at < (int)body.length() && o + 1 < n) {
        char c = body[at++];
        if (c == ']') break;
        if (c != '"') continue;
        if (o > 0 && o + 1 < n) out[o++] = '\n';
        while (at < (int)body.length() && o + 1 < n) {
            char d = body[at++];
            if (d == '"') break;
            if (d == '\\' && at < (int)body.length()) d = body[at++];
            out[o++] = d;
        }
    }
    out[o] = 0;
}

// Reads one JSON string value starting at the opening quote (at points at '"').
static bool copyJsonStringAt(const String &body, int &at, char *out, size_t n) {
    out[0] = 0;
    if (at >= (int)body.length() || body[at] != '"') return false;
    at++;
    size_t o = 0;
    while (at < (int)body.length() && o + 1 < n) {
        char c = body[at++];
        if (c == '"') {
            out[o] = 0;
            return o > 0;
        }
        if (c == '\\' && at < (int)body.length()) {
            char e = body[at++];
            if (e == 'n') c = '\n';
            else if (e == 't') c = ' ';
            else if (e == 'r') continue;
            else c = e;
        }
        out[o++] = c;
    }
    out[o] = 0;
    return o > 0;
}

// New meta shape: "actions":[{"due":"...","action":"..."},...]
// Fills actions text and aligned dues (overwrites duesOut). Returns true on success.
static bool fieldActionObjects(const String &body, char *actionsOut, size_t actionsN,
                               char *duesOut, size_t duesN) {
    actionsOut[0] = 0;
    duesOut[0] = 0;
    int at = body.indexOf("\"actions\":[");
    if (at < 0) return false;
    at += 11;
    while (at < (int)body.length() &&
           (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t'))
        at++;
    if (at >= (int)body.length() || body[at] != '{') return false;

    size_t ao = 0, duo = 0;
    bool first = true;
    int depth = 0;
    int objStart = -1;
    for (int i = at; i < (int)body.length(); i++) {
        char c = body[i];
        if (c == '{') {
            if (depth == 0) objStart = i;
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0 && objStart >= 0) {
                String one = body.substring(objStart, i + 1);
                char act[160] = "";
                char due[24] = "";
                int p = one.indexOf("\"action\":\"");
                if (p >= 0) {
                    int q = one.indexOf('"', p + 8);
                    if (q >= 0) copyJsonStringAt(one, q, act, sizeof(act));
                }
                p = one.indexOf("\"due\":\"");
                if (p >= 0) {
                    int q = one.indexOf('"', p + 5);
                    if (q >= 0) copyJsonStringAt(one, q, due, sizeof(due));
                }
                if (act[0]) {
                    if (!first) {
                        if (ao + 1 < actionsN) actionsOut[ao++] = '\n';
                        if (duo + 1 < duesN) duesOut[duo++] = '\n';
                    }
                    for (int k = 0; act[k] && ao + 1 < actionsN; k++) actionsOut[ao++] = act[k];
                    for (int k = 0; due[k] && duo + 1 < duesN; k++) duesOut[duo++] = due[k];
                    first = false;
                }
                objStart = -1;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    actionsOut[ao] = 0;
    duesOut[duo] = 0;
    return ao > 0;
}

// Minimal field reader for the flat object we write. Not a general parser: it
// handles the escapes we produce (\\ \" \n and \uXXXX) so a summary containing
// a quote or newline is not truncated.
static bool fieldStr(const String &body, const char *key, char *out, size_t n) {
    out[0] = 0;
    String needle = "\"";
    needle += key;
    needle += "\":\"";
    int at = body.indexOf(needle);
    if (at < 0) return false;
    at += needle.length();

    size_t o = 0;
    while (at < (int)body.length() && o + 1 < n) {
        char c = body[at++];
        if (c == '"') break;
        if (c != '\\') {
            out[o++] = c;
            continue;
        }
        if (at >= (int)body.length()) break;
        char e = body[at++];
        switch (e) {
        case 'n': out[o++] = '\n'; break;
        case 't': out[o++] = ' '; break;
        case 'r': break;
        case 'u': {
            // Keep it simple: skip the four hex digits and emit a space. These
            // only appear for rare escapes; the raw .json keeps the original.
            for (int i = 0; i < 4 && at < (int)body.length(); i++) at++;
            out[o++] = ' ';
            break;
        }
        default: out[o++] = e; break;
        }
    }
    out[o] = 0;
    // If the loop stopped because the buffer filled rather than because the closing
    // quote arrived, the last few bytes may be a partial character. Trim back to the
    // last complete one.
    //
    // This is the read path's equivalent of copyUtf8(): meta.json holds Chinese
    // summaries, so a 96-byte field splits a character about two times in three, and
    // an orphaned lead byte makes the string invalid UTF-8. It then propagates into
    // the prompt sent to the model, which rejects the whole request.
    if (o + 1 >= n) {
        size_t cut = o;
        while (cut > 0 && ((uint8_t)out[cut] & 0xC0) == 0x80) cut--;
        out[cut] = 0;
        o = cut;
    }
    return o > 0;
}

static bool readMeta(Kind kind, const char *base, Meta &out) {
    char path[64];
    notePath(path, sizeof(path), kind, base, ".meta.json");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return false;
    String body;
    body.reserve((size_t)f.size() + 1);
    while (f.available()) body += (char)f.read();
    f.close();

    char k[16];
    if (fieldStr(body, "kind", k, sizeof(k))) out.kind = kindFromKey(k);
    fieldStr(body, "due", out.due, sizeof(out.due));
    fieldStr(body, "title", out.title, sizeof(out.title));
    fieldStr(body, "summary", out.summary, sizeof(out.summary));
    fieldStr(body, "topics", out.topics, sizeof(out.topics));
    // Prefer actions:[{due,action}] (writes aligned dues). Else legacy string
    // actions + top-level dues[].
    if (!fieldActionObjects(body, out.actions, sizeof(out.actions), out.dues,
                            sizeof(out.dues))) {
        fieldStr(body, "actions", out.actions, sizeof(out.actions));
        fieldDuesArray(body, out.dues, sizeof(out.dues));
    }
    // meta.json normally stores "facts"; accept "remember" as the same field.
    if (!fieldStr(body, "facts", out.facts, sizeof(out.facts))) {
        fieldStr(body, "remember", out.facts, sizeof(out.facts));
    }
    fieldStr(body, "created", out.created, sizeof(out.created));
    out.someday = body.indexOf("\"someday\":true") >= 0;
    return true;
}

// Looks for a note across all three folders. Returns the folder it was found in.
static bool findNote(const char *base, Kind &found) {
    char path[64];
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        notePath(path, sizeof(path), k, base, ".meta.json");
        if (SD_MMC.exists(path)) {
            found = k;
            return true;
        }
        // A note without meta.json still exists as audio; treat it as a note.
        notePath(path, sizeof(path), k, base, ".wav");
        if (SD_MMC.exists(path)) {
            found = k;
            return true;
        }
    }
    // Legacy flat layout.
    snprintf(path, sizeof(path), "%s/%s.wav", kRoot, base);
    if (SD_MMC.exists(path)) {
        found = Kind::Note;
        return false;
    }
    found = Kind::Note;
    return false;
}

// ---------------------------------------------------------------- index

static void addItem(const char *base, const char *title, Kind kind, const char *due,
                    bool someday, const char *summary = "", const char *topics = "",
                    const char *actions = "", const char *facts = "",
                    const char *created = "", const char *dues = "") {
    if (nItems >= kMaxItems) return;
    for (int i = 0; i < nItems; i++) {
        if (!strcmp(items[i].file, base)) {
            // Refresh in place: reprocessing can change the title or box. The
            // completion mask is preserved: re-running the LLM should not silently
            // un-tick work the user already finished.
            uint16_t keepMask = items[i].doneMask;
            copyTitle(items[i].title, title && title[0] ? title : base);
            items[i].kind = kind;
            copyUtf8(items[i].due, sizeof(items[i].due), due ? due : "");
            copyUtf8(items[i].dues, sizeof(items[i].dues), dues ? dues : "");
            items[i].someday = someday;
            copyUtf8(items[i].summary, sizeof(items[i].summary), summary ? summary : "");
            copyUtf8(items[i].topics, sizeof(items[i].topics), topics ? topics : "");
            copyUtf8(items[i].actions, sizeof(items[i].actions), actions ? actions : "");
            copyUtf8(items[i].facts, sizeof(items[i].facts), facts ? facts : "");
            copyUtf8(items[i].created, sizeof(items[i].created), created ? created : "");
            items[i].doneMask = keepMask;
            return;
        }
    }
    MemoItem &it = items[nItems++];
    // The 24-byte field holds the base name; note files use "noteNNN".
    strncpy(it.file, base, sizeof(it.file) - 1);
    it.file[sizeof(it.file) - 1] = 0;
    copyTitle(it.title, title && title[0] ? title : base);
    it.kind = kind;
    copyUtf8(it.due, sizeof(it.due), due ? due : "");
    copyUtf8(it.dues, sizeof(it.dues), dues ? dues : "");
    it.someday = someday;
    copyUtf8(it.summary, sizeof(it.summary), summary ? summary : "");
    copyUtf8(it.topics, sizeof(it.topics), topics ? topics : "");
    copyUtf8(it.actions, sizeof(it.actions), actions ? actions : "");
    copyUtf8(it.facts, sizeof(it.facts), facts ? facts : "");
    copyUtf8(it.created, sizeof(it.created), created ? created : "");
    it.doneMask = doneMaskOf(base, kind);
}

bool addMemo(const char *file, const char *title, Kind kind, const char *due, bool someday,
             const char *summary, const char *topics, const char *actions,
             const char *facts, const char *created, const char *dues) {
    if (!file || !file[0]) return false;
    addItem(file, title, kind, due, someday, summary, topics, actions, facts, created, dues);
    return true;
}

bool memoActiveOnDate(const MemoItem *m, const char *isoDate) {
    if (!m || !isoDate || strlen(isoDate) < 10) return false;
    if (m->due[0] && !strncmp(m->due, isoDate, 10)) return true;
    if (!m->dues[0]) return false;
    const char *p = m->dues;
    while (*p) {
        while (*p == '\n' || *p == '\r') p++;
        if (!*p) break;
        if (!strncmp(p, isoDate, 10)) return true;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

int memoNlFieldCount(const char *s) {
    if (!s || !s[0]) return 0;
    int n = 1;
    for (const char *p = s; *p; p++)
        if (*p == '\n') n++;
    return n;
}

bool memoNthNlField(const char *s, int idx, char *out, size_t n) {
    if (!s || !out || n == 0 || idx < 0) return false;
    out[0] = 0;
    int at = 0;
    const char *p = s;
    while (*p || at <= idx) {
        const char *start = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        if (at == idx) {
            size_t o = (size_t)(p - start);
            if (o + 1 > n) o = n - 1;
            memcpy(out, start, o);
            out[o] = 0;
            return true;
        }
        if (!*p) break;
        while (*p == '\n' || *p == '\r') p++;
        at++;
    }
    return false;
}

bool memoOccurrencesPaired(const MemoItem *m) {
    if (!m || !m->actions[0] || !m->dues[0]) return false;
    int na = memoNlFieldCount(m->actions);
    int nd = memoNlFieldCount(m->dues);
    return na > 0 && na == nd;
}

int memoOccurrenceCount(const MemoItem *m) {
    if (!m) return 0;
    if (memoOccurrencesPaired(m)) return memoNlFieldCount(m->actions);
    if (m->actions[0]) return memoNlFieldCount(m->actions);
    if (m->dues[0]) return memoNlFieldCount(m->dues);
    return 0;
}

bool memoNthOccurrence(const MemoItem *m, int idx, char *dueOut, size_t dueN, char *actOut,
                       size_t actN) {
    if (dueOut && dueN) dueOut[0] = 0;
    if (actOut && actN) actOut[0] = 0;
    if (!m || idx < 0) return false;
    bool gotDue = false, gotAct = false;
    if (m->dues[0] && dueOut && dueN)
        gotDue = memoNthNlField(m->dues, idx, dueOut, dueN);
    if (m->actions[0] && actOut && actN)
        gotAct = memoNthNlField(m->actions, idx, actOut, actN);
    return gotDue || gotAct;
}

int memoCount(Kind kind) {
    if (kind == Kind::Any) return nItems;
    int n = 0;
    for (int i = 0; i < nItems; i++)
        if (items[i].kind == kind) n++;
    return n;
}

// Returns the index-th item of that kind, walking the mixed list in insertion
// order so the on-screen order stays stable.
const MemoItem *memoAt(Kind kind, int index) {
    if (index < 0) return nullptr;
    int seen = 0;
    for (int i = 0; i < nItems; i++) {
        if (kind != Kind::Any && items[i].kind != kind) continue;
        if (seen++ == index) return &items[i];
    }
    return nullptr;
}

// Extracts the numeric part of a note name: "calendar004" -> 4, "pending012" -> 12.
// Names that do not end in digits sort to 0, keeping them at the front rather
// than producing undefined ordering.
int serialOf(const char *base) {
    if (!base) return 0;
    const char *p = base;
    while (*p && (*p < '0' || *p > '9')) p++;
    return (*p >= '0' && *p <= '9') ? atoi(p) : 0;
}

// Scans the three folders and rebuilds the in-RAM list. Titles come from
// meta.json when present, else the transcript's first line, else the filename.
int scanAudioFiles() {
    if (!sdOk) return -1;
    nItems = 0;
    int added = 0;

    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        String dirPath = String(kRoot) + "/" + kindFolder(k);
        File dir = SD_MMC.open(dirPath.c_str());
        if (!dir) continue;
        File entry = dir.openNextFile();
        while (entry) {
            const char *nm = entry.name();
            const char *base = nm;
            const char *slash = strrchr(nm, '/');
            if (slash && slash[1]) base = slash + 1;

            if (base[0] != '.' && isNoteAudio(base)) {
                char stem[24];
                snprintf(stem, sizeof(stem), "%.*s", (int)(strlen(base) - 4), base);
                Meta m;
                bool haveMeta = readMeta(k, stem, m);
                if (!haveMeta || !m.title[0]) {
                    // Fall back to the transcript's first line.
                    char txt[80];
                    notePath(txt, sizeof(txt), k, stem, ".txt");
                    File t = SD_MMC.open(txt, FILE_READ);
                    if (t) {
                        String line = t.readStringUntil('\n');
                        line.trim();
                        t.close();
                        if (line.length()) copyTitle(m.title, line.c_str());
                    }
                }
                addItem(stem, m.title[0] ? m.title : stem, k, m.due, m.someday, m.summary,
                        m.topics, m.actions, m.facts, m.created, m.dues);
                added++;
            }
            // Meta-only "occurrence" clones from the old expand path are ignored:
            // one recording stays one card; multi-day schedules live in dues[].
            entry.close();
            entry = dir.openNextFile();
        }
        dir.close();
    }

    // Sort by the serial embedded in the name.
    //
    // FAT32 returns directory entries in physical order, which changes as files
    // are created, renamed or deleted, so the on-screen order drifted from the
    // file numbers (calendar004 appeared third). A stable order also keeps the
    // number shown next to a note matched to its filename.
    for (int i = 1; i < nItems; i++) {
        MemoItem key = items[i];
        int j = i - 1;
        while (j >= 0 && serialOf(items[j].file) > serialOf(key.file)) {
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = key;
    }

    // Pending notes live on their own Sync page, not in the Notes box, so the
    // notes list stays purely filed material.
    return added;
}

// True for <kind><digits>.wav. Writes the stem (no .wav) when `stem` is set.
static bool numberedWavStem(const char *base, const char *prefix, char *stem, size_t stemN) {
    if (!base || !prefix || !isNoteAudio(base)) return false;
    size_t plen = strlen(prefix);
    size_t len = strlen(base);
    if (len <= plen + 4 || strncmp(base, prefix, plen)) return false;
    for (size_t i = plen; i < len - 4; i++) {
        if (base[i] < '0' || base[i] > '9') return false;
    }
    if (stem && stemN) snprintf(stem, stemN, "%.*s", (int)(len - 4), base);
    return true;
}

int listKindAudio(Kind kind, char names[][24], int maxOut) {
    if (!sdOk || !names || maxOut <= 0) return 0;
    if (kind != Kind::Calendar && kind != Kind::Todo && kind != Kind::Note) return 0;
    const char *prefix = kindKey(kind);
    String dirPath = String(kRoot) + "/" + kindFolder(kind);
    File dir = SD_MMC.open(dirPath.c_str());
    if (!dir) return 0;

    int n = 0;
    File entry = dir.openNextFile();
    while (entry && n < maxOut) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        // Only <kind><digits>.wav. Leaves tts.wav and ask_voice.wav out.
        if (numberedWavStem(base, prefix, names[n], 24)) n++;
        entry.close();
        entry = dir.openNextFile();
    }
    if (entry) entry.close();
    dir.close();

    for (int i = 1; i < n; i++) {
        char key[24];
        memcpy(key, names[i], 24);
        int keySerial = serialOf(key);
        int j = i - 1;
        while (j >= 0 && serialOf(names[j]) > keySerial) {
            memmove(names[j + 1], names[j], 24);
            j--;
        }
        memcpy(names[j + 1], key, 24);
    }
    return n;
}

int countCardNotes() {
    if (!sdOk) return 0;
    int n = 0;
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        String dirPath = String(kRoot) + "/" + kindFolder(k);
        File dir = SD_MMC.open(dirPath.c_str());
        if (!dir) continue;
        File entry = dir.openNextFile();
        while (entry) {
            const char *nm = entry.name();
            const char *base = nm;
            const char *slash = strrchr(nm, '/');
            if (slash && slash[1]) base = slash + 1;
            if (numberedWavStem(base, kindKey(k), nullptr, 0)) n++;
            entry.close();
            entry = dir.openNextFile();
        }
        dir.close();
    }
    return n;
}

bool loadNoteMeta(Kind kind, const char *stem, MemoItem *out) {
    if (!sdOk || !stem || !stem[0] || !out) return false;
    memset(out, 0, sizeof(*out));
    strncpy(out->file, stem, sizeof(out->file) - 1);
    out->kind = kind;

    Meta m;
    bool haveMeta = readMeta(kind, stem, m);
    if (!haveMeta || !m.title[0]) {
        char txt[80];
        notePath(txt, sizeof(txt), kind, stem, ".txt");
        File t = SD_MMC.open(txt, FILE_READ);
        if (t) {
            String line = t.readStringUntil('\n');
            line.trim();
            t.close();
            if (line.length()) copyTitle(m.title, line.c_str());
        }
    }
    copyTitle(out->title, m.title[0] ? m.title : stem);
    copyUtf8(out->due, sizeof(out->due), m.due);
    copyUtf8(out->dues, sizeof(out->dues), m.dues);
    out->someday = m.someday;
    copyUtf8(out->summary, sizeof(out->summary), m.summary);
    copyUtf8(out->topics, sizeof(out->topics), m.topics);
    copyUtf8(out->actions, sizeof(out->actions), m.actions);
    copyUtf8(out->facts, sizeof(out->facts), m.facts);
    copyUtf8(out->created, sizeof(out->created), m.created);
    out->doneMask = doneMaskOf(stem, kind);
    return true;
}

// ---------------------------------------------------------------- naming

// Scans a box for the highest <kind><NNN> serial already in use.
int nextSerialForKind(Kind kind) {
    if (!sdOk) return 1;
    String dirPath = String(kRoot) + "/" + kindFolder(kind);
    File dir = SD_MMC.open(dirPath.c_str());
    if (!dir) return 1;

    const char *prefix = kindKey(kind);
    size_t plen = strlen(prefix);
    int highest = 0;

    File entry = dir.openNextFile();
    while (entry) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        // Wav or meta-only calendar siblings both reserve a serial.
        bool counted = false;
        if (isNoteAudio(base) && !strncmp(base, prefix, plen)) counted = true;
        else if (endsWith(base, ".meta.json") && !strncmp(base, prefix, plen)) counted = true;
        if (counted) {
            int n = atoi(base + plen);
            if (n > highest) highest = n;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return highest + 1;
}

// Copies one file. SD_MMC.rename cannot cross folders reliably on every card,
// so the fallback is copy-then-remove.
static bool copyFile(const char *src, const char *dst) {
    File in = SD_MMC.open(src, FILE_READ);
    if (!in) return false;
    File out = SD_MMC.open(dst, FILE_WRITE);
    if (!out) {
        in.close();
        return false;
    }
    uint8_t buf[512];
    while (in.available()) {
        size_t n = in.read(buf, sizeof(buf));
        if (n == 0) break;
        if (out.write(buf, n) != n) {
            in.close();
            out.close();
            SD_MMC.remove(dst);
            return false;
        }
    }
    in.close();
    out.close();
    return true;
}

// Moves and renames every file with `fromBase` to `toBase` inside `kind`.
static int renameIntoKind(const char *fromBase, Kind kind, const char *toBase) {
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".meta.json"};
    int done = 0;
    char src[80], dst[80];

    // Source may be in the target folder, another box folder, or pending.
    Kind candidates[3] = {kind, Kind::Note, Kind::Calendar};
    for (const char *ext : exts) {
        bool moved = false;
        // Same folder: rename in place.
        notePath(src, sizeof(src), kind, fromBase, ext);
        notePath(dst, sizeof(dst), kind, toBase, ext);
        if (SD_MMC.exists(src) && strcmp(src, dst)) {
            if (SD_MMC.rename(src, dst)) {
                done++;
                moved = true;
            } else if (copyFile(src, dst)) {
                SD_MMC.remove(src);
                done++;
                moved = true;
            }
        }
        if (moved) continue;

        // Pending staging folder comes first: that is where new notes wait.
        pendingPath(src, sizeof(src), fromBase, ext);
        if (SD_MMC.exists(src)) {
            notePath(dst, sizeof(dst), kind, toBase, ext);
            if (SD_MMC.rename(src, dst) || copyFile(src, dst)) {
                if (SD_MMC.exists(src)) SD_MMC.remove(src);
                done++;
            }
            continue;
        }

        for (Kind c : candidates) {
            if (c == kind) continue;
            notePath(src, sizeof(src), c, fromBase, ext);
            if (!SD_MMC.exists(src)) continue;
            notePath(dst, sizeof(dst), kind, toBase, ext);
            if (SD_MMC.rename(src, dst)) {
                done++;
            } else if (copyFile(src, dst)) {
                SD_MMC.remove(src);
                done++;
            }
            break;
        }
        if (!moved) {
            // Legacy flat root, before folders existed.
            snprintf(src, sizeof(src), "%s/%s%s", kRoot, fromBase, ext);
            if (SD_MMC.exists(src)) {
                notePath(dst, sizeof(dst), kind, toBase, ext);
                if (SD_MMC.rename(src, dst)) done++;
                else if (copyFile(src, dst)) {
                    SD_MMC.remove(src);
                    done++;
                }
            }
        }
    }
    return done;
}

int fileNoteAs(const char *stagingBase, Kind kind, char *outBase, size_t n) {
    if (!sdOk || !stagingBase || !stagingBase[0]) return -1;
    char targetDir[48];
    snprintf(targetDir, sizeof(targetDir), "%s/%s", kRoot, kindFolder(kind));
    SD_MMC.mkdir(targetDir);

    int serial = nextSerialForKind(kind);
    char newBase[24];
    snprintf(newBase, sizeof(newBase), "%s%03d", kindKey(kind), serial);

    int moved = renameIntoKind(stagingBase, kind, newBase);
    if (moved <= 0) return -1;
    if (outBase && n) snprintf(outBase, n, "%s", newBase);
    Serial.printf("[file] %s -> %s/%s (%d file(s))\n", stagingBase, kindFolder(kind), newBase, moved);
    return serial;
}

int renameToKindScheme() {
    if (!sdOk) return -1;
    int renamed = 0;
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        // Repeat until no note is left with a non-conforming name, since each
        // rename changes the set.
        for (;;) {
            String dirPath = String(kRoot) + "/" + kindFolder(k);
            File dir = SD_MMC.open(dirPath.c_str());
            if (!dir) break;
            char victim[24] = "";
            File entry = dir.openNextFile();
            while (entry) {
                const char *nm = entry.name();
                const char *base = nm;
                const char *slash = strrchr(nm, '/');
                if (slash && slash[1]) base = slash + 1;
                if (isNoteAudio(base)) {
                    char prefix[16];
                    snprintf(prefix, sizeof(prefix), "%s", kindKey(k));
                    // Already conforming?
                    bool conforming = !strncmp(base, prefix, strlen(prefix));
                    if (conforming) {
                        const char *p = base + strlen(prefix);
                        conforming = (*p >= '0' && *p <= '9');
                    }
                    if (!conforming) {
                        snprintf(victim, sizeof(victim), "%.*s", (int)(strlen(base) - 4), base);
                        entry.close();
                        break;
                    }
                }
                entry.close();
                entry = dir.openNextFile();
            }
            if (entry) entry.close();
            dir.close();
            if (!victim[0]) break;

            int serial = nextSerialForKind(k);
            char newBase[24];
            snprintf(newBase, sizeof(newBase), "%s%03d", kindKey(k), serial);
            if (renameIntoKind(victim, k, newBase) > 0) {
                renamed++;
            } else {
                break;  // avoid an infinite loop if a rename keeps failing
            }
        }
    }
    if (renamed) scanAudioFiles();
    return renamed;
}

// ---------------------------------------------------------------- pending

static bool copyFile(const char *src, const char *dst);

// ---------------------------------------------------------------- pending

void pendingPath(char *out, size_t n, const char *base, const char *ext) {
    snprintf(out, n, "%s/%s%s", kPendingDir, base, ext);
}

// Highest pendingNNN / failedNNN serial in the pending folder.
static int pendingSerial(const char *prefix) {
    if (!sdOk) return 1;
    File dir = SD_MMC.open(kPendingDir);
    if (!dir) return 1;
    size_t plen = strlen(prefix);
    int highest = 0;
    File entry = dir.openNextFile();
    while (entry) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        if (isNoteAudio(base) && !strncmp(base, prefix, plen)) {
            int v = atoi(base + plen);
            if (v > highest) highest = v;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return highest + 1;
}

// Moves a note's files from anywhere into the pending folder under `newBase`.
static int moveIntoPending(const char *fromBase, const char *newBase) {
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".meta.json"};
    int done = 0;
    char src[80], dst[80];

    for (const char *ext : exts) {
        // Try pending first, then the three boxes, then the legacy root.
        src[0] = 0;
        pendingPath(src, sizeof(src), fromBase, ext);
        if (!SD_MMC.exists(src)) {
            src[0] = 0;
            for (Kind c : {Kind::Note, Kind::Calendar, Kind::Todo}) {
                notePath(src, sizeof(src), c, fromBase, ext);
                if (SD_MMC.exists(src)) break;
                src[0] = 0;
            }
        }
        if (!src[0]) {
            snprintf(src, sizeof(src), "%s/%s%s", kRoot, fromBase, ext);
            if (!SD_MMC.exists(src)) continue;
        }
        pendingPath(dst, sizeof(dst), newBase, ext);
        if (SD_MMC.rename(src, dst) || copyFile(src, dst)) {
            if (SD_MMC.exists(src)) SD_MMC.remove(src);
            done++;
        }
    }
    return done;
}

int stageToPending(const char *tmpBase, char *outBase, size_t n) {
    if (!sdOk || !tmpBase || !tmpBase[0]) return -1;
    SD_MMC.mkdir(kPendingDir);
    int serial = pendingSerial("pending");
    char newBase[24];
    snprintf(newBase, sizeof(newBase), "pending%03d", serial);
    int moved = moveIntoPending(tmpBase, newBase);
    if (moved <= 0) return -1;
    if (outBase && n) snprintf(outBase, n, "%s", newBase);
    Serial.printf("[pending] %s -> %s (%d file(s))\n", tmpBase, newBase, moved);
    return serial;
}

// Failure counts live in a tiny sidecar so they survive reboots without
// touching NVS for every attempt.
static void failuresPath(char *out, size_t n, const char *base) {
    snprintf(out, n, "%s/%s.tries", kPendingDir, base);
}

int pendingFailures(const char *base) {
    if (!sdOk || !base) return 0;
    char p[80];
    failuresPath(p, sizeof(p), base);
    File f = SD_MMC.open(p, FILE_READ);
    if (!f) return 0;
    int n = f.parseInt();
    f.close();
    return n < 0 ? 0 : n;
}

int bumpPendingFailures(const char *base) {
    if (!sdOk || !base) return 0;
    SD_MMC.mkdir(kPendingDir);
    int n = pendingFailures(base) + 1;
    char p[80];
    failuresPath(p, sizeof(p), base);
    File f = SD_MMC.open(p, FILE_WRITE);
    if (f) {
        f.printf("%d", n);
        f.close();
    }
    return n;
}

int markPendingFailed(const char *base, char *outBase, size_t n) {
    if (!sdOk || !base) return -1;
    int serial = pendingSerial("failed");
    char newBase[24];
    snprintf(newBase, sizeof(newBase), "failed%03d", serial);
    int moved = moveIntoPending(base, newBase);
    // Drop the failure counter along with the note.
    char p[80];
    failuresPath(p, sizeof(p), base);
    SD_MMC.remove(p);
    if (moved <= 0) return -1;
    if (outBase && n) snprintf(outBase, n, "%s", newBase);
    Serial.printf("[pending] %s -> %s (giving up)\n", base, newBase);
    return serial;
}

int listPending(char out[][24], int maxOut) {
    if (!sdOk || !out || maxOut <= 0) return 0;
    File dir = SD_MMC.open(kPendingDir);
    if (!dir) return 0;

    int n = 0;
    File entry = dir.openNextFile();
    while (entry && n < maxOut) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        // Only pending notes, not the .tries counters or failed ones.
        if (isNoteAudio(base) && !strncmp(base, "pending", 7)) {
            snprintf(out[n], 24, "%.*s", (int)(strlen(base) - 4), base);
            n++;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    if (entry) entry.close();
    dir.close();

    // Insertion sort by serial so notes are processed oldest first.
    for (int i = 1; i < n; i++) {
        char key[24];
        strncpy(key, out[i], sizeof(key) - 1);
        key[sizeof(key) - 1] = 0;
        int j = i - 1;
        while (j >= 0 && atoi(out[j] + 7) > atoi(key + 7)) {
            strncpy(out[j + 1], out[j], sizeof(out[0]) - 1);
            out[j + 1][sizeof(out[0]) - 1] = 0;
            j--;
        }
        strncpy(out[j + 1], key, sizeof(out[0]) - 1);
        out[j + 1][sizeof(out[0]) - 1] = 0;
    }
    return n;
}

int pendingCount() {
    char names[16][24];
    return listPending(names, 16);
}

// ---------------------------------------------------------------- migration

// Moves every file with this base name into the folder for `kind`.
int moveNoteToKind(const char *base, Kind kind, Kind from) {
    if (!sdOk || !base || !base[0]) return -1;
    char targetDir[48];
    snprintf(targetDir, sizeof(targetDir), "%s/%s", kRoot, kindFolder(kind));
    SD_MMC.mkdir(targetDir);

    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".meta.json"};
    int moved = 0;
    char src[64], dst[64];

    // Look in the source folder and, for legacy cards, the flat root.
    Kind sourceKinds[4];
    int nSrc = 0;
    if (from != Kind::Any) {
        sourceKinds[nSrc++] = from;
    } else {
        for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) sourceKinds[nSrc++] = k;
    }

    for (const char *ext : exts) {
        bool done = false;
        for (int i = 0; i < nSrc && !done; i++) {
            if (sourceKinds[i] == kind) {
                // Already in the right folder; nothing to do for this ext.
                continue;
            }
            notePath(src, sizeof(src), sourceKinds[i], base, ext);
            if (SD_MMC.exists(src)) {
                notePath(dst, sizeof(dst), kind, base, ext);
                if (SD_MMC.rename(src, dst)) moved++;
                done = true;
            }
        }
        if (!done) {
            // Legacy flat path.
            snprintf(src, sizeof(src), "%s/%s%s", kRoot, base, ext);
            if (SD_MMC.exists(src)) {
                notePath(dst, sizeof(dst), kind, base, ext);
                if (SD_MMC.rename(src, dst)) moved++;
            }
        }
    }
    return moved;
}

// Reports which folder a note currently lives in, by kind key.
int noteFileKind(const char *base, char *outKind, size_t n) {
    Kind k;
    bool found = findNote(base, k);
    if (outKind && n) snprintf(outKind, n, "%s", kindKey(k));
    return found ? 1 : 0;
}

int migrateFlatFiles() {
    if (!sdOk) return -1;
    int moved = 0;
    File dir = SD_MMC.open(kRoot);
    if (!dir) return 0;
    File entry = dir.openNextFile();
    while (entry) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;

        if (base[0] != '.' && isNoteAudio(base)) {
            char stem[24];
            snprintf(stem, sizeof(stem), "%.*s", (int)(strlen(base) - 4), base);
            // Decide the destination from the meta file sitting beside it.
            Kind target = Kind::Note;
            char metaPath[64];
            snprintf(metaPath, sizeof(metaPath), "%s/%s.meta.json", kRoot, stem);
            File m = SD_MMC.open(metaPath, FILE_READ);
            if (m) {
                String body;
                body.reserve((size_t)m.size() + 1);
                while (m.available()) body += (char)m.read();
                m.close();
                char k[16];
                if (fieldStr(body, "kind", k, sizeof(k))) target = kindFromKey(k);
            }
            moveNoteToKind(stem, target);
            moved++;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return moved;
}

// ------------------------------------------------------------- sleep snapshot
//
// The index survives deep sleep as a file, so a wake does not have to rebuild it.
//
// Rebuilding means opening every file in three folders -- 2.2 s for 47 notes,
// measured -- and it used to run on every key wake, before the key that caused
// the wake could be acted on. That was most of the "pressed a key and nothing
// happened" after the device had been left alone for a few minutes. Nothing on
// the card changes while the CPU is off, so the list in RAM when the device goes
// to sleep is still correct when it wakes; it only has to be kept somewhere that
// outlives the sleep. RTC memory is 8 KB and the list is 25 KB, hence the file.
//
// The token ties the file to this one sleep. It is drawn fresh each time and
// kept in RTC memory, which the bootloader clears on any reset that is not a
// deep-sleep wake. So a cold boot, a crash or a reflash never trusts a snapshot
// (the token is zero), and an old snapshot left on the card can never match a
// later sleep. Anything that does not check out falls back to the full scan.
static const char *kSnapshotPath = "/fieldnote/.index.snap";
static const uint32_t kSnapshotMagic = 0x58444E49;   // "INDX"

struct SnapshotHeader {
    uint32_t magic;
    uint32_t token;
    uint32_t itemSize;
    uint32_t count;
};

RTC_DATA_ATTR static uint32_t snapshotToken = 0;

void storeSuspend() {
    snapshotToken = 0;
    if (!sdOk) return;
    const uint32_t t0 = millis();
    File f = SD_MMC.open(kSnapshotPath, FILE_WRITE);
    if (!f) return;
    SnapshotHeader h = {kSnapshotMagic, esp_random() | 1u, (uint32_t)sizeof(MemoItem),
                        (uint32_t)nItems};
    const size_t body = (size_t)nItems * sizeof(MemoItem);
    bool ok = f.write((const uint8_t *)&h, sizeof(h)) == sizeof(h);
    if (ok && body) ok = f.write((const uint8_t *)items, body) == body;
    f.close();
    if (ok) snapshotToken = h.token;
    Serial.printf("[store] index snapshot %s, %d note(s), %lu ms\n", ok ? "saved" : "FAILED",
                  nItems, (unsigned long)(millis() - t0));
}

// Loads the snapshot written by the sleep we are waking from. False means "do a
// normal scan": no token, no file, or a file that is not exactly what was saved.
static bool resumeFromSnapshot() {
    const uint32_t token = snapshotToken;
    snapshotToken = 0;                  // single use, whatever happens next
    if (!token) return false;
    File f = SD_MMC.open(kSnapshotPath, FILE_READ);
    if (!f) return false;
    SnapshotHeader h;
    bool ok = f.read((uint8_t *)&h, sizeof(h)) == sizeof(h) && h.magic == kSnapshotMagic &&
              h.token == token && h.itemSize == sizeof(MemoItem) &&
              h.count <= (uint32_t)kMaxItems;
    const size_t body = ok ? (size_t)h.count * sizeof(MemoItem) : 0;
    if (ok) ok = (size_t)f.size() == sizeof(h) + body;
    if (ok && body) ok = (size_t)f.read((uint8_t *)items, body) == body;
    f.close();
    if (!ok) {
        nItems = 0;
        return false;
    }
    nItems = (int)h.count;
    return true;
}

void storeBegin(bool resume) {
    const uint32_t t0 = millis();
    SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
    sdOk = SD_MMC.begin("/sdcard", true);
    if (!sdOk) return;
    const uint32_t tMount = millis();

    if (resume && resumeFromSnapshot()) {
        Serial.printf("[store] resumed %d note(s) from the sleep snapshot: mount %lu, load %lu ms\n",
                      nItems, (unsigned long)(tMount - t0), (unsigned long)(millis() - tMount));
        return;
    }

    SD_MMC.mkdir(kRoot);
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        char p[48];
        snprintf(p, sizeof(p), "%s/%s", kRoot, kindFolder(k));
        SD_MMC.mkdir(p);
    }
    SD_MMC.mkdir(kPendingDir);

    // Bring an older card forward: files used to sit flat in /fieldnote.
    int moved = migrateFlatFiles();
    if (moved > 0) Serial.printf("migrated %d note(s) into kind folders\n", moved);
    const uint32_t tPrep = millis();

    int added = scanAudioFiles();
    Serial.printf("indexed %d note(s)\n", added);
    Serial.printf("[store] mount %lu, folders+migrate %lu, scan %lu ms\n",
                  (unsigned long)(tMount - t0), (unsigned long)(tPrep - tMount),
                  (unsigned long)(millis() - tPrep));
}

// ---------------------------------------------------------------- delete

int deleteNoteFiles(bool audio, bool sidecars, Kind kind) {
    if (!sdOk) return -1;
    int removed = 0;

    Kind kinds[3];
    int n = 0;
    if (kind == Kind::Any) {
        for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) kinds[n++] = k;
    } else {
        kinds[n++] = kind;
    }

    for (int ki = 0; ki < n; ki++) {
        String dirPath = String(kRoot) + "/" + kindFolder(kinds[ki]);
        for (;;) {
            File dir = SD_MMC.open(dirPath.c_str());
            if (!dir) break;
            char victim[80] = "";
            File entry = dir.openNextFile();
            while (entry) {
                const char *nm = entry.name();
                const char *base = nm;
                const char *slash = strrchr(nm, '/');
                if (slash && slash[1]) base = slash + 1;
                bool hit = (audio && isNoteAudio(base)) || (sidecars && isNoteSidecar(base));
                if (base[0] != '.' && hit) {
                    snprintf(victim, sizeof(victim), "%s/%s", dirPath.c_str(), base);
                    entry.close();
                    break;
                }
                entry.close();
                entry = dir.openNextFile();
            }
            if (entry) entry.close();
            dir.close();
            if (!victim[0]) break;
            if (!SD_MMC.remove(victim)) break;
            removed++;
        }
    }
    if (removed) scanAudioFiles();
    return removed;
}

// ---------------------------------------------------------------- counts

// Counts what is on today's plate, matching the TODAY heading on the home
// screen.
//
// calendar -> due or any dues[] entry falls on today. A Mon–Fri punch-in is one
// note whose dues list every day; it counts on each of those days without
// cloning into ten cards. Future-only and overdue-only notes stay out.
// todo -> every open non-someday todo (no date to compare).
int todayCount(const char *kindKeyName) {
    if (!sdOk || !kindKeyName || !kindKeyName[0]) return 0;
    Kind want = kindFromKey(kindKeyName);
    if (want == Kind::Note) return 0;

    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (!today[0]) return 0;

    int count = 0;
    for (int i = 0; i < nItems; i++) {
        if (items[i].kind != want) continue;
        if (want == Kind::Todo) {
            if (!items[i].someday) count++;
        } else if (memoActiveOnDate(&items[i], today)) {
            count++;
        }
    }
    return count;
}

int todayItems(Kind kind, const MemoItem **out, int maxOut) {
    if (!sdOk || !out || maxOut <= 0) return 0;
    if (kind == Kind::Note || kind == Kind::Any) return 0;

    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (!today[0]) return 0;

    // Same predicate as todayCount, kept adjacent so the two never disagree:
    // the counter and the drill-down list must describe the same set.
    int n = 0;
    for (int i = 0; i < nItems && n < maxOut; i++) {
        if (items[i].kind != kind) continue;
        bool include = false;
        if (kind == Kind::Todo) {
            include = !items[i].someday;
        } else if (memoActiveOnDate(&items[i], today)) {
            include = true;
        }
        if (include) out[n++] = &items[i];
    }
    return n;
}

// ---------------------------------------------------------------- console

// Resolves a bare filename to a full path. Searches pending first (where new
// notes live), then the three box folders, then the legacy flat root.
bool resolveNoteFile(const char *name, char *out, size_t n) {
    if (!sdOk || !name || !name[0] || !out) return false;
    // Reject any traversal attempt before touching the filesystem.
    if (strstr(name, "..") || strchr(name, '/')) return false;

    snprintf(out, n, "%s/%s", kPendingDir, name);
    if (SD_MMC.exists(out)) return true;
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        snprintf(out, n, "%s/%s/%s", kRoot, kindFolder(k), name);
        if (SD_MMC.exists(out)) return true;
    }
    snprintf(out, n, "%s/%s", kRoot, name);
    return SD_MMC.exists(out);
}

// Deletes every sidecar plus the audio for one note.
int deleteNote(const char *base, Kind kind) {
    if (!sdOk || !base || !base[0]) return -1;
    // .done is the Open/Done bitmask for web Today/Tasks; leave it behind and
    // a later note that reuses the serial could inherit stale ticks.
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".meta.json",
                                 ".done"};
    int removed = 0;
    char path[80];
    for (const char *ext : exts) {
        // Resolve per extension so a half-migrated note still gets cleaned up.
        char name[64];
        snprintf(name, sizeof(name), "%s%s", base, ext);
        if (resolveNoteFile(name, path, sizeof(path))) {
            if (SD_MMC.remove(path)) removed++;
        }
    }
    // Drop the failure counter too, if the note was pending.
    snprintf(path, sizeof(path), "%s/%s.tries", kPendingDir, base);
    SD_MMC.remove(path);
    if (removed) scanAudioFiles();
    return removed;
}

// ---------------------------------------------------------------- completion (UI Open/Done)
//
// One sidecar per note: /fieldnote/<box>/<base>.done
// Contents: unsigned decimal bitmask, e.g. "5" means occurrences 0 and 2 are Done
// (actions[{due,action}] index i, mirrored in dues[i]/actions[i] buffers).
// Written by toggleAction / web /tick. Read by the web UI. Not consulted by Ask.

// Path of the completion sidecar for a note.
static void donePath(char *out, size_t n, const char *base, Kind kind) {
    notePath(out, n, kind, base, ".done");
}

uint16_t doneMaskOf(const char *base, Kind kind) {
    if (!sdOk || !base) return 0;
    char path[80];
    donePath(path, sizeof(path), base, kind);
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    // Stored as a decimal number so it is readable over the console.
    int v = f.parseInt();
    f.close();
    return v > 0 ? (uint16_t)v : 0;
}

bool toggleAction(const char *base, Kind kind, int actionIndex) {
    if (!sdOk || !base || actionIndex < 0 || actionIndex > 15) return false;
    uint16_t mask = doneMaskOf(base, kind);
    mask ^= (uint16_t)(1u << actionIndex);

    char path[80];
    donePath(path, sizeof(path), base, kind);
    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) return false;
    f.printf("%u", (unsigned)mask);
    f.close();

    // Reflect it in the in-RAM copy so the next page render is correct without
    // a full rescan.
    for (int i = 0; i < nItems; i++) {
        if (!strcmp(items[i].file, base)) {
            items[i].doneMask = mask;
            break;
        }
    }
    return true;
}

void listNoteFiles(Print &out) {
    if (!sdOk) {
        out.println("no SD card");
        return;
    }
    int total = 0;
    size_t bytes = 0;
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        out.printf("[%s]\n", kindFolder(k));
        String dirPath = String(kRoot) + "/" + kindFolder(k);
        File dir = SD_MMC.open(dirPath.c_str());
        if (!dir) {
            out.println("  (missing)");
            continue;
        }
        File entry = dir.openNextFile();
        while (entry) {
            const char *nm = entry.name();
            const char *base = nm;
            const char *slash = strrchr(nm, '/');
            if (slash && slash[1]) base = slash + 1;
            if (base[0] != '.') {
                size_t sz = (size_t)entry.size();
                out.printf("  %-24s %8u bytes\n", base, (unsigned)sz);
                bytes += sz;
                total++;
            }
            entry.close();
            entry = dir.openNextFile();
        }
        dir.close();
    }
    // Pending queue gets its own section so a recording waiting to upload is
    // visible in the console listing too.
    out.printf("[pending]\n");
    File pdir = SD_MMC.open(kPendingDir);
    if (!pdir) {
        out.println("  (missing)");
    } else {
        int pcount = 0;
        File entry = pdir.openNextFile();
        while (entry) {
            const char *nm = entry.name();
            const char *base = nm;
            const char *slash = strrchr(nm, '/');
            if (slash && slash[1]) base = slash + 1;
            if (base[0] != '.') {
                size_t sz = (size_t)entry.size();
                out.printf("  %-24s %8u bytes\n", base, (unsigned)sz);
                bytes += sz;
                total++;
                pcount++;
            }
            entry.close();
            entry = pdir.openNextFile();
        }
        pdir.close();
        if (!pcount) out.println("  (empty)");
    }

    // Anything left at the root is a legacy stray worth surfacing.
    File root = SD_MMC.open(kRoot);
    if (root) {
        int strays = 0;
        File entry = root.openNextFile();
        while (entry) {
            const char *nm = entry.name();
            const char *base = nm;
            const char *slash = strrchr(nm, '/');
            if (slash && slash[1]) base = slash + 1;
            if (base[0] != '.' && endsWith(base, ".wav")) strays++;
            entry.close();
            entry = root.openNextFile();
        }
        root.close();
        if (strays) out.printf("[root] %d un-migrated wav\n", strays);
    }
    out.printf("%d file(s), %u bytes\n", total, (unsigned)bytes);
}

void dumpNoteFile(Print &out, const char *name, size_t maxBytes) {
    if (!sdOk || !name || !name[0]) {
        out.println("no SD card");
        return;
    }
    // Search pending, the three boxes, then the legacy root.
    char path[80] = "";
    snprintf(path, sizeof(path), "%s/%s", kPendingDir, name);
    bool found = SD_MMC.exists(path);
    if (!found) {
        for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
            snprintf(path, sizeof(path), "%s/%s/%s", kRoot, kindFolder(k), name);
            if (SD_MMC.exists(path)) {
                found = true;
                break;
            }
        }
    }
    if (!found) {
        snprintf(path, sizeof(path), "%s/%s", kRoot, name);
        if (!SD_MMC.exists(path)) {
            out.printf("cannot find %s\n", name);
            return;
        }
    }
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) {
        out.printf("cannot open %s\n", path);
        return;
    }
    size_t total = (size_t)f.size();
    size_t limit = total < maxBytes ? total : maxBytes;
    out.printf("--- %s (%u bytes%s) ---\n", name, (unsigned)total,
               total > limit ? ", truncated" : "");
    size_t sent = 0;
    while (f.available() && sent < limit) {
        int c = f.read();
        if (c < 0) break;
        out.write((uint8_t)c);
        sent++;
    }
    f.close();
    out.println("\n--- end ---");
}

void parseAsrFile(Print &out, const char *name) {
    if (!sdOk || !name || !name[0]) {
        out.println("no SD card");
        return;
    }
    char path[80] = "";
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        snprintf(path, sizeof(path), "%s/%s/%s", kRoot, kindFolder(k), name);
        if (SD_MMC.exists(path)) break;
        path[0] = 0;
    }
    if (!path[0]) {
        out.printf("cannot find %s\n", name);
        return;
    }
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) {
        out.printf("cannot open %s\n", path);
        return;
    }
    String payload;
    payload.reserve((size_t)f.size() + 1);
    while (f.available()) payload += (char)f.read();
    f.close();

    out.printf("read %u bytes\n", (unsigned)payload.length());
    String text;
    bool ok = cloudParseAsr(payload, text);
    out.printf("parse ok=%d len=%u\n", (int)ok, (unsigned)text.length());
    out.printf("text=[%s]\n", text.c_str());
}
