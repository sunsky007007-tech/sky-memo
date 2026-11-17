// Host-side check of the due-date relative labelling.
//
// The card shows "Today" / "Tomorrow" / "Yesterday" when a due date is close,
// which requires a correct day difference. Off-by-one here would label a future
// task as due today, so month ends, leap years and year boundaries are checked.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int failures = 0;

// Howard Hinnant's days_from_civil, as used in net.cpp.
static long daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097L + (long)doe - 719468L;
}

static long dayIndex(const char *iso) {
    if (!iso || strlen(iso) < 10) return 0;
    std::string s(iso);
    int y = atoi(s.substr(0, 4).c_str());
    unsigned m = (unsigned)atoi(s.substr(5, 2).c_str());
    unsigned d = (unsigned)atoi(s.substr(8, 2).c_str());
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
    return daysFromCivil(y, m, d);
}

static const char *relative(const char *due, const char *today, int *out) {
    long diff = dayIndex(due) - dayIndex(today);
    if (out) *out = (int)diff;
    if (diff == 0) return "Today";
    if (diff == 1) return "Tomorrow";
    if (diff == -1) return "Yesterday";
    return "";
}

static void expect(const char *due, const char *today, const char *wantLabel, int wantDiff) {
    int diff = 0;
    const char *label = relative(due, today, &diff);
    bool ok = diff == wantDiff && !strcmp(label, wantLabel);
    if (!ok) failures++;
    printf("%s vs %s -> %-10s diff=%+3d  %s\n", due, today,
           label[0] ? label : "(none)", diff, ok ? "ok" : "FAIL");
}

int main() {
    const char *today = "2026-11-14";

    printf("== the three labelled cases ==\n");
    expect("2026-11-14", today, "Today", 0);
    expect("2026-11-15", today, "Tomorrow", 1);
    expect("2026-11-13", today, "Yesterday", -1);

    printf("\n== further out gets no label ==\n");
    expect("2026-11-16", today, "", 2);
    expect("2026-11-11", today, "", -3);
    expect("2026-12-01", today, "", 17);

    printf("\n== month boundaries ==\n");
    expect("2026-12-01", "2026-11-30", "Tomorrow", 1);
    expect("2026-11-30", "2026-12-01", "Yesterday", -1);
    expect("2026-02-01", "2026-01-31", "Tomorrow", 1);
    expect("2026-05-01", "2026-04-30", "Tomorrow", 1);

    printf("\n== year boundary ==\n");
    expect("2027-01-01", "2026-12-31", "Tomorrow", 1);
    expect("2026-12-31", "2027-01-01", "Yesterday", -1);

    printf("\n== leap year ==\n");
    // 2028 is a leap year, so February has 29 days.
    expect("2028-02-29", "2028-02-28", "Tomorrow", 1);
    expect("2028-03-01", "2028-02-29", "Tomorrow", 1);
    // 2027 is not: Feb 28 is the last day.
    expect("2027-03-01", "2027-02-28", "Tomorrow", 1);

    printf("\n== same date different year is not zero ==\n");
    expect("2025-11-14", today, "", -365);

    printf("\n== degraded input ==\n");
    // A missing or malformed date must not be reported as today.
    long bad = dayIndex("");
    printf("empty date index = %ld  %s\n", bad, bad == 0 ? "ok" : "FAIL");
    if (bad != 0) failures++;
    bad = dayIndex("garbage");
    printf("garbage index    = %ld  %s\n", bad, bad == 0 ? "ok" : "FAIL");
    if (bad != 0) failures++;

    printf("\n%s\n", failures == 0 ? "all relative-date checks passed"
                                  : "RELATIVE DATE HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
