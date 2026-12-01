// Host-side check: daily repeat expands to a short dues/actions window
// (not 365*2 rows). Mirrors expandRepeatWindow() in src/store.cpp.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

static int failures = 0;

static bool shiftIsoDate(const char *iso10, int deltaDays, char *out, size_t n) {
    int y = 0, m = 0, d = 0;
    if (!iso10 || strlen(iso10) < 10 || !out || n < 11) return false;
    if (sscanf(iso10, "%d-%d-%d", &y, &m, &d) != 3) return false;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d + deltaDays;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) return false;
    struct tm local = *localtime(&t);
    snprintf(out, n, "%04d-%02d-%02d", local.tm_year + 1900, local.tm_mon + 1,
             local.tm_mday);
    return true;
}

static int cmpIsoDate10(const char *a, const char *b) { return strncmp(a, b, 10); }

static const int kMaxRepeatOcc = 16;
static const int kDuesLen = 400;
static const int kActionsLen = 512;

struct Expanded {
    char due[20];
    char dues[kDuesLen];
    char actions[kActionsLen];
    int occ;
};

static Expanded expandDaily(const char *from, const char *until, const char *timesNl,
                            const char *action, const char *today) {
    Expanded e = {};
    e.occ = 0;
    char start[11] = "";
    if (cmpIsoDate10(today, from) < 0) {
        memcpy(start, from, 10);
        start[10] = 0;
    } else {
        memcpy(start, today, 10);
        start[10] = 0;
    }
    if (cmpIsoDate10(start, until) > 0) return e;

    char times[4][6];
    int nTimes = 0;
    const char *p = timesNl;
    while (*p && nTimes < 4) {
        while (*p == '\n' || *p == ' ') p++;
        if (!*p) break;
        if (p[2] == ':' && nTimes < 4) {
            memcpy(times[nTimes], p, 5);
            times[nTimes][5] = 0;
            nTimes++;
            p += 5;
        } else {
            while (*p && *p != '\n') p++;
        }
    }
    if (nTimes <= 0) return e;

    size_t duo = 0, ao = 0;
    char day[11];
    memcpy(day, start, 11);
    for (int dayNo = 0; dayNo < 40 && e.occ < kMaxRepeatOcc; dayNo++) {
        if (cmpIsoDate10(day, until) > 0) break;
        for (int t = 0; t < nTimes && e.occ < kMaxRepeatOcc; t++) {
            char iso[20];
            snprintf(iso, sizeof(iso), "%sT%s", day, times[t]);
            size_t isoLen = strlen(iso);
            size_t actLen = strlen(action);
            if (duo + (duo ? 1 : 0) + isoLen + 1 > sizeof(e.dues)) break;
            if (ao + (ao ? 1 : 0) + actLen + 1 > sizeof(e.actions)) break;
            if (duo) e.dues[duo++] = '\n';
            memcpy(e.dues + duo, iso, isoLen);
            duo += isoLen;
            e.dues[duo] = 0;
            if (ao) e.actions[ao++] = '\n';
            memcpy(e.actions + ao, action, actLen);
            ao += actLen;
            e.actions[ao] = 0;
            if (!e.due[0]) snprintf(e.due, sizeof(e.due), "%s", iso);
            e.occ++;
        }
        char next[11];
        if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
        memcpy(day, next, 11);
    }
    return e;
}

