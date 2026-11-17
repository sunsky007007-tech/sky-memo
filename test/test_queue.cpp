// Host-side check of the pending queue state machine.
//
// The queue decides when to retry, when to give up, and what the files are
// named at each stage. Getting that wrong either loses audio or burns API
// tokens forever, so the rules are checked here rather than on the device.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const int kMaxTries = 3;

static int failures = 0;

// Mirrors queue.cpp: which action should be taken for a note with `tries`
// recorded failures.
enum class Action { Retry, GiveUp };

static Action decide(int tries, bool online, bool hasKey) {
    if (tries >= kMaxTries) return Action::GiveUp;
    if (!online || !hasKey) return Action::Retry;  // wait, do not give up
    return Action::Retry;
}

// Mirrors queue.cpp: should the loop act at all right now?
static bool shouldRun(bool online, bool hasKey, int pending, bool busy) {
    if (busy) return false;
    if (!online || !hasKey) return false;
    if (pending <= 0) return false;
    return true;
}

static void expectAction(const char *label, int tries, bool online, bool hasKey,
                         Action want) {
    Action got = decide(tries, online, hasKey);
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-46s tries=%d online=%d key=%d -> %-6s %s\n", label, tries, (int)online,
           (int)hasKey, got == Action::Retry ? "retry" : "giveup", ok ? "ok" : "FAIL");
}

static void expectRun(const char *label, bool online, bool hasKey, int pending, bool busy,
                      bool want) {
    bool got = shouldRun(online, hasKey, pending, busy);
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-46s -> %-5s %s\n", label, got ? "run" : "idle", ok ? "ok" : "FAIL");
}

// The name at each stage, so a note is always identifiable on the card.
static std::string pendingName(int serial) {
    char b[32];
    snprintf(b, sizeof(b), "pending%03d", serial);
    return b;
}
static std::string failedName(int serial) {
    char b[32];
    snprintf(b, sizeof(b), "failed%03d", serial);
    return b;
}
static std::string kindName(const char *kind, int serial) {
    char b[32];
    snprintf(b, sizeof(b), "%s%03d", kind, serial);
    return b;
}

int main() {
    printf("== when to run ==\n");
    expectRun("online, key, 1 pending", true, true, 1, false, true);
    expectRun("offline", false, true, 1, false, false);
    expectRun("no key", true, false, 1, false, false);
    expectRun("queue empty", true, true, 0, false, false);
    expectRun("already busy", true, true, 1, true, false);

    printf("\n== retry vs give up ==\n");
    expectAction("first failure of a new note", 0, true, true, Action::Retry);
    expectAction("second attempt", 1, true, true, Action::Retry);
    expectAction("third attempt", 2, true, true, Action::Retry);
    expectAction("fourth attempt gives up", 3, true, true, Action::GiveUp);
    expectAction("way past the limit", 9, true, true, Action::GiveUp);
    // Offline must never consume an attempt, or a note dies while unplugged.
    expectAction("offline with a fresh note", 0, false, true, Action::Retry);
    expectAction("offline but nearly out of tries", 2, false, true, Action::Retry);

    printf("\n== naming at each stage ==\n");
    struct { std::string got; std::string want; const char *label; } names[] = {
        {pendingName(1), "pending001", "staged"},
        {pendingName(12), "pending012", "staged, two digits"},
        {kindName("calendar", 4), "calendar004", "filed as calendar"},
        {kindName("todo", 2), "todo002", "filed as todo"},
        {kindName("note", 7), "note007", "filed as note"},
        {failedName(3), "failed003", "gave up"},
    };
    for (auto &n : names) {
        bool ok = n.got == n.want;
        if (!ok) failures++;
        printf("%-46s %-14s %s\n", n.label, n.got.c_str(), ok ? "ok" : "FAIL");
    }

    // The three prefixes must stay distinguishable so a folder scan for one
    // kind cannot pick up another's files, and pending must not collide either.
    printf("\n== prefix disjointness ==\n");
    const char *prefixes[] = {"pending", "failed", "calendar", "todo", "note"};
    for (int i = 0; i < 5; i++) {
        for (int j = i + 1; j < 5; j++) {
            const char *a = prefixes[i];
            const char *b = prefixes[j];
            size_t n = strlen(a) < strlen(b) ? strlen(a) : strlen(b);
            bool ok = strncmp(a, b, n) != 0;
            if (!ok) failures++;
            if (!ok) printf("%-46s %s vs %s FAIL\n", "prefix collision", a, b);
        }
    }
    if (failures == 0) printf("%-46s ok\n", "no prefix is a prefix of another");

    printf("\n%s\n", failures == 0 ? "all queue checks passed" : "QUEUE LOGIC HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
