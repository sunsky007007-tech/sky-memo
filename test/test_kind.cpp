// Host-side check of kindFromKey (UT-KIND-01).
#include <cstdio>
#include <cstring>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

enum class Kind { Calendar, Todo, Note, Any };

static Kind kindFromKey(const char *key) {
    if (!key) return Kind::Note;
    if (!strcmp(key, "calendar")) return Kind::Calendar;
    if (!strcmp(key, "todo")) return Kind::Todo;
    if (!strcmp(key, "note")) return Kind::Note;
    return Kind::Note;
}

static const char *kindKey(Kind k) {
    switch (k) {
    case Kind::Calendar:
        return "calendar";
    case Kind::Todo:
        return "todo";
    case Kind::Note:
        return "note";
    default:
        return "";
    }
}

int main() {
    printf("-- UT-KIND-01 kindFromKey --\n");
    CHECK(kindFromKey("calendar") == Kind::Calendar, "calendar");
    CHECK(kindFromKey("todo") == Kind::Todo, "todo");
    CHECK(kindFromKey("note") == Kind::Note, "note");
    CHECK(kindFromKey(nullptr) == Kind::Note, "null -> note");
    CHECK(kindFromKey("") == Kind::Note, "empty -> note");
    CHECK(kindFromKey("TODO") == Kind::Note, "wrong case -> note");
    CHECK(kindFromKey("todos") == Kind::Note, "folder name todos -> note");
    CHECK(kindFromKey("garbage") == Kind::Note, "garbage -> note");
    CHECK(kindFromKey("calendar ") == Kind::Note, "trailing space -> note");

    CHECK(!strcmp(kindKey(Kind::Calendar), "calendar"), "key calendar");
    CHECK(!strcmp(kindKey(Kind::Todo), "todo"), "key todo");
    CHECK(!strcmp(kindKey(Kind::Note), "note"), "key note");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