static bool hasToday(const Expanded &e, const char *today) {
    if (e.due[0] && !strncmp(e.due, today, 10)) return true;
    const char *p = e.dues;
    while (*p) {
        while (*p == '\n') p++;
        if (!*p) break;
        if (!strncmp(p, today, 10)) return true;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static void expect(bool ok, const char *label) {
    if (!ok) failures++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", label);
}

int main() {
    const char *today = "2026-11-18";
    const char *from = "2026-11-18";
    const char *until = "2027-11-18";
    Expanded e = expandDaily(from, until, "08:00\n20:00", "吃药", today);

    printf("occ=%d due=%s\n", e.occ, e.due);
    printf("dues first lines:\n");
    const char *p = e.dues;
    for (int i = 0; i < 4 && *p; i++) {
        const char *nl = strchr(p, '\n');
        if (nl) {
            printf("  %.*s\n", (int)(nl - p), p);
            p = nl + 1;
        } else {
            printf("  %s\n", p);
            break;
        }
    }

    expect(e.occ == 16, "caps at 16 occurrences (doneMask limit)");
    expect(hasToday(e, today), "includes today");
    expect(!strncmp(e.due, "2026-11-18T08:00", 16), "earliest due is today 08:00");
    expect(strstr(e.dues, "2026-11-18T20:00") != nullptr, "includes today evening");
    expect(strstr(e.dues, "2026-11-25T08:00") != nullptr, "includes day+7 morning");
    // 16 occ / 2 times = 8 days → last day is Nov 25, not a year out
    expect(strstr(e.dues, "2027-01-01") == nullptr, "does not expand the whole year");
    expect(strstr(e.actions, "吃药") != nullptr, "action text present");

    // Before from: window starts at from
    Expanded early = expandDaily("2026-12-01", until, "09:00", "维生素", today);
    expect(early.occ > 0 && !strncmp(early.due, "2026-12-01T09:00", 16),
           "before from → start at from");

    // After until: nothing
    Expanded late = expandDaily(from, "2026-11-01", "08:00", "吃药", today);
    expect(late.occ == 0, "today after until → empty");

    // Weekly Mon–Fri × 2 times (mirror store.cpp weekly expand)
    auto expandWeekly = [&](const char *wFrom, const char *wUntil, uint8_t mask,
                            const char *timesNl, const char *action,
                            const char *wToday) -> Expanded {
        Expanded we = {};
        char start[11] = "";
        if (cmpIsoDate10(wToday, wFrom) < 0) {
            memcpy(start, wFrom, 10);
            start[10] = 0;
        } else {
            memcpy(start, wToday, 10);
            start[10] = 0;
        }
        if (cmpIsoDate10(start, wUntil) > 0) return we;
        char times[4][6];
        int nTimes = 0;
        const char *tp = timesNl;
        while (*tp && nTimes < 4) {
            while (*tp == '\n' || *tp == ' ') tp++;
            if (!*tp) break;
            if (tp[2] == ':') {
                memcpy(times[nTimes], tp, 5);
                times[nTimes][5] = 0;
                nTimes++;
                tp += 5;
            } else {
                while (*tp && *tp != '\n') tp++;
            }
        }
        if (nTimes <= 0 || !mask) return we;
        size_t duo = 0, ao = 0;
        char day[11];
        memcpy(day, start, 11);
        for (int dayNo = 0; dayNo < 60 && we.occ < kMaxRepeatOcc; dayNo++) {
            if (cmpIsoDate10(day, wUntil) > 0) break;
            int y = 0, m = 0, d = 0;
            sscanf(day, "%d-%d-%d", &y, &m, &d);
            struct tm tm = {};
            tm.tm_year = y - 1900;
            tm.tm_mon = m - 1;
            tm.tm_mday = d;
            tm.tm_hour = 12;
            tm.tm_isdst = -1;
            time_t tt = mktime(&tm);
            int wd = (tt == (time_t)-1) ? -1 : localtime(&tt)->tm_wday;
            if (wd >= 0 && (mask & (1u << wd))) {
                for (int t = 0; t < nTimes && we.occ < kMaxRepeatOcc; t++) {
                    char iso[20];
                    snprintf(iso, sizeof(iso), "%sT%s", day, times[t]);
                    size_t isoLen = strlen(iso);
                    size_t actLen = strlen(action);
                    if (duo + (duo ? 1 : 0) + isoLen + 1 > sizeof(we.dues)) break;
                    if (ao + (ao ? 1 : 0) + actLen + 1 > sizeof(we.actions)) break;
                    if (duo) we.dues[duo++] = '\n';
                    memcpy(we.dues + duo, iso, isoLen);
                    duo += isoLen;
                    we.dues[duo] = 0;
                    if (ao) we.actions[ao++] = '\n';
                    memcpy(we.actions + ao, action, actLen);
                    ao += actLen;
                    we.actions[ao] = 0;
                    if (!we.due[0]) snprintf(we.due, sizeof(we.due), "%s", iso);
                    we.occ++;
                }
            }
            char next[11];
            if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
            memcpy(day, next, 11);
        }
        return we;
    };
    // 2026-11-23 is Monday. MO..FR = bits 1..5
    uint8_t monFri = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
    Expanded wk = expandWeekly("2026-11-23", "2026-11-27", monFri, "07:30\n17:30",
                               "远程打卡", "2026-11-23");
    expect(wk.occ == 10, "Mon-Fri x2 times = 10 occ in one week");
    expect(strstr(wk.dues, "2026-11-23T07:30") != nullptr, "includes Monday morning");
    expect(strstr(wk.dues, "2026-11-27T17:30") != nullptr, "includes Friday evening");
    expect(strstr(wk.dues, "2026-11-22") == nullptr, "skips Sunday before from");
    expect(strstr(wk.dues, "2026-11-28") == nullptr, "skips Saturday after until");

    // Monthly multi: 1st + 15th
    auto expandMonthly = [&](const char *mFrom, const char *mUntil, const int *mds, int nMd,
                             const char *mToday) -> Expanded {
        Expanded me = {};
        char start[11] = "";
        if (cmpIsoDate10(mToday, mFrom) < 0) {
            memcpy(start, mFrom, 10);
            start[10] = 0;
        } else {
            memcpy(start, mToday, 10);
            start[10] = 0;
        }
        if (cmpIsoDate10(start, mUntil) > 0) return me;
        int y = 0, mo = 0, d = 0;
        sscanf(start, "%d-%d-%d", &y, &mo, &d);
        size_t duo = 0, ao = 0;
        const char *action = "交房租";
        for (int i = 0; i < 36 && me.occ < kMaxRepeatOcc; i++) {
            static const int mdays[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
            int dim = mdays[mo];
            if (mo == 2) {
                bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
                dim = leap ? 29 : 28;
            }
            bool pastUntil = false;
            for (int di = 0; di < nMd && me.occ < kMaxRepeatOcc; di++) {
                int useDay = mds[di];
                if (useDay > dim) continue;
                char day[11];
                snprintf(day, sizeof(day), "%04d-%02d-%02d", y, mo, useDay);
                if (cmpIsoDate10(day, mFrom) < 0) continue;
                if (cmpIsoDate10(day, start) < 0) continue;
                if (cmpIsoDate10(day, mUntil) > 0) {
                    pastUntil = true;
                    break;
                }
                size_t isoLen = 10, actLen = strlen(action);
                if (duo + (duo ? 1 : 0) + isoLen + 1 > sizeof(me.dues)) break;
                if (ao + (ao ? 1 : 0) + actLen + 1 > sizeof(me.actions)) break;
                if (duo) me.dues[duo++] = '\n';
                memcpy(me.dues + duo, day, isoLen);
                duo += isoLen;
                me.dues[duo] = 0;
                if (ao) me.actions[ao++] = '\n';
                memcpy(me.actions + ao, action, actLen);
                ao += actLen;
                me.actions[ao] = 0;
                if (!me.due[0]) snprintf(me.due, sizeof(me.due), "%s", day);
                me.occ++;
            }
            if (pastUntil) break;
            mo++;
            if (mo > 12) {
                mo = 1;
                y++;
            }
        }
        return me;
    };
    int rentDays[] = {1, 15};
    Expanded rent = expandMonthly("2026-11-01", "2027-11-01", rentDays, 2, "2026-11-21");
    expect(strstr(rent.dues, "2026-12-01") != nullptr, "monthly multi includes Dec 1");
    expect(strstr(rent.dues, "2026-12-15") != nullptr, "monthly multi includes Dec 15");
    expect(strstr(rent.dues, "2026-11-01") == nullptr, "monthly multi skips Nov 1 before today");

    // Yearly multi: 03-12 + 10-01
    auto expandYearly = [&](const char *yFrom, const char *yUntil, int mo1, int d1, int mo2,
                            int d2, const char *yToday) -> Expanded {
        Expanded ye = {};
        char start[11] = "";
        if (cmpIsoDate10(yToday, yFrom) < 0) {
            memcpy(start, yFrom, 10);
            start[10] = 0;
        } else {
            memcpy(start, yToday, 10);
            start[10] = 0;
        }
        struct {
            int month, day;
        } dates[2] = {{mo1, d1}, {mo2, d2}};
        int y = 0, mo = 0, d = 0;
        sscanf(start, "%d-%d-%d", &y, &mo, &d);
        size_t duo = 0, ao = 0;
        const char *action = "纪念日";
        for (int i = 0; i < 20 && ye.occ < kMaxRepeatOcc; i++, y++) {
            bool pastUntil = false;
            for (int di = 0; di < 2 && ye.occ < kMaxRepeatOcc; di++) {
                char day[11];
                snprintf(day, sizeof(day), "%04d-%02d-%02d", y, dates[di].month, dates[di].day);
                if (cmpIsoDate10(day, yFrom) < 0) continue;
                if (cmpIsoDate10(day, start) < 0) continue;
                if (cmpIsoDate10(day, yUntil) > 0) {
                    pastUntil = true;
                    break;
                }
                size_t isoLen = 10, actLen = strlen(action);
                if (duo + (duo ? 1 : 0) + isoLen + 1 > sizeof(ye.dues)) break;
                if (ao + (ao ? 1 : 0) + actLen + 1 > sizeof(ye.actions)) break;
                if (duo) ye.dues[duo++] = '\n';
                memcpy(ye.dues + duo, day, isoLen);
                duo += isoLen;
                ye.dues[duo] = 0;
                if (ao) ye.actions[ao++] = '\n';
                memcpy(ye.actions + ao, action, actLen);
                ao += actLen;
                ye.actions[ao] = 0;
                if (!ye.due[0]) snprintf(ye.due, sizeof(ye.due), "%s", day);
                ye.occ++;
            }
            if (pastUntil) break;
        }
        return ye;
    };
    Expanded ann = expandYearly("2026-11-21", "2036-11-21", 3, 12, 10, 1, "2026-11-21");
    expect(strstr(ann.dues, "2027-03-12") != nullptr, "yearly multi includes next Mar 12");
    expect(strstr(ann.dues, "2027-10-01") != nullptr, "yearly multi includes next Oct 1");
    expect(strstr(ann.dues, "2026-10-01") == nullptr, "yearly multi skips past Oct 1");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
