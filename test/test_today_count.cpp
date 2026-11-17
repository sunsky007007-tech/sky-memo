// Host-side check of the "TODAY" counter rule.
//
// The counter answers "what is on today's plate", so a commitment tomorrow must
// not count (that was the reported bug: a meeting on 2026-11-15 inflated the
// count), and an overdue one must not either. Only an exact date match does.
#include <cstdio>
#include <cstring>

static int failures = 0;

// Mirrors memoActiveOnDate: due or any dues[] line's date matches today.
static bool countsForToday(const char *due, const char *today, const char *dues = nullptr) {
    if (!today || !today[0]) return false;
    if (due && due[0] && strncmp(due, today, 10) == 0) return true;
    if (!dues || !dues[0]) return false;
    const char *p = dues;
    while (*p) {
        while (*p == '\n' || *p == '\r') p++;
        if (!*p) break;
        if (strncmp(p, today, 10) == 0) return true;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static void expect(const char *label, const char *due, const char *today, bool want,
                   const char *dues = nullptr) {
    bool got = countsForToday(due, today, dues);
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-42s due=%-18s today=%-12s -> %-5s %s\n", label,
           due && due[0] ? due : "(none)", today && today[0] ? today : "(none)",
           got ? "count" : "skip", ok ? "ok" : "FAIL");
}

int main() {
    const char *today = "2026-11-14";

    printf("== the reported case ==\n");
    // A meeting tomorrow must not appear in today's count.
    expect("meeting tomorrow excluded", "2026-11-15T15:30", today, false);
    // Something due today does count, with or without a clock time.
    expect("due today, date only", "2026-11-14", today, true);
    expect("due today, with time", "2026-11-14T15:30", today, true);
    expect("due today, midnight", "2026-11-14T00:00", today, true);

    printf("\n== overdue and future ==\n");
    expect("yesterday excluded", "2026-11-13", today, false);
    expect("last week excluded", "2026-11-07T09:00", today, false);
    expect("next week excluded", "2026-11-21", today, false);
    expect("next month excluded", "2026-12-01T10:00", today, false);

    printf("\n== month and year boundaries ==\n");
    expect("month end matches", "2026-11-30", "2026-11-30", true);
    expect("month end vs next month", "2026-12-01", "2026-11-30", false);
    expect("year end matches", "2026-12-31", "2026-12-31", true);
    expect("year end vs new year", "2027-01-01", "2026-12-31", false);
    // Same month and day, different year: must not match.
    expect("same day different year", "2025-11-14", today, false);

    printf("\n== degraded input ==\n");
    expect("no due date", "", today, false);
    expect("no today known", "2026-11-14", "", false);
    expect("both empty", "", "", false);

    printf("\n== multi-day dues (one note) ==\n");
    const char *punch =
        "2026-11-16T07:30\n2026-11-16T17:30\n2026-11-17T07:30\n2026-11-17T17:30\n"
        "2026-11-18T07:30\n2026-11-18T17:30\n2026-11-19T07:30\n2026-11-19T17:30\n"
        "2026-11-20T07:30\n2026-11-20T17:30";
    // Earliest due is Monday; still counts on Wednesday via dues[].
    expect("punch Sun excluded", "2026-11-16T07:30", "2026-11-15", false, punch);
    expect("punch Mon included", "2026-11-16T07:30", "2026-11-16", true, punch);
    expect("punch Wed included", "2026-11-16T07:30", "2026-11-18", true, punch);
    expect("punch next week out", "2026-11-16T07:30", "2026-11-23", false, punch);

    printf("\n== the real dataset ==\n");
    // Current calendar contents on the device.
    struct { const char *name; const char *due; bool want; } real[] = {
        {"calendar001", "2026-11-13", false},          // overdue
        {"calendar002", "2026-11-13", false},          // overdue
        {"calendar003", "2026-11-14", true},           // today
        {"calendar004", "2026-11-14", true},           // today
        {"calendar005", "2026-11-15T15:30", false},    // tomorrow
    };
    int counted = 0;
    for (auto &r : real) {
        bool got = countsForToday(r.due, today);
        if (got) counted++;
        bool ok = got == r.want;
        if (!ok) failures++;
        printf("%-16s %-18s -> %-5s %s\n", r.name, r.due, got ? "count" : "skip",
               ok ? "ok" : "FAIL");
    }
    printf("expected CALENDAR count = 2, got %d  %s\n", counted,
           counted == 2 ? "ok" : "FAIL");
    if (counted != 2) failures++;

    printf("\n%s\n", failures == 0 ? "all counter checks passed" : "COUNTER HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
