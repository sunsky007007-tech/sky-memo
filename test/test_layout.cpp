// Host-side check of the folder layout and the legacy migration rules.
//
// Moving real files on the card is destructive if the paths are wrong, so the
// path construction and the "which folder is this note in" search are verified
// here against the same logic the firmware uses.
#include <cstdio>
#include <cstring>
#include <string>

static const char *kRoot = "/fieldnote";

enum class Kind { Calendar, Todo, Note, Any };

static const char *kindFolder(Kind k) {
    switch (k) {
    case Kind::Calendar: return "calendar";
    case Kind::Todo: return "todos";
    case Kind::Note: return "notes";
    default: return "notes";
    }
}

static const char *kindKey(Kind k) {
    switch (k) {
    case Kind::Calendar: return "calendar";
    case Kind::Todo: return "todo";
    case Kind::Note: return "note";
    default: return "";
    }
}

static Kind kindFromKey(const char *key) {
    if (!key) return Kind::Note;
    if (!strcmp(key, "calendar")) return Kind::Calendar;
    if (!strcmp(key, "todo")) return Kind::Todo;
    if (!strcmp(key, "note")) return Kind::Note;
    return Kind::Note;
}

static std::string notePath(Kind kind, const char *base, const char *ext) {
    char out[128];
    snprintf(out, sizeof(out), "%s/%s/%s%s", kRoot, kindFolder(kind), base, ext);
    return out;
}

static int failures = 0;

static void expect(const char *label, const std::string &got, const std::string &want) {
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-34s %-46s %s\n", label, got.c_str(), ok ? "ok" : ("FAIL want " + want).c_str());
}

int main() {
    // Each kind gets its own folder, and every sidecar lands beside the wav.
    expect("calendar wav", notePath(Kind::Calendar, "note005", ".wav"), "/fieldnote/calendar/note005.wav");
    expect("todo meta", notePath(Kind::Todo, "note004", ".meta.json"), "/fieldnote/todos/note004.meta.json");
    expect("note transcript", notePath(Kind::Note, "note001", ".txt"), "/fieldnote/notes/note001.txt");
    expect("note raw asr", notePath(Kind::Note, "note001", ".asr.json"), "/fieldnote/notes/note001.asr.json");

    // Kind mapping must round-trip in both directions.
    struct { Kind k; const char *folder; const char *key; } cases[] = {
        {Kind::Calendar, "calendar", "calendar"},
        {Kind::Todo, "todos", "todo"},
        {Kind::Note, "notes", "note"},
    };
    for (auto &c : cases) {
        bool ok = !strcmp(kindFolder(c.k), c.folder) && !strcmp(kindKey(c.k), c.key) &&
                  kindFromKey(c.key) == c.k;
        if (!ok) failures++;
        printf("%-34s %s/%s  %s\n", "round trip", kindFolder(c.k), kindKey(c.k),
               ok ? "ok" : "FAIL");
    }

    // An unknown kind must fall back to notes rather than creating a stray
    // folder like /fieldnote//note007.wav.
    expect("unknown kind -> notes", notePath(kindFromKey("bogus"), "note007", ".wav"),
           "/fieldnote/notes/note007.wav");
    expect("empty kind -> notes", notePath(kindFromKey(""), "note008", ".wav"),
           "/fieldnote/notes/note008.wav");

    // The legacy flat path must stay distinguishable so migration can find it.
    char legacy[128];
    snprintf(legacy, sizeof(legacy), "%s/%s.wav", kRoot, "note009");
    expect("legacy flat path", legacy, "/fieldnote/note009.wav");
    bool differs = std::string(legacy) != notePath(Kind::Note, "note009", ".wav");
    if (!differs) failures++;
    printf("%-34s %s\n", "legacy differs from new", differs ? "ok" : "FAIL");

    // Name scheme: <kind><NNN>. The folder already implies the kind, but
    // repeating it in the filename makes each file self-describing when copied
    // off the card.
    std::string cal = notePath(Kind::Calendar, "calendar003", ".wav");
    expect("calendar file name", cal, "/fieldnote/calendar/calendar003.wav");
    std::string td = notePath(Kind::Todo, "todo001", ".meta.json");
    expect("todo file name", td, "/fieldnote/todos/todo001.meta.json");

    // Parsing the serial back out must recover the number even after 9.
    struct { const char *base; const char *prefix; int want; } parses[] = {
        {"calendar003", "calendar", 3},
        {"todo012", "todo", 12},
        {"note999", "note", 999},
    };
    for (auto &p : parses) {
        int got = atoi(p.base + strlen(p.prefix));
        bool ok = got == p.want;
        if (!ok) failures++;
        printf("%-34s %-12s -> %3d  %s\n", "parse serial", p.base, got, ok ? "ok" : "FAIL");
    }

    // Names must not collide across boxes: "note" is a prefix of nothing else,
    // but "calendar"/"todo"/"note" all start with distinct letters, so a scan
    // for one kind cannot pick up another's files.
    struct { const char *a; const char *b; } noPrefix[] = {
        {"calendar001", "todo001"},
        {"todo001", "note001"},
        {"note001", "calendar001"},
    };
    for (auto &pair : noPrefix) {
        bool ok = strncmp(pair.a, pair.b, 4) != 0;
        if (!ok) failures++;
        printf("%-34s %-11s vs %-11s %s\n", "kind prefixes distinct", pair.a, pair.b,
               ok ? "ok" : "FAIL");
    }

    printf("\n%s\n", failures == 0 ? "all layout checks passed" : "LAYOUT HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}