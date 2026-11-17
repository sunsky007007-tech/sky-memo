// Host-side check of note serial naming (UT-SER-01).
//
// nextSerialForKind = highest existing serial + 1. Gaps from deletions are NOT
// reused; that is intentional and documented here.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

static int serialOf(const char *base) {
    if (!base) return 0;
    const char *p = base;
    while (*p && (*p < '0' || *p > '9')) p++;
    return (*p >= '0' && *p <= '9') ? atoi(p) : 0;
}

static int nextSerial(const std::vector<std::string> &names, const char *prefix) {
    size_t plen = strlen(prefix);
    int highest = 0;
    for (const auto &nm : names) {
        if (nm.compare(0, plen, prefix) != 0) continue;
        int n = atoi(nm.c_str() + plen);
        if (n > highest) highest = n;
    }
    return highest + 1;
}

int main() {
    printf("-- serialOf --\n");
    CHECK(serialOf("calendar004") == 4, "calendar004 -> 4");
    CHECK(serialOf("todo012") == 12, "todo012 -> 12");
    CHECK(serialOf("pending001") == 1, "pending001 -> 1");
    CHECK(serialOf("note") == 0, "no digits -> 0");
    CHECK(serialOf(nullptr) == 0, "null -> 0");

    printf("\n-- UT-SER-01 nextSerial after gaps --\n");
    {
        std::vector<std::string> names = {"todo001", "todo002", "todo003"};
        CHECK(nextSerial(names, "todo") == 4, "contiguous -> 4");
    }
    {
        // Deleted todo002; highest is still 3.
        std::vector<std::string> names = {"todo001", "todo003"};
        CHECK(nextSerial(names, "todo") == 4, "gap does not reuse 2; next is 4");
    }
    {
        std::vector<std::string> names = {"calendar010", "calendar002"};
        CHECK(nextSerial(names, "calendar") == 11, "uses max not count");
    }
    {
        std::vector<std::string> names;
        CHECK(nextSerial(names, "note") == 1, "empty box starts at 1");
    }
    {
        std::vector<std::string> names = {"todo001.wav", "note009"};  // wrong prefix ignored
        // Our simplified model strips extension? firmware uses base before scan.
        // Here we only match prefix at start of stem.
        std::vector<std::string> stems = {"todo001", "note009"};
        CHECK(nextSerial(stems, "todo") == 2, "other kinds ignored");
    }

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
