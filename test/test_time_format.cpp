// Host-side check of the recording-time formatting used on the web card.
//
// "2026-11-14T01:23" has to become "14 Nov 2026, 01:23". The pieces are all
// substrings of a fixed-width ISO string, so an off-by-one silently produces
// nonsense like "14 Nox 2026" or a blank month.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int failures = 0;

static std::string pretty(const char *iso) {
    if (!iso || !iso[0]) return "";
    std::string c(iso);
    if (c.size() < 10) return "";
    std::string date = c.substr(0, 10);
    std::string time = c.size() >= 16 ? c.substr(11, 5) : "";

    static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int mo = atoi(date.substr(5, 2).c_str());
    std::string out = std::to_string(atoi(date.substr(8, 2).c_str())) + " " +
                      (mo >= 1 && mo <= 12 ? mon[mo - 1] : "") + " " + date.substr(0, 4);
    if (!time.empty()) out += ", " + time;
    return out;
}

static void expect(const char *iso, const char *want) {
    std::string got = pretty(iso);
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-22s -> %-24s %s\n", iso && iso[0] ? iso : "(empty)",
           got.empty() ? "(nothing)" : got.c_str(), ok ? "ok" : "FAIL");
    if (!ok) printf("   wanted: %s\n", want);
}

int main() {
    expect("2026-11-14T01:23", "14 Nov 2026, 01:23");
    expect("2026-01-01T00:00", "1 Jan 2026, 00:00");
    expect("2026-12-31T23:59", "31 Dec 2026, 23:59");
    expect("2026-11-14", "14 Nov 2026");          // date only, no clock
    expect("2026-03-05T09:07", "5 Mar 2026, 09:07");

    // Degraded input must not crash or print junk.
    expect("", "");
    expect("2026", "");
    expect("garbage", "");

    // Every month maps to the right abbreviation.
    const char *want[] = {"1 Jan 2026", "1 Feb 2026", "1 Mar 2026", "1 Apr 2026",
                          "1 May 2026", "1 Jun 2026", "1 Jul 2026", "1 Aug 2026",
                          "1 Sep 2026", "1 Oct 2026", "1 Nov 2026", "1 Dec 2026"};
    for (int m = 1; m <= 12; m++) {
        char iso[24];
        snprintf(iso, sizeof(iso), "2026-%02d-01", m);
        std::string got = pretty(iso);
        bool ok = got == want[m - 1];
        if (!ok) failures++;
        if (!ok) printf("month %2d -> %s  FAIL (want %s)\n", m, got.c_str(), want[m - 1]);
    }
    printf("month mapping across all 12  %s\n", failures == 0 ? "ok" : "FAIL");

    printf("\n%s\n", failures == 0 ? "all time format checks passed" : "TIME FORMAT HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
