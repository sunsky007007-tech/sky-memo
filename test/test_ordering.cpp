// Host-side check of the note ordering logic.
//
// FAT32 returns directory entries in physical order, so the on-screen list
// drifted from the file numbers (calendar004 showed up third). The fix sorts by
// the serial embedded in the name, which only works if that serial is parsed
// correctly, so both are checked here.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

// Mirrors store.cpp: first run of digits in the name.
static int serialOf(const char *base) {
    if (!base) return 0;
    const char *p = base;
    while (*p && (*p < '0' || *p > '9')) p++;
    return (*p >= '0' && *p <= '9') ? atoi(p) : 0;
}

static void expectSerial(const char *name, int want) {
    int got = serialOf(name);
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-20s -> %3d  %s\n", name, got, ok ? "ok" : "FAIL");
}

// Insertion sort, matching the firmware.
static void sortBySerial(std::vector<std::string> &v) {
    for (size_t i = 1; i < v.size(); i++) {
        std::string key = v[i];
        int j = (int)i - 1;
        while (j >= 0 && serialOf(v[j].c_str()) > serialOf(key.c_str())) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
}

static void expectOrder(const char *label, std::vector<std::string> input,
                        const std::vector<std::string> &want) {
    sortBySerial(input);
    bool ok = input == want;
    if (!ok) failures++;
    printf("%-32s ", label);
    for (size_t i = 0; i < input.size(); i++) printf("%s%s", input[i].c_str(),
                                                     i + 1 < input.size() ? "," : "");
    printf("  %s\n", ok ? "ok" : "FAIL");
}

int main() {
    printf("== serial parsing ==\n");
    expectSerial("calendar001", 1);
    expectSerial("calendar004", 4);
    expectSerial("calendar012", 12);
    expectSerial("todo001", 1);
    expectSerial("note003", 3);
    expectSerial("pending007", 7);
    expectSerial("failed002", 2);
    // Names without digits must not crash or produce garbage.
    expectSerial("planner", 0);
    expectSerial("", 0);

    printf("\n== ordering ==\n");
    // The exact scrambled order FAT32 produced on the device.
    expectOrder("scrambled calendar", {"calendar002", "calendar004", "calendar001", "calendar003"},
                {"calendar001", "calendar002", "calendar003", "calendar004"});
    // Already sorted input must be unchanged.
    expectOrder("sorted stays put", {"calendar001", "calendar002", "calendar003"},
                {"calendar001", "calendar002", "calendar003"});
    // Reverse input.
    expectOrder("reverse", {"calendar003", "calendar002", "calendar001"},
                {"calendar001", "calendar002", "calendar003"});
    // Numeric, not lexicographic: 10 must come after 9.
    expectOrder("numeric not lexical",
                {"calendar010", "calendar009", "calendar002", "calendar001"},
                {"calendar001", "calendar002", "calendar009", "calendar010"});
    // Single and empty.
    expectOrder("single", {"calendar005"}, {"calendar005"});
    expectOrder("empty", {}, {});

    printf("\n== display id ==\n");
    // The list shows the filename serial, so this must be stable regardless of
    // position. A note at row 3 whose file is calendar004 shows #004.
    struct { const char *file; int want; } ids[] = {
        {"calendar001", 1}, {"calendar004", 4}, {"todo002", 2}, {"note010", 10},
    };
    for (auto &id : ids) {
        int got = serialOf(id.file);
        bool ok = got == id.want;
        if (!ok) failures++;
        printf("%-20s -> #%03d  %s\n", id.file, got, ok ? "ok" : "FAIL");
    }

    printf("\n%s\n", failures == 0 ? "all ordering checks passed" : "ORDERING HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
