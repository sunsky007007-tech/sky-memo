#include "store.h"
#include "board.h"
#include "clock.h"
#include "cloud.h"
#include "rrule.h"
#include <Arduino.h>
#include <SD_MMC.h>
#include <cstring>
#include <ctime>
#include <esp_heap_caps.h>

// Files live in one of three folders under /fieldnote, chosen by the note's
// filed kind. Keeping them apart means the UI can list a box without reading
// every file, and it makes the card browsable from a computer.
static const char *kRoot = "/fieldnote";
static const char *kPendingDir = "/fieldnote/pending";

// PSRAM working cache of the SD catalog. Grows with the card; never pre-allocates
// the absolute kMaxItems/kMaxRules ceilings.
static IndexNote *items = nullptr;
static RruleIndex *gRulePool = nullptr;
static int gRuleCount = 0;
static int nItems = 0;
static int itemsCap = 0;
static int rulesCap = 0;
static bool sdOk = false;
static bool indexFullWarned = false;  // one warning per index rebuild, not per note

static bool ensureItemsCap(int need) {
    if (need < 0) return false;
    if (need > kMaxItems) {
        if (!indexFullWarned) {
            indexFullWarned = true;
            Serial.printf("[store] note catalog hit absolute cap (%d)\n", kMaxItems);
        }
        return itemsCap >= kMaxItems;
    }
    if (items && itemsCap >= need) return true;
    int neu = itemsCap > 0 ? itemsCap : 256;
    while (neu < need) {
        if (neu >= kMaxItems / 2) {
            neu = kMaxItems;
            break;
        }
        neu *= 2;
    }
    IndexNote *p = (IndexNote *)heap_caps_realloc(items, (size_t)neu * sizeof(IndexNote),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        Serial.printf("[store] PSRAM items realloc failed (%d -> %d)\n", itemsCap, neu);
        return false;
    }
    if (neu > itemsCap)
        memset(p + itemsCap, 0, (size_t)(neu - itemsCap) * sizeof(IndexNote));
    items = p;
    itemsCap = neu;
    return true;
}

static bool ensureRulesCap(int need) {
    if (need < 0) return false;
    if (need > kMaxRules) {
        Serial.printf("[store] rule pool hit absolute cap (%d)\n", kMaxRules);
        return rulesCap >= kMaxRules;
    }
    if (gRulePool && rulesCap >= need) return true;
    int neu = rulesCap > 0 ? rulesCap : 512;
    while (neu < need) {
        if (neu >= kMaxRules / 2) {
            neu = kMaxRules;
            break;
        }
        neu *= 2;
    }
    RruleIndex *p = (RruleIndex *)heap_caps_realloc(gRulePool, (size_t)neu * sizeof(RruleIndex),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        Serial.printf("[store] PSRAM rules realloc failed (%d -> %d)\n", rulesCap, neu);
        return false;
    }
    if (neu > rulesCap)
        memset(p + rulesCap, 0, (size_t)(neu - rulesCap) * sizeof(RruleIndex));
    gRulePool = p;
    rulesCap = neu;
    return true;
}

static bool ensureIndexMem() { return ensureItemsCap(1) && ensureRulesCap(1); }
static bool saveCatalog();  // durable SD catalog; body near storeBegin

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
    return endsWith(name, ".txt") || endsWith(name, ".json") ||
           endsWith(name, ".asr.parts");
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
    // Optional recurrence. daily / weekly / monthly / yearly.
    // expandRepeatWindow() fills a short rolling window into dues/actions;
    // Calendar web uses the rule via CAL_REPEATS.
    bool hasRepeat = false;
    char repeatFreq[12] = "";
    char repeatFrom[11] = "";
    char repeatUntil[11] = "";
    char repeatTimes[48] = "";   // newline-joined HH:MM; empty = all-day
    char repeatAction[kTitleLen] = "";
    char repeatByDay[28] = "";     // comma-joined MO..SU for weekly
    char repeatMonthdays[24] = ""; // comma-joined 1..31 for monthly
    char repeatDates[40] = "";     // comma-joined MM-DD for yearly
    int repeatMonthday = 0;  // legacy single day (monthly/yearly)
    int repeatMonth = 0;     // legacy single month for yearly
};

// Meta{} builds a temporary the size of the whole struct. On loopTask that
// temporary sits under expandRepeatWindow and trips the stack canary.
static void clearMeta(Meta &m) {
    memset(&m, 0, sizeof(m));
    m.kind = Kind::Note;
}

// doneMask is uint16_t → at most 16 tickable rows in the expanded window.
static const int kMaxRepeatOcc = 16;

static bool parseIsoDate(const char *iso, int &y, int &m, int &d) {
    if (!iso || strlen(iso) < 10) return false;
    y = atoi(iso);
    m = atoi(iso + 5);
    d = atoi(iso + 8);
    return y >= 1970 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

// Local midnight for a calendar day. TZ is CST-8; China has no DST, so day
// steps are exactly 86400s. Scan runs before clockBegin(), so set TZ here too.
static bool gTzReady = false;
static void ensureLocalTz() {
    if (gTzReady) return;
    setenv("TZ", "CST-8", 1);
    tzset();
    gTzReady = true;
}

static time_t dayStartTs(const char *iso) {
    int y = 0, m = 0, d = 0;
    if (!parseIsoDate(iso, y, m, d)) return 0;
    ensureLocalTz();
    struct tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_isdst = 0;
    return mktime(&t);
}

static bool shiftIsoDate(const char *iso10, int deltaDays, char *out, size_t n) {
    int y = 0, m = 0, d = 0;
    if (!parseIsoDate(iso10, y, m, d) || !out || n < 11) return false;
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

static int cmpIsoDate10(const char *a, const char *b) {
    if (!a || !b) return 0;
    return strncmp(a, b, 10);
}

static int daysInMonth(int y, int m) {
    static const int mdays[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
        return leap ? 29 : 28;
    }
    return mdays[m];
}

// tm_wday: 0=Sunday .. 6=Saturday. Returns -1 on bad date.
static int isoWday(const char *iso10) {
    int y = 0, m = 0, d = 0;
    if (!parseIsoDate(iso10, y, m, d)) return -1;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) return -1;
    return localtime(&t)->tm_wday;
}

// RFC5545-style MO..SU → bitmask with bit = tm_wday (SU=0 .. SA=6).
static uint8_t byDayMaskFromCodes(const char *codes) {
    if (!codes || !codes[0]) return 0;
    uint8_t mask = 0;
    auto add = [&](const char *a, const char *b, int wday) {
        const char *p = codes;
        while (*p) {
            while (*p == ',' || *p == ' ' || *p == '\n' || *p == '\r' || *p == '"') p++;
            if (!*p) break;
            if ((p[0] == a[0] || p[0] == b[0]) && (p[1] == a[1] || p[1] == b[1]))
                mask = (uint8_t)(mask | (1u << wday));
            while (*p && *p != ',' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '"')
                p++;
        }
    };
    add("SU", "su", 0);
    add("MO", "mo", 1);
    add("TU", "tu", 2);
    add("WE", "we", 3);
    add("TH", "th", 4);
    add("FR", "fr", 5);
    add("SA", "sa", 6);
    return mask;
}

// monthdays "1,15" and/or legacy monthday → sorted unique days (1..31), max 8.
static int collectMonthdays(const Meta &m, int days[8]) {
    int n = 0;
    auto push = [&](int d) {
        if (d < 1 || d > 31 || n >= 8) return;
        for (int i = 0; i < n; i++)
            if (days[i] == d) return;
        days[n++] = d;
    };
    const char *p = m.repeatMonthdays;
    while (*p && n < 8) {
        while (*p == ',' || *p == ' ' || *p == '\n') p++;
        if (!*p) break;
        if (*p >= '0' && *p <= '9') {
            int v = atoi(p);
            push(v);
            while (*p >= '0' && *p <= '9') p++;
        } else {
            p++;
        }
    }
    if (n == 0 && m.repeatMonthday >= 1 && m.repeatMonthday <= 31)
        push(m.repeatMonthday);
    // insertion sort
    for (int i = 1; i < n; i++) {
        int key = days[i], j = i - 1;
        while (j >= 0 && days[j] > key) {
            days[j + 1] = days[j];
            j--;
        }
        days[j + 1] = key;
    }
    return n;
}

struct YearDate {
    int month;
    int day;
};

// dates "03-12,10-01" and/or legacy month+monthday → sorted unique, max 6.
static int collectYearDates(const Meta &m, YearDate out[6]) {
    int n = 0;
    auto push = [&](int mo, int d) {
        if (mo < 1 || mo > 12 || d < 1 || d > 31 || n >= 6) return;
        for (int i = 0; i < n; i++)
            if (out[i].month == mo && out[i].day == d) return;
        out[n].month = mo;
        out[n].day = d;
        n++;
    };
    const char *p = m.repeatDates;
    while (*p && n < 6) {
        while (*p == ',' || *p == ' ' || *p == '\n') p++;
        if (!*p) break;
        // MM-DD
        if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' && p[2] == '-' &&
            p[3] >= '0' && p[3] <= '9' && p[4] >= '0' && p[4] <= '9') {
            int mo = (p[0] - '0') * 10 + (p[1] - '0');
            int d = (p[3] - '0') * 10 + (p[4] - '0');
            push(mo, d);
            p += 5;
        } else {
            p++;
        }
    }
    if (n == 0 && m.repeatMonth >= 1 && m.repeatMonth <= 12 && m.repeatMonthday >= 1 &&
        m.repeatMonthday <= 31)
        push(m.repeatMonth, m.repeatMonthday);
    for (int i = 1; i < n; i++) {
        YearDate key = out[i];
        int j = i - 1;
        while (j >= 0 && (out[j].month > key.month ||
                          (out[j].month == key.month && out[j].day > key.day))) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = key;
    }
    return n;
}

// Collect up to 4 HH:MM from newline-joined repeatTimes. Returns count; 0 means
// all-day (callers emit a date-only due).
static int collectRepeatTimes(const Meta &m, char times[4][6]) {
    int nTimes = 0;
    const char *p = m.repeatTimes;
    while (*p && nTimes < 4) {
        while (*p == '\n' || *p == '\r' || *p == ' ' || *p == ',') p++;
        if (!*p) break;
        if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' && p[2] == ':' &&
            p[3] >= '0' && p[3] <= '9' && p[4] >= '0' && p[4] <= '9') {
            memcpy(times[nTimes], p, 5);
            times[nTimes][5] = 0;
            nTimes++;
            p += 5;
        } else {
            while (*p && *p != '\n' && *p != ',' && *p != ' ') p++;
        }
    }
    return nTimes;
}

static bool appendRepeatOcc(Meta &m, size_t &duo, size_t &ao, int &occ, const char *iso,
                            const char *action) {
    if (!iso || !iso[0] || !action || occ >= kMaxRepeatOcc) return false;
    size_t isoLen = strlen(iso);
    size_t actLen = strlen(action);
    if (duo + (duo ? 1 : 0) + isoLen + 1 > sizeof(m.dues)) return false;
    if (ao + (ao ? 1 : 0) + actLen + 1 > sizeof(m.actions)) return false;
    if (duo) m.dues[duo++] = '\n';
    memcpy(m.dues + duo, iso, isoLen);
    duo += isoLen;
    m.dues[duo] = 0;
    if (ao) m.actions[ao++] = '\n';
    memcpy(m.actions + ao, action, actLen);
    ao += actLen;
    m.actions[ao] = 0;
    if (!m.due[0]) copyUtf8(m.due, sizeof(m.due), iso);
    occ++;
    return true;
}

// Expand meta.repeat into dues/actions for a short window starting at today
// (clamped to from/until). Keeps Today / Tasks / tick masks working without
// storing hundreds of dates on the card.
static void expandRepeatWindow(Meta &m) {
    if (!m.hasRepeat) return;
    if (!m.repeatFrom[0] || !m.repeatUntil[0]) return;

    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (!today[0]) {
        strncpy(today, m.repeatFrom, 10);
        today[10] = 0;
    }

    char start[11] = "";
    if (cmpIsoDate10(today, m.repeatFrom) < 0) {
        memcpy(start, m.repeatFrom, 10);
        start[10] = 0;
    } else {
        memcpy(start, today, 10);
        start[10] = 0;
    }
    if (cmpIsoDate10(start, m.repeatUntil) > 0) return;

    const char *action = m.repeatAction[0] ? m.repeatAction
                                           : (m.title[0] ? m.title : "提醒");
    char times[4][6];
    int nTimes = collectRepeatTimes(m, times);
    // All-day: one synthetic empty time so the loop runs once with date-only ISO.
    if (nTimes <= 0) {
        times[0][0] = 0;
        nTimes = 1;
    }

    m.dues[0] = 0;
    m.actions[0] = 0;
    m.due[0] = 0;
    size_t duo = 0, ao = 0;
    int occ = 0;

    if (!strcmp(m.repeatFreq, "daily")) {
        char day[11];
        memcpy(day, start, 11);
        bool allDay = !m.repeatTimes[0];
        for (int dayNo = 0; dayNo < 40 && occ < kMaxRepeatOcc; dayNo++) {
            if (cmpIsoDate10(day, m.repeatUntil) > 0) break;
            if (allDay) {
                if (!appendRepeatOcc(m, duo, ao, occ, day, action)) break;
            } else {
            for (int t = 0; t < nTimes && occ < kMaxRepeatOcc; t++) {
                if (!times[t][0]) continue;
                char iso[20];
                snprintf(iso, sizeof(iso), "%sT%s", day, times[t]);
                if (!appendRepeatOcc(m, duo, ao, occ, iso, action)) break;
            }
            }
            char next[11];
            if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
            memcpy(day, next, 11);
        }
        if (occ > 0) {
            Serial.printf("[repeat] daily %s..%s x%d -> %d occ (from %s)\n", m.repeatFrom,
                          m.repeatUntil, nTimes, occ, start);
        }
        return;
    }

    if (!strcmp(m.repeatFreq, "weekly")) {
        uint8_t mask = byDayMaskFromCodes(m.repeatByDay);
        if (!mask) return;  // weekly needs byDay; clock is optional (all-day)
        char day[11];
        memcpy(day, start, 11);
        bool allDay = !m.repeatTimes[0];
        for (int dayNo = 0; dayNo < 60 && occ < kMaxRepeatOcc; dayNo++) {
            if (cmpIsoDate10(day, m.repeatUntil) > 0) break;
            int wd = isoWday(day);
            if (wd >= 0 && (mask & (1u << wd))) {
                if (allDay) {
                    if (!appendRepeatOcc(m, duo, ao, occ, day, action)) break;
                } else {
                for (int t = 0; t < nTimes && occ < kMaxRepeatOcc; t++) {
                    if (!times[t][0]) continue;
                    char iso[20];
                    snprintf(iso, sizeof(iso), "%sT%s", day, times[t]);
                    if (!appendRepeatOcc(m, duo, ao, occ, iso, action)) break;
                }
                }
            }
            char next[11];
            if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
            memcpy(day, next, 11);
        }
        if (occ > 0) {
            Serial.printf("[repeat] weekly byDay=%s %s..%s x%d -> %d occ (from %s)\n",
                          m.repeatByDay, m.repeatFrom, m.repeatUntil, nTimes, occ, start);
        }
        return;
    }

    if (!strcmp(m.repeatFreq, "monthly")) {
        int mdays[8];
        int nDays = collectMonthdays(m, mdays);
        if (nDays <= 0) return;
        int y = 0, mo = 0, d = 0;
        if (!parseIsoDate(start, y, mo, d)) return;
        for (int i = 0; i < 36 && occ < kMaxRepeatOcc; i++) {
            int dim = daysInMonth(y, mo);
            bool pastUntil = false;
            for (int di = 0; di < nDays && occ < kMaxRepeatOcc; di++) {
                int useDay = mdays[di];
                if (useDay > dim) continue;
                char day[11];
                snprintf(day, sizeof(day), "%04d-%02d-%02d", y, mo, useDay);
                if (cmpIsoDate10(day, m.repeatFrom) < 0) continue;
                if (cmpIsoDate10(day, start) < 0) continue;
                if (cmpIsoDate10(day, m.repeatUntil) > 0) {
                    pastUntil = true;
                    break;
                }
                for (int t = 0; t < nTimes && occ < kMaxRepeatOcc; t++) {
                    char iso[20];
                    if (times[t][0])
                        snprintf(iso, sizeof(iso), "%sT%s", day, times[t]);
                    else
                        snprintf(iso, sizeof(iso), "%s", day);
                    if (!appendRepeatOcc(m, duo, ao, occ, iso, action)) break;
                }
            }
            if (pastUntil) break;
            mo++;
            if (mo > 12) {
                mo = 1;
                y++;
            }
        }
        if (occ > 0) {
            Serial.printf("[repeat] monthly days=%s %s..%s -> %d occ (from %s)\n",
                          m.repeatMonthdays[0] ? m.repeatMonthdays : "?", m.repeatFrom,
                          m.repeatUntil, occ, start);
        }
        return;
    }

    if (!strcmp(m.repeatFreq, "yearly")) {
        YearDate ydates[6];
        int nDates = collectYearDates(m, ydates);
        if (nDates <= 0) return;
        int y = 0, mo = 0, d = 0;
        if (!parseIsoDate(start, y, mo, d)) return;
        for (int i = 0; i < 20 && occ < kMaxRepeatOcc; i++, y++) {
            bool pastUntil = false;
            for (int di = 0; di < nDates && occ < kMaxRepeatOcc; di++) {
                int useDay = ydates[di].day;
                int useMo = ydates[di].month;
                if (useDay > daysInMonth(y, useMo)) continue;
                char day[11];
                snprintf(day, sizeof(day), "%04d-%02d-%02d", y, useMo, useDay);
                if (cmpIsoDate10(day, m.repeatFrom) < 0) continue;
                if (cmpIsoDate10(day, start) < 0) continue;
                if (cmpIsoDate10(day, m.repeatUntil) > 0) {
                    pastUntil = true;
                    break;
                }
                for (int t = 0; t < nTimes && occ < kMaxRepeatOcc; t++) {
                    char iso[20];
                    if (times[t][0])
                        snprintf(iso, sizeof(iso), "%sT%s", day, times[t]);
                    else
                        snprintf(iso, sizeof(iso), "%s", day);
                    if (!appendRepeatOcc(m, duo, ao, occ, iso, action)) break;
                }
            }
            if (pastUntil) break;
        }
        if (occ > 0) {
            Serial.printf("[repeat] yearly dates=%s %s..%s -> %d occ (from %s)\n",
                          m.repeatDates[0] ? m.repeatDates : "?", m.repeatFrom,
                          m.repeatUntil, occ, start);
        }
    }
}

static bool fieldStr(const String &body, const char *key, char *out, size_t n);

// Parses "repeat":{...} from meta.json body into Meta.
static void fieldRepeatObject(const String &body, Meta &out) {
    out.hasRepeat = false;
    out.repeatFreq[0] = out.repeatFrom[0] = out.repeatUntil[0] = 0;
    out.repeatTimes[0] = out.repeatAction[0] = out.repeatByDay[0] = 0;
    out.repeatMonthdays[0] = out.repeatDates[0] = 0;
    out.repeatMonthday = 0;
    out.repeatMonth = 0;
    int at = body.indexOf("\"repeat\":{");
    if (at < 0) at = body.indexOf("\"repeat\": {");
    if (at < 0) return;
    at = body.indexOf('{', at);
    if (at < 0) return;
    int depth = 0;
    int end = -1;
    for (int i = at; i < (int)body.length(); i++) {
        if (body[i] == '{') depth++;
        else if (body[i] == '}') {
            depth--;
            if (depth == 0) {
                end = i;
                break;
            }
        }
    }
    if (end < 0) return;
    String obj = body.substring(at, end + 1);
    fieldStr(obj, "freq", out.repeatFreq, sizeof(out.repeatFreq));
    fieldStr(obj, "from", out.repeatFrom, sizeof(out.repeatFrom));
    fieldStr(obj, "until", out.repeatUntil, sizeof(out.repeatUntil));
    fieldStr(obj, "action", out.repeatAction, sizeof(out.repeatAction));
    auto parseIntField = [&](const char *key, int lo, int hi) -> int {
        char pat[24];
        snprintf(pat, sizeof(pat), "\"%s\"", key);
        int kAt = obj.indexOf(pat);
        if (kAt < 0) return 0;
        kAt = obj.indexOf(':', kAt);
        if (kAt < 0) return 0;
        kAt++;
        while (kAt < (int)obj.length() &&
               (obj[kAt] == ' ' || obj[kAt] == '"' || obj[kAt] == '\t')) kAt++;
        int v = atoi(obj.c_str() + kAt);
        return (v >= lo && v <= hi) ? v : 0;
    };
    out.repeatMonthday = parseIntField("monthday", 1, 31);
    out.repeatMonth = parseIntField("month", 1, 12);
    auto parseStringArrayJoined = [&](const char *key, char *dest, size_t destN,
                                      char sep) {
        dest[0] = 0;
        char pat[24];
        snprintf(pat, sizeof(pat), "\"%s\":[", key);
        int kAt = obj.indexOf(pat);
        if (kAt < 0) return;
        kAt += (int)strlen(pat);
        size_t o = 0;
        while (kAt < (int)obj.length() && o + 1 < destN) {
            char c = obj[kAt++];
            if (c == ']') break;
            if (c != '"') continue;
            if (o > 0 && o + 1 < destN) dest[o++] = sep;
            while (kAt < (int)obj.length() && o + 1 < destN) {
                char d = obj[kAt++];
                if (d == '"') break;
                dest[o++] = d;
            }
        }
        dest[o] = 0;
    };
    // monthdays: [1, 15] → "1,15" (integers; whitespace-tolerant)
    auto parseIntArrayJoined = [&](const char *key, char *dest, size_t destN) {
        dest[0] = 0;
        char pat[24];
        snprintf(pat, sizeof(pat), "\"%s\"", key);
        int kAt = obj.indexOf(pat);
        if (kAt < 0) return;
        kAt = obj.indexOf('[', kAt);
        if (kAt < 0) return;
        kAt++;
        size_t o = 0;
        while (kAt < (int)obj.length() && o + 1 < destN) {
            char c = obj[kAt];
            if (c == ']') break;
            if (c >= '0' && c <= '9') {
                if (o > 0 && o + 1 < destN) dest[o++] = ',';
                while (kAt < (int)obj.length() && obj[kAt] >= '0' && obj[kAt] <= '9' &&
                       o + 1 < destN)
                    dest[o++] = obj[kAt++];
                continue;
            }
            kAt++;
        }
        dest[o] = 0;
    };
    parseStringArrayJoined("times", out.repeatTimes, sizeof(out.repeatTimes), '\n');
    parseStringArrayJoined("byDay", out.repeatByDay, sizeof(out.repeatByDay), ',');
    parseIntArrayJoined("monthdays", out.repeatMonthdays, sizeof(out.repeatMonthdays));
    parseStringArrayJoined("dates", out.repeatDates, sizeof(out.repeatDates), ',');
    // Legacy single monthday → seed monthdays when array absent.
    if (!out.repeatMonthdays[0] && out.repeatMonthday >= 1 && out.repeatMonthday <= 31) {
        snprintf(out.repeatMonthdays, sizeof(out.repeatMonthdays), "%d", out.repeatMonthday);
    }
    // Legacy month+monthday → seed dates when array absent.
    if (!out.repeatDates[0] && out.repeatMonth >= 1 && out.repeatMonth <= 12 &&
        out.repeatMonthday >= 1 && out.repeatMonthday <= 31) {
        snprintf(out.repeatDates, sizeof(out.repeatDates), "%02d-%02d", out.repeatMonth,
                 out.repeatMonthday);
    }
    if (!out.repeatFrom[0] || !out.repeatUntil[0]) return;
    if (!strcmp(out.repeatFreq, "daily") && out.repeatTimes[0]) {
        out.hasRepeat = true;
    } else if (!strcmp(out.repeatFreq, "weekly") && out.repeatTimes[0] &&
               byDayMaskFromCodes(out.repeatByDay) != 0) {
        out.hasRepeat = true;
    } else if (!strcmp(out.repeatFreq, "monthly")) {
        int mdays[8];
        if (collectMonthdays(out, mdays) > 0) out.hasRepeat = true;
    } else if (!strcmp(out.repeatFreq, "yearly")) {
        YearDate ydates[6];
        if (collectYearDates(out, ydates) > 0) out.hasRepeat = true;
    }
}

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
    needle += "\"";
    int from = 0;
    int at = -1;
    while (from < (int)body.length()) {
        int hit = body.indexOf(needle, from);
        if (hit < 0) return false;
        int p = hit + needle.length();
        while (p < (int)body.length() &&
               (body[p] == ' ' || body[p] == '\n' || body[p] == '\r' || body[p] == '\t'))
            p++;
        if (p >= (int)body.length() || body[p] != ':') {
            from = hit + 1;
            continue;
        }
        p++;
        while (p < (int)body.length() &&
               (body[p] == ' ' || body[p] == '\n' || body[p] == '\r' || body[p] == '\t'))
            p++;
        if (p >= (int)body.length() || body[p] != '"') {
            from = hit + 1;
            continue;
        }
        at = p + 1;
        break;
    }
    if (at < 0) return false;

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

// Schema stores topics and facts as string arrays. Older cards stored one string.
// Both land in the same joined buffer the screens already split.
static bool fieldList(const String &body, const char *key, char *out, size_t n, char sep) {
    out[0] = 0;
    String needle = "\"";
    needle += key;
    needle += "\"";
    int at = body.indexOf(needle);
    if (at < 0) return false;
    at += needle.length();
    while (at < (int)body.length() &&
           (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t'))
        at++;
    if (at >= (int)body.length() || body[at] != ':') return false;
    at++;
    while (at < (int)body.length() &&
           (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t'))
        at++;
    if (at < (int)body.length() && body[at] == '"') return fieldStr(body, key, out, n);
    if (at >= (int)body.length() || body[at] != '[') return false;
    int end = body.indexOf(']', at);
    if (end < 0) return false;
    size_t o = 0;
    int i = at + 1;
    while (i < end) {
        while (i < end && body[i] != '"') i++;
        if (i >= end) break;
        i++;
        char item[96];
        size_t k = 0;
        while (i < end && body[i] != '"') {
            char c = body[i++];
            if (c == '\\' && i < end) {
                char e = body[i++];
                if (e == 'n') c = '\n';
                else if (e == 't') c = ' ';
                else if (e == 'r') continue;
                else c = e;
            }
            if (k + 1 < sizeof(item)) item[k++] = c;
        }
        if (i < end && body[i] == '"') i++;
        item[k] = 0;
        if (!k) continue;
        size_t need = k + (o ? 1 : 0);
        if (o + need + 1 > n) break;
        if (o) out[o++] = sep;
        memcpy(out + o, item, k);
        o += k;
    }
    out[o] = 0;
    return o > 0;
}

struct OccSlot {
    char due[20];
    char act[72];
};

static void occInsert(OccSlot *best, int &n, int cap, const char *due, const char *act) {
    if (!act || !act[0] || !best || cap <= 0) return;
    OccSlot item{};
    copyUtf8(item.due, sizeof(item.due), due ? due : "");
    copyUtf8(item.act, sizeof(item.act), act);
    int pos = n;
    for (int i = 0; i < n; i++) {
        bool itemEmpty = !item.due[0];
        bool otherEmpty = !best[i].due[0];
        if (itemEmpty && !otherEmpty) continue;
        if ((!itemEmpty && otherEmpty) ||
            (!itemEmpty && !otherEmpty && strcmp(item.due, best[i].due) < 0)) {
            pos = i;
            break;
        }
    }
    if (pos >= cap) return;
    if (n < cap) n++;
    for (int i = n - 1; i > pos; i--) best[i] = best[i - 1];
    best[pos] = item;
}

static void joinOccs(const OccSlot *best, int n, char *due, size_t dueN, char *dues, size_t duesN,
                     char *actions, size_t actionsN) {
    if (due && dueN) due[0] = 0;
    if (dues && duesN) dues[0] = 0;
    if (actions && actionsN) actions[0] = 0;
    size_t duo = 0, ao = 0;
    for (int i = 0; i < n; i++) {
        if (due && dueN && !due[0] && best[i].due[0]) copyUtf8(due, dueN, best[i].due);
        if (i > 0) {
            if (actions && ao + 1 < actionsN) actions[ao++] = '\n';
            if (dues && duo + 1 < duesN) dues[duo++] = '\n';
        }
        if (actions) {
            for (int k = 0; best[i].act[k] && ao + 1 < actionsN; k++) actions[ao++] = best[i].act[k];
        }
        if (dues) {
            for (int k = 0; best[i].due[k] && duo + 1 < duesN; k++) dues[duo++] = best[i].due[k];
        }
    }
    if (actions && ao < actionsN) actions[ao] = 0;
    if (dues && duo < duesN) dues[duo] = 0;
}

static void normalizeDt(const char *dt, char *out, size_t n) {
    if (!out || n == 0) return;
    out[0] = 0;
    if (!dt || strlen(dt) < 10 || n < 11) return;
    if (strlen(dt) >= 16 && dt[10] == 'T' && n >= 17) {
        memcpy(out, dt, 10);
        out[10] = 'T';
        memcpy(out + 11, dt + 11, 5);
        out[16] = 0;
        return;
    }
    memcpy(out, dt, 10);
    out[10] = 0;
}

static bool clockOfDt(const char *dt, char hhmm[6]) {
    hhmm[0] = 0;
    if (!dt || strlen(dt) < 16 || dt[10] != 'T') return false;
    memcpy(hhmm, dt + 11, 5);
    hhmm[5] = 0;
    return hhmm[2] == ':';
}

static void appendNlField(char *dest, size_t n, size_t &o, const char *src) {
    if (!dest || n == 0) return;
    if (o && o + 1 < n) dest[o++] = '\n';
    if (!src) src = "";
    for (int k = 0; src[k] && o + 1 < n; k++) dest[o++] = src[k];
    if (o < n) dest[o] = 0;
}

struct TaskWalk {
    bool found;
    int nRules;
    RepeatRule rules[8];
    RruleIndex indexRules[kRulesPerNote];
    int nIndexRules;
    char shotDues[kDuesLen];
    char shotActs[kActionsLen];
    char due[20];
    char dues[kDuesLen];
    char actions[kActionsLen];
};

static int collectRruleSet(const String &one, char rules[][160], int maxN) {
    int n = 0;
    int at = one.indexOf("\"rrule_set\"");
    if (at < 0) return 0;
    at = one.indexOf('[', at);
    if (at < 0) return 0;
    at++;
    while (at < (int)one.length() && n < maxN) {
        while (at < (int)one.length() && one[at] != '"' && one[at] != ']') at++;
        if (at >= (int)one.length() || one[at] == ']') break;
        at++;
        size_t o = 0;
        while (at < (int)one.length() && o + 1 < 160) {
            char c = one[at++];
            if (c == '"') break;
            if (c == '\\' && at < (int)one.length()) c = one[at++];
            rules[n][o++] = c;
        }
        rules[n][o] = 0;
        if (o > 0) n++;
    }
    return n;
}

// until inside the RRULE wins. Otherwise a sibling until (older cards), then
// COUNT, then about ten years when the user never named an end date.
static void boundUntil(const RruleParsed &rp, const char *from, const char *siblingUntil,
                       char *out, size_t n) {
    if (!out || n < 11) return;
    out[0] = 0;
    if (rp.until[0]) {
        memcpy(out, rp.until, 10);
        out[10] = 0;
        return;
    }
    if (siblingUntil && strlen(siblingUntil) >= 10) {
        memcpy(out, siblingUntil, 10);
        out[10] = 0;
        return;
    }
    if (!from || strlen(from) < 10) return;
    int days = 3650;
    if (rp.count > 0) {
        int span = rp.count - 1;
        if (span < 0) span = 0;
        if (!strcmp(rp.freq, "weekly"))
            days = span * 7;
        else if (!strcmp(rp.freq, "monthly"))
            days = span * 31;
        else if (!strcmp(rp.freq, "yearly"))
            days = span * 366;
        else
            days = span;
    }
    shiftIsoDate(from, days, out, n);
}

static bool expandOneRrule(const char *rrule, const char *dueOne, const char *siblingUntil,
                           const char *title, TaskWalk &w, OccSlot *best, int &nBest) {
    if (!rrule || !rrule[0] || !dueOne || strlen(dueOne) < 10) return false;
    RruleParsed rp;
    if (!rruleParseOne(rrule, &rp) || !rp.ok) return false;
    // The 16-row window only expands the simple subset. Interval, ordinals,
    // month-end and BYSETPOS are answered from the RAM rule instead.
    if (rp.interval > 1 || rp.bysetpos != 0) return false;
    if (rp.byDay[0] && strpbrk(rp.byDay, "0123456789")) return false;
    if (rp.monthdays[0] && strchr(rp.monthdays, '-')) return false;
    char until[16] = "";
    boundUntil(rp, dueOne, siblingUntil, until, sizeof(until));
    if (strlen(until) < 10) return false;

    static Meta rule;
    clearMeta(rule);
    copyUtf8(rule.repeatFreq, sizeof(rule.repeatFreq), rp.freq);
    memcpy(rule.repeatFrom, dueOne, 10);
    rule.repeatFrom[10] = 0;
    memcpy(rule.repeatUntil, until, 10);
    rule.repeatUntil[10] = 0;
    copyUtf8(rule.repeatAction, sizeof(rule.repeatAction), title);
    copyUtf8(rule.repeatByDay, sizeof(rule.repeatByDay), rp.byDay);
    copyUtf8(rule.repeatMonthdays, sizeof(rule.repeatMonthdays), rp.monthdays);
    char hhmm[6] = "";
    if (rp.hour >= 0)
        snprintf(hhmm, sizeof(hhmm), "%02d:%02d", rp.hour, rp.minute >= 0 ? rp.minute : 0);
    else
        clockOfDt(dueOne, hhmm);
    if (hhmm[0]) copyUtf8(rule.repeatTimes, sizeof(rule.repeatTimes), hhmm);
    if (!strcmp(rp.freq, "yearly") && rp.month >= 1 && rp.monthday >= 1) {
        snprintf(rule.repeatDates, sizeof(rule.repeatDates), "%02d-%02d", rp.month, rp.monthday);
        rule.repeatMonth = rp.month;
        rule.repeatMonthday = rp.monthday;
    }
    bool ok = rule.repeatFrom[0] && rule.repeatUntil[0];
    if (!strcmp(rp.freq, "weekly"))
        ok = ok && byDayMaskFromCodes(rule.repeatByDay) != 0;
    else if (!strcmp(rp.freq, "monthly")) {
        int mdays[8];
        ok = ok && collectMonthdays(rule, mdays) > 0;
    } else if (!strcmp(rp.freq, "yearly"))
        ok = ok && rule.repeatDates[0];
    else if (strcmp(rp.freq, "daily") != 0)
        ok = false;
    if (!ok) return false;
    rule.hasRepeat = true;
    // Do not expandRepeatWindow here. The 16-row dues walk + Serial spam was
    // blowing loopTask when / rebuilt ~93 metas. Catalog rrules answer "when";
    // walkTasks inserts one title row per task for labels.
    (void)best;
    (void)nBest;
    if (w.nRules < 8) {
        RepeatRule &dst = w.rules[w.nRules++];
        memset(&dst, 0, sizeof(dst));
        dst.valid = true;
        copyUtf8(dst.freq, sizeof(dst.freq), rule.repeatFreq);
        copyUtf8(dst.from, sizeof(dst.from), rule.repeatFrom);
        copyUtf8(dst.until, sizeof(dst.until), rule.repeatUntil);
        copyUtf8(dst.times, sizeof(dst.times), rule.repeatTimes);
        copyUtf8(dst.action, sizeof(dst.action), title);
        copyUtf8(dst.byDay, sizeof(dst.byDay), rule.repeatByDay);
        copyUtf8(dst.monthdays, sizeof(dst.monthdays), rule.repeatMonthdays);
        copyUtf8(dst.dates, sizeof(dst.dates), rule.repeatDates);
        dst.month = rule.repeatMonth;
        dst.monthday = rule.repeatMonthday;
    }
    return true;
}

static uint8_t wdayBit(const char *code) {
    static const char *kDays[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
    if (!code) return 0;
    for (int i = 0; i < 7; i++) {
        const char *p = code;
        while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) p++;
        if ((p[0] == kDays[i][0] || p[0] == kDays[i][0] + 32) &&
            (p[1] == kDays[i][1] || p[1] == kDays[i][1] + 32))
            return (uint8_t)(1u << i);
    }
    return 0;
}

static bool byDayHasOrdinal(const char *codes) {
    if (!codes) return false;
    for (const char *p = codes; *p; p++) {
        if (*p == '-' || (*p >= '0' && *p <= '9')) return true;
    }
    return false;
}

static int countCsv(const char *s) {
    if (!s || !s[0]) return 0;
    int n = 1;
    for (const char *p = s; *p; p++)
        if (*p == ',') n++;
    return n;
}

static void pushIndexRule(TaskWalk &w, RruleIndex r) {
    // Undated todo placeholders use dtstart_ts=0 on purpose (Home TODOS count).
    if (!r.dtstart_ts && !(r.freq == 0 && r.until_ts == 0 && r.count == 1)) return;
    if (!r.interval) r.interval = 1;
    for (int i = 0; i < w.nIndexRules; i++) {
        if (!memcmp(&w.indexRules[i], &r, sizeof(r))) return;
    }
    if (w.nIndexRules >= kRulesPerNote) {
        if (r.freq == 0) return;
        int slot = -1;
        for (int i = 0; i < w.nIndexRules; i++) {
            if (w.indexRules[i].freq != 0) continue;
            if (slot < 0 || w.indexRules[i].dtstart_ts < w.indexRules[slot].dtstart_ts) slot = i;
        }
        if (slot >= 0) w.indexRules[slot] = r;
        return;
    }
    w.indexRules[w.nIndexRules++] = r;
}

static void fillClock(RruleIndex &r, const RruleParsed &rp, const char *dueOne) {
    r.hour = -1;
    r.minute = -1;
    if (rp.hour >= 0 && rp.hour <= 23) {
        r.hour = (int8_t)rp.hour;
        r.minute = (int8_t)((rp.minute >= 0 && rp.minute <= 59) ? rp.minute : 0);
        return;
    }
    if (dueOne && strlen(dueOne) >= 16 && dueOne[10] == 'T' && dueOne[13] == ':') {
        int hh = (dueOne[11] - '0') * 10 + (dueOne[12] - '0');
        int mm = (dueOne[14] - '0') * 10 + (dueOne[15] - '0');
        if (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
            r.hour = (int8_t)hh;
            r.minute = (int8_t)mm;
        }
    }
}

static uint8_t fuzzyOf(const String &one) {
    int at = one.indexOf("\"fuzzy_period\"");
    if (at < 0) return 0;
    int i = one.indexOf(':', at);
    if (i < 0) return 0;
    i++;
    while (i < (int)one.length() && (one[i] == ' ' || one[i] == '\n' || one[i] == '\r' || one[i] == '\t'))
        i++;
    if (i >= (int)one.length() || one[i] != '"') return 0;
    i++;
    if (one.startsWith("MORNING", (unsigned)i)) return 1;
    if (one.startsWith("NOON", (unsigned)i)) return 2;
    if (one.startsWith("AFTERNOON", (unsigned)i)) return 3;
    if (one.startsWith("EVENING", (unsigned)i)) return 4;
    if (one.startsWith("NIGHT", (unsigned)i)) return 5;
    return 0;
}

static void pushOneShot(TaskWalk &w, const char *dueOne, uint8_t taskIdx, uint8_t fuzzy) {
    RruleIndex r = {};
    r.freq = 0;
    r.interval = 1;
    r.count = 1;
    r.dtstart_ts = (uint32_t)dayStartTs(dueOne);
    r.until_ts = r.dtstart_ts;
    r.task_idx = taskIdx;
    r.fuzzy_period = fuzzy;
    r.hour = -1;
    r.minute = -1;
    if (dueOne && strlen(dueOne) >= 16 && dueOne[10] == 'T' && dueOne[13] == ':') {
        int hh = (dueOne[11] - '0') * 10 + (dueOne[12] - '0');
        int mm = (dueOne[14] - '0') * 10 + (dueOne[15] - '0');
        if (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
            r.hour = (int8_t)hh;
            r.minute = (int8_t)mm;
        }
    }
    pushIndexRule(w, r);
}

// Undated todo task (dtstart null, no rrule). dtstart_ts=0 is the marker so
// Home TODOS can count task rows without re-reading meta.json.
static void pushUndatedTask(TaskWalk &w, uint8_t taskIdx, uint8_t fuzzy) {
    RruleIndex r = {};
    r.freq = 0;
    r.interval = 1;
    r.count = 1;
    r.dtstart_ts = 0;
    r.until_ts = 0;
    r.task_idx = taskIdx;
    r.fuzzy_period = fuzzy;
    r.hour = -1;
    r.minute = -1;
    pushIndexRule(w, r);
}

static bool ruleIsUndatedTodo(const RruleIndex *r) {
    return r && r->freq == 0 && r->dtstart_ts == 0;
}

static uint8_t freqOf(const char *freq) {
    if (!strcmp(freq, "daily")) return 1;
    if (!strcmp(freq, "weekly")) return 2;
    if (!strcmp(freq, "monthly")) return 3;
    if (!strcmp(freq, "yearly")) return 4;
    return 0;
}

static void pushParsedRule(TaskWalk &w, const RruleParsed &rp, const char *dueOne,
                           const char *siblingUntil, uint8_t taskIdx, uint8_t fuzzy) {
    RruleIndex r = {};
    r.freq = freqOf(rp.freq);
    if (!r.freq) return;
    r.interval = (uint16_t)(rp.interval > 0 ? rp.interval : 1);
    r.count = (rp.count > 0 && rp.count <= 65535) ? (uint16_t)rp.count : 0;
    r.dtstart_ts = (uint32_t)dayStartTs(dueOne);
    r.bysetpos = (int8_t)rp.bysetpos;
    r.bymonth = (rp.month >= 1 && rp.month <= 12) ? (uint8_t)rp.month : 0;
    r.task_idx = taskIdx;
    r.fuzzy_period = fuzzy;
    fillClock(r, rp, dueOne);
    const char *untilSrc = rp.until[0] ? rp.until : siblingUntil;
    if (untilSrc && strlen(untilSrc) >= 10) r.until_ts = (uint32_t)dayStartTs(untilSrc);

    int nDays = countCsv(rp.monthdays);
    int nOrd = byDayHasOrdinal(rp.byDay) ? countCsv(rp.byDay) : 0;
    bool multi = nDays > 1 || nOrd > 1;
    if (multi && r.count) {
        r.count = 0;
        if (!r.until_ts) {
            char until[16] = "";
            boundUntil(rp, dueOne, siblingUntil, until, sizeof(until));
            if (until[0]) r.until_ts = (uint32_t)dayStartTs(until);
        }
    }

    if (rp.monthdays[0]) {
        const char *p = rp.monthdays;
        while (*p) {
            while (*p == ',' || *p == ' ') p++;
            if (!*p) break;
            int d = atoi(p);
            if (d >= -31 && d <= 31 && d != 0) {
                RruleIndex one = r;
                one.bymonthday = (int8_t)d;
                pushIndexRule(w, one);
            }
            while (*p && *p != ',') p++;
        }
        return;
    }
    if (rp.byDay[0]) {
        if (!byDayHasOrdinal(rp.byDay)) {
            r.byday_mask = byDayMaskFromCodes(rp.byDay);
            if (r.byday_mask) pushIndexRule(w, r);
            return;
        }
        const char *p = rp.byDay;
        while (*p) {
            while (*p == ',' || *p == ' ') p++;
            if (!*p) break;
            const char *start = p;
            while (*p && *p != ',') p++;
            char tok[8];
            size_t n = (size_t)(p - start);
            if (n >= sizeof(tok)) n = sizeof(tok) - 1;
            memcpy(tok, start, n);
            tok[n] = 0;
            RruleIndex one = r;
            one.byday_mask = wdayBit(tok);
            one.byday_nth = (int8_t)atoi(tok);
            if (one.byday_mask && one.byday_nth) pushIndexRule(w, one);
        }
        return;
    }
    pushIndexRule(w, r);
}

static void rememberIndexRules(TaskWalk &w, const char *dueOne, char ruleSet[][160], int nSet,
                               const char *siblingUntil, uint8_t taskIdx, uint8_t fuzzy) {
    int before = w.nIndexRules;
    for (int i = 0; i < nSet; i++) {
        RruleParsed rp;
        if (!rruleParseOne(ruleSet[i], &rp) || !rp.ok) continue;
        pushParsedRule(w, rp, dueOne, siblingUntil, taskIdx, fuzzy);
    }
    if (w.nIndexRules != before) return;
    if (dueOne && dueOne[0])
        pushOneShot(w, dueOne, taskIdx, fuzzy);
    else
        pushUndatedTask(w, taskIdx, fuzzy);
}

static void walkTasks(const String &body, TaskWalk &w) {
    memset(&w, 0, sizeof(w));
    int at = body.indexOf("\"tasks\"");
    if (at < 0) return;
    at = body.indexOf(':', at);
    if (at < 0) return;
    at++;
    while (at < (int)body.length() &&
           (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t'))
        at++;
    if (at >= (int)body.length() || body[at] != '[') return;
    w.found = true;

    static OccSlot best[16];
    int nBest = 0;
    size_t shotD = 0, shotA = 0;
    int seen = 0;
    int depth = 0;
    int objStart = -1;
    bool inStr = false;
    for (int i = at; i < (int)body.length() && seen < 8; i++) {
        char c = body[i];
        if (inStr) {
            if (c == '\\' && i + 1 < (int)body.length()) {
                i++;
                continue;
            }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            inStr = true;
            continue;
        }
        if (c == '{') {
            if (depth == 0) objStart = i;
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0 && objStart >= 0) {
                seen++;
                String one = body.substring(objStart, i + 1);
                char title[kTitleLen] = "";
                char dtstart[32] = "";
                char rrule[192] = "";
                char until[16] = "";
                char repeatFrom[24] = "";
                fieldStr(one, "title", title, sizeof(title));
                fieldStr(one, "dtstart", dtstart, sizeof(dtstart));
                fieldStr(one, "rrule", rrule, sizeof(rrule));
                fieldStr(one, "until", until, sizeof(until));
                fieldStr(one, "repeat_from", repeatFrom, sizeof(repeatFrom));
                char dueOne[20] = "";
                normalizeDt(dtstart, dueOne, sizeof(dueOne));
                if (!title[0]) copyUtf8(title, sizeof(title), "提醒");

                static char ruleSet[4][160];
                int nSet = collectRruleSet(one, ruleSet, 4);
                bool legacy = false;
                if (nSet == 0 && rrule[0]) {
                    copyUtf8(ruleSet[0], sizeof(ruleSet[0]), rrule);
                    nSet = 1;
                    legacy = true;
                }
                // Completion-relative gaps depend on the tick, which this pass
                // does not know. Keep the first dtstart only.
                if (!strcmp(repeatFrom, "COMPLETION_DATE")) nSet = 0;
                rememberIndexRules(w, dueOne, ruleSet, nSet, legacy ? until : "",
                                   (uint8_t)(seen - 1), fuzzyOf(one));
                bool recur = false;
                int before = nBest;
                for (int ri = 0; ri < nSet; ri++) {
                    if (expandOneRrule(ruleSet[ri], dueOne, legacy ? until : "", title, w, best,
                                       nBest))
                        recur = true;
                }
                // A finished COUNT/UNTIL leaves the forward window empty. Keep the
                // first dtstart so the card still shows when that series happened.
                if (recur && nBest == before && dueOne[0])
                    occInsert(best, nBest, 16, dueOne, title);
                if (!recur) {
                    occInsert(best, nBest, 16, dueOne, title);
                    if (dueOne[0]) {
                        appendNlField(w.shotDues, sizeof(w.shotDues), shotD, dueOne);
                        appendNlField(w.shotActs, sizeof(w.shotActs), shotA, title);
                    }
                }
                objStart = -1;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    joinOccs(best, nBest, w.due, sizeof(w.due), w.dues, sizeof(w.dues), w.actions,
             sizeof(w.actions));
}

static TaskWalk gTaskWalk;

bool projectTasksBody(const String &body, char *due, size_t dueN, char *dues, size_t duesN,
                      char *actions, size_t actionsN) {
    walkTasks(body, gTaskWalk);
    if (!gTaskWalk.found) return false;
    if (due && dueN) copyUtf8(due, dueN, gTaskWalk.due);
    if (dues && duesN) copyUtf8(dues, duesN, gTaskWalk.dues);
    if (actions && actionsN) copyUtf8(actions, actionsN, gTaskWalk.actions);
    return true;
}

static bool parseMetaBody(const String &body, Meta &out) {
    char k[16];
    if (fieldStr(body, "kind", k, sizeof(k))) out.kind = kindFromKey(k);
    fieldStr(body, "title", out.title, sizeof(out.title));
    fieldStr(body, "summary", out.summary, sizeof(out.summary));
    if (!fieldList(body, "topics", out.topics, sizeof(out.topics), ','))
        out.topics[0] = 0;
    if (!fieldList(body, "facts", out.facts, sizeof(out.facts), '\n'))
        out.facts[0] = 0;
    fieldStr(body, "created", out.created, sizeof(out.created));
    out.someday = body.indexOf("\"someday\":true") >= 0;
    out.due[0] = out.dues[0] = out.actions[0] = 0;
    out.hasRepeat = false;
    // Occurrences shown on Today / Tasks / calendar come only from tasks[].
    // Index rules stay on gTaskWalk: copying them onto Meta put another
    // ~100 bytes into the Meta{} temporary and tripped the loopTask canary.
    projectTasksBody(body, out.due, sizeof(out.due), out.dues, sizeof(out.dues),
                     out.actions, sizeof(out.actions));
    return true;
}

static bool readMetaPath(const char *path, Meta &out) {
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return false;
    String body;
    body.reserve((size_t)f.size() + 1);
    while (f.available()) body += (char)f.read();
    f.close();
    return parseMetaBody(body, out);
}

static bool readMeta(Kind kind, const char *base, Meta &out) {
    char path[64];
    notePath(path, sizeof(path), kind, base, ".meta.json");
    return readMetaPath(path, out);
}

static void fillMemoFromMeta(MemoItem *out, const char *stem, Kind fallbackKind,
                             const Meta &m) {
    strncpy(out->file, stem, sizeof(out->file) - 1);
    out->kind = (m.kind == Kind::Calendar || m.kind == Kind::Todo || m.kind == Kind::Note)
                    ? m.kind
                    : fallbackKind;
    copyTitle(out->title, m.title[0] ? m.title : stem);
    copyUtf8(out->due, sizeof(out->due), m.due);
    copyUtf8(out->dues, sizeof(out->dues), m.dues);
    out->someday = m.someday;
    copyUtf8(out->summary, sizeof(out->summary), m.summary);
    copyUtf8(out->topics, sizeof(out->topics), m.topics);
    copyUtf8(out->actions, sizeof(out->actions), m.actions);
    copyUtf8(out->facts, sizeof(out->facts), m.facts);
    copyUtf8(out->created, sizeof(out->created), m.created);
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

static bool rulePoolWarned = false;

static void releaseRules(uint16_t at, uint8_t n) {
    if (!gRulePool || !items || !n || (int)at + n > gRuleCount) return;
    int tail = gRuleCount - ((int)at + n);
    if (tail > 0)
        memmove(&gRulePool[at], &gRulePool[at + n], (size_t)tail * sizeof(RruleIndex));
    gRuleCount -= n;
    for (int i = 0; i < nItems; i++) {
        if (items[i].nRules && items[i].ruleAt > at)
            items[i].ruleAt = (uint16_t)(items[i].ruleAt - n);
    }
}

static void commitRules(IndexNote &it, const RruleIndex *rules, int n) {
    if (n < 0) n = 0;
    if (n > kRulesPerNote) n = kRulesPerNote;
    if (n == 0 || !rules) {
        it.ruleAt = 0;
        it.nRules = 0;
        return;
    }
    if (!ensureRulesCap(gRuleCount + n)) {
        if (!rulePoolWarned) {
            rulePoolWarned = true;
            Serial.printf("[store] rule pool full (%d)\n", kMaxRules);
        }
        it.ruleAt = 0;
        it.nRules = 0;
        return;
    }
    it.ruleAt = (uint16_t)gRuleCount;
    memcpy(&gRulePool[gRuleCount], rules, (size_t)n * sizeof(RruleIndex));
    gRuleCount += n;
    it.nRules = (uint8_t)n;
}

static const RruleIndex *noteRule(const IndexNote &it, int i) {
    if (!gRulePool || i < 0 || i >= it.nRules) return nullptr;
    int at = (int)it.ruleAt + i;
    if (at < 0 || at >= gRuleCount) return nullptr;
    return &gRulePool[at];
}

static int bitsIn(uint8_t mask, int lo, int hi) {
    int n = 0;
    for (int d = lo; d < hi && d < 7; d++)
        if (d >= 0 && (mask & (1u << d))) n++;
    return n;
}

static bool matchBysetpos(const struct tm &tm, uint8_t mask, int bysetpos) {
    int maxD = daysInMonth(tm.tm_year + 1900, tm.tm_mon + 1);
    int first = (tm.tm_wday - (tm.tm_mday - 1) % 7 + 7) % 7;
    int matched[31];
    int n = 0;
    for (int d = 1; d <= maxD && n < 31; d++) {
        int wday = (first + d - 1) % 7;
        if (mask & (1u << wday)) matched[n++] = d;
    }
    if (!n) return false;
    int idx = bysetpos > 0 ? bysetpos - 1 : n + bysetpos;
    if (idx < 0 || idx >= n) return false;
    return matched[idx] == tm.tm_mday;
}

static bool ruleMatches(const RruleIndex &r, time_t target, const struct tm &tm) {
    if (!r.dtstart_ts || target < (time_t)r.dtstart_ts) return false;
    if (r.until_ts && target > (time_t)r.until_ts) return false;
    if (r.freq == 0) return target == (time_t)r.dtstart_ts;
    struct tm startTm;
    time_t start = (time_t)r.dtstart_ts;
    localtime_r(&start, &startTm);
    int interval = r.interval ? r.interval : 1;
    switch (r.freq) {
        case 1: {
            int diff = (int)((target - start + 3600) / 86400);
            if (diff < 0 || diff % interval != 0) return false;
            if (r.count && (diff / interval) >= r.count) return false;
            return true;
        }
        case 2: {
            uint8_t mask = r.byday_mask;
            if (!mask) mask = (uint8_t)(1u << startTm.tm_wday);
            if (!(mask & (1u << tm.tm_wday))) return false;
            int tMon = tm.tm_wday == 0 ? 6 : tm.tm_wday - 1;
            int sMon = startTm.tm_wday == 0 ? 6 : startTm.tm_wday - 1;
            int weeks = (int)(((target - (time_t)tMon * 86400) - (start - (time_t)sMon * 86400) + 3600) /
                              (7 * 86400));
            if (weeks < 0 || weeks % interval != 0) return false;
            if (r.count) {
                int pop = bitsIn(mask, 0, 7);
                int index = weeks == 0 ? bitsIn(mask, startTm.tm_wday, tm.tm_wday)
                                       : bitsIn(mask, startTm.tm_wday, 7) +
                                             ((weeks / interval) - 1) * pop +
                                             bitsIn(mask, 0, tm.tm_wday);
                if (index >= r.count) return false;
            }
            return true;
        }
        case 3: {
            int months = (tm.tm_year - startTm.tm_year) * 12 + (tm.tm_mon - startTm.tm_mon);
            if (months < 0 || months % interval != 0) return false;
            bool onePer = true;
            if (r.byday_mask && r.bysetpos) {
                if (!matchBysetpos(tm, r.byday_mask, r.bysetpos)) return false;
            } else if (r.byday_mask && r.byday_nth) {
                if (!(r.byday_mask & (1u << tm.tm_wday))) return false;
                int maxD = daysInMonth(tm.tm_year + 1900, tm.tm_mon + 1);
                bool nth = r.byday_nth > 0 ? ((tm.tm_mday - 1) / 7 + 1) == r.byday_nth
                                           : ((maxD - tm.tm_mday) / 7 + 1) == -r.byday_nth;
                if (!nth) return false;
            } else if (r.byday_mask) {
                onePer = false;
                if (!(r.byday_mask & (1u << tm.tm_wday))) return false;
            } else {
                int want = r.bymonthday ? r.bymonthday : startTm.tm_mday;
                if (want < 0) want = daysInMonth(tm.tm_year + 1900, tm.tm_mon + 1) + 1 + want;
                if (tm.tm_mday != want) return false;
            }
            if (onePer && r.count && (months / interval) >= r.count) return false;
            return true;
        }
        case 4: {
            int years = tm.tm_year - startTm.tm_year;
            if (years < 0 || years % interval != 0) return false;
            int wantM = r.bymonth ? (int)r.bymonth - 1 : startTm.tm_mon;
            if (tm.tm_mon != wantM) return false;
            if (r.byday_mask && r.byday_nth) {
                if (!(r.byday_mask & (1u << tm.tm_wday))) return false;
                int maxD = daysInMonth(tm.tm_year + 1900, tm.tm_mon + 1);
                bool nth = r.byday_nth > 0 ? ((tm.tm_mday - 1) / 7 + 1) == r.byday_nth
                                           : ((maxD - tm.tm_mday) / 7 + 1) == -r.byday_nth;
                if (!nth) return false;
            } else {
                int want = r.bymonthday ? r.bymonthday : startTm.tm_mday;
                if (want < 0) want = daysInMonth(tm.tm_year + 1900, tm.tm_mon + 1) + 1 + want;
                if (tm.tm_mday != want) return false;
            }
            if (r.count && (years / interval) >= r.count) return false;
            return true;
        }
        default:
            return false;
    }
}

static bool ruleHits(const RruleIndex &r, const char *iso) {
    time_t target = dayStartTs(iso);
    if (!target) return false;
    struct tm tm;
    localtime_r(&target, &tm);
    return ruleMatches(r, target, tm);
}

static int minuteOfRule(const RruleIndex &r) {
    if (r.hour < 0 || r.minute < 0) return 0xFFFF;
    return r.hour * 60 + r.minute;
}

static void formatDue(char *out, size_t n, const char *day, uint16_t minute) {
    if (!out || n < 11) return;
    if (minute == 0xFFFF) snprintf(out, n, "%.10s", day);
    else snprintf(out, n, "%.10sT%02u:%02u", day, (unsigned)(minute / 60), (unsigned)(minute % 60));
}

static void formatTsDay(time_t ts, char *out) {
    struct tm t;
    localtime_r(&ts, &t);
    snprintf(out, 11, "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
}

static void refreshOneDue(IndexNote &it, const char *today) {
    if (!it.nRules || !today || strlen(today) < 10) return;
    time_t todayTs = dayStartTs(today);
    if (!todayTs) return;
    bool open = false;
    for (int i = 0; i < it.nRules; i++) {
        const RruleIndex *r = noteRule(it, i);
        if (!r || ruleIsUndatedTodo(r)) continue;
        if (!r->until_ts || (time_t)r->until_ts >= todayTs) {
            open = true;
            break;
        }
    }
    auto paintLast = [&]() {
        time_t last = 0;
        int minute = 0xFFFF;
        for (int i = 0; i < it.nRules; i++) {
            const RruleIndex *r = noteRule(it, i);
            if (!r || !r->until_ts) continue;
            if ((time_t)r->until_ts >= last) {
                last = (time_t)r->until_ts;
                minute = minuteOfRule(*r);
            }
        }
        if (!last) return;
        char past[11];
        formatTsDay(last, past);
        formatDue(it.due, sizeof(it.due), past, (uint16_t)minute);
    };
    if (!open) {
        paintLast();
        return;
    }
    char day[11];
    memcpy(day, today, 10);
    day[10] = 0;
    for (int step = 0; step < 400; step++) {
        int best = 0xFFFF;
        bool hit = false;
        for (int i = 0; i < it.nRules; i++) {
            const RruleIndex *r = noteRule(it, i);
            if (!r || ruleIsUndatedTodo(r) || !ruleHits(*r, day)) continue;
            int minute = minuteOfRule(*r);
            if (!hit || minute < best) {
                best = minute;
                hit = true;
            }
        }
        if (hit) {
            formatDue(it.due, sizeof(it.due), day, (uint16_t)best);
            return;
        }
        char next[11];
        if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
        memcpy(day, next, 11);
    }
    paintLast();
}

static char gDueDay[11];

static void ensureFreshDues() {
    if (!items) return;
    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (strlen(today) < 10) return;
    if (!strncmp(gDueDay, today, 10)) return;
    memcpy(gDueDay, today, 10);
    gDueDay[10] = 0;
    for (int i = 0; i < nItems; i++) refreshOneDue(items[i], today);
}

static bool indexActiveOn(const IndexNote &it, const char *iso) {
    for (int i = 0; i < it.nRules; i++) {
        const RruleIndex *r = noteRule(it, i);
        if (r && ruleHits(*r, iso)) return true;
    }
    return false;
}

static void loadRulesFromFile(IndexNote &it, Kind kind) {
    char path[80];
    notePath(path, sizeof(path), kind, it.file, ".meta.json");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return;
    String body;
    body.reserve((size_t)f.size() + 1);
    while (f.available()) body += (char)f.read();
    f.close();
    releaseRules(it.ruleAt, it.nRules);
    walkTasks(body, gTaskWalk);
    commitRules(it, gTaskWalk.indexRules, gTaskWalk.nIndexRules);
    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (today[0]) refreshOneDue(it, today);
}

static void fillIndex(IndexNote &it, const char *base, const char *title, Kind kind,
                      const char *due, bool someday, const char *created,
                      uint16_t doneMask, const RruleIndex *rules, int nRules,
                      uint16_t durSec) {
    memset(&it, 0, sizeof(it));
    strncpy(it.file, base, sizeof(it.file) - 1);
    copyUtf8(it.title, sizeof(it.title), title && title[0] ? title : base);
    copyUtf8(it.due, sizeof(it.due), due ? due : "");
    copyUtf8(it.created, sizeof(it.created), created ? created : "");
    it.kind = (uint8_t)kind;
    it.someday = someday ? 1 : 0;
    it.doneMask = doneMask;
    it.durSec = durSec;
    commitRules(it, rules, nRules);
    if (it.nRules) {
        char today[16] = "";
        clockDateIso(today, sizeof(today));
        if (today[0]) refreshOneDue(it, today);
    }
}

static void sortIndex();

// Filed takes are 16 kHz, 16-bit, mono. The 44-byte header is not samples.
static uint16_t durSecFromBytes(size_t nbytes) {
    if (nbytes <= 44) return 0;
    uint32_t sec = (uint32_t)((nbytes - 44) / (16000u * 2u));
    if (sec > 65535u) sec = 65535u;
    return (uint16_t)sec;
}

static uint16_t durSecOfWav(Kind kind, const char *stem) {
    if (!sdOk || !stem || !stem[0]) return 0;
    char path[80];
    notePath(path, sizeof(path), kind, stem, ".wav");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    size_t n = f.size();
    f.close();
    return durSecFromBytes(n);
}

static void addItem(const char *base, const char *title, Kind kind, const char *due,
                    bool someday, const char *summary = "", const char *topics = "",
                    const char *actions = "", const char *facts = "",
                    const char *created = "", const char *dues = "",
                    const RruleIndex *rules = nullptr, int nRules = 0,
                    uint16_t durSec = 0) {
    (void)summary;
    (void)topics;
    (void)actions;
    (void)facts;
    (void)dues;
    if (!ensureIndexMem()) return;
    for (int i = 0; i < nItems; i++) {
        if (!strcmp(items[i].file, base)) {
            // Refresh in place. The completion mask stays: re-running the LLM
            // should not untick work the user already finished.
            uint16_t keepMask = items[i].doneMask;
            uint16_t keepDur = durSec ? durSec : items[i].durSec;
            releaseRules(items[i].ruleAt, items[i].nRules);
            items[i].nRules = 0;
            fillIndex(items[i], base, title, kind, due, someday, created, keepMask, rules, nRules,
                      keepDur);
            return;
        }
    }
    if (!ensureItemsCap(nItems + 1)) {
        if (!indexFullWarned) {
            indexFullWarned = true;
            Serial.printf("[store] catalog cache full (%d notes): later notes stay on SD only\n",
                          nItems);
        }
        return;
    }
    fillIndex(items[nItems], base, title, kind, due, someday, created, doneMaskOf(base, kind),
              rules, nRules, durSec);
    nItems++;
}

bool addMemo(const char *file, const char *title, Kind kind, const char *due, bool someday,
             const char *summary, const char *topics, const char *actions,
             const char *facts, const char *created, const char *dues) {
    if (!file || !file[0]) return false;
    addItem(file, title, kind, due, someday, summary, topics, actions, facts, created, dues);
    for (int i = 0; i < nItems; i++) {
        if (strcmp(items[i].file, file)) continue;
        loadRulesFromFile(items[i], kind);
        if (!items[i].durSec) items[i].durSec = durSecOfWav(kind, file);
        break;
    }
    sortIndex();
    saveCatalog();
    return true;
}

bool memoActiveOnDate(const MemoItem *m, const char *isoDate) {
    if (!m || !isoDate || strlen(isoDate) < 10) return false;
    const IndexNote *it = m->file[0] ? indexNoteByFile(m->file) : nullptr;
    if (!it || !it->nRules) return false;
    return indexActiveOn(*it, isoDate);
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
    if (!items) return 0;
    if (kind == Kind::Any) return nItems;
    int n = 0;
    uint8_t want = (uint8_t)kind;
    for (int i = 0; i < nItems; i++)
        if (items[i].kind == want) n++;
    return n;
}

// Returns the index-th item of that kind, walking the mixed list in insertion
// order so the on-screen order stays stable.
const IndexNote *memoAt(Kind kind, int index) {
    if (!items) return nullptr;
    ensureFreshDues();
    if (index < 0) return nullptr;
    int seen = 0;
    uint8_t want = (uint8_t)kind;
    for (int i = 0; i < nItems; i++) {
        if (kind != Kind::Any && items[i].kind != want) continue;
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

// True when `a` should sit above `b`: later recording time, then higher serial.
static bool indexNewer(const IndexNote &a, const IndexNote &b) {
    int cmp = strcmp(a.created, b.created);
    if (cmp != 0) return cmp > 0;
    return serialOf(a.file) > serialOf(b.file);
}

static void sortIndex() {
    static IndexNote sortKey;
    for (int i = 1; i < nItems; i++) {
        sortKey = items[i];
        int j = i - 1;
        while (j >= 0 && indexNewer(sortKey, items[j])) {
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = sortKey;
    }
}

// Scans the three folders and rebuilds the PSRAM cache (+ SD catalog). Titles
// come from meta.json when present, else the transcript's first line, else the
// filename. Order is calendar → todos → notes.
int scanAudioFiles() {
    if (!sdOk) return -1;
    if (!ensureIndexMem()) return -1;
    nItems = 0;
    gRuleCount = 0;
    rulePoolWarned = false;
    indexFullWarned = false;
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
                // Recording scratch names (notes/tmpNNN.wav). Left behind by a
                // power cut or a failed stage; not a finished note. Keep them
                // off the UI / web list until the user runs `u tmp`.
                // Do not `continue` here: that skipped openNextFile() and spun
                // forever on the same tmp entry after a demo / interrupted take.
                if (!(k == Kind::Note && !strncmp(stem, "tmp", 3))) {
                    // Static: Meta is ~1.7 KB; stack allocation inside scan from
                    // the console loopTask blew the canary (u repeat).
                    static Meta m;
                    clearMeta(m);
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
                            m.topics, m.actions, m.facts, m.created, m.dues,
                            haveMeta ? gTaskWalk.indexRules : nullptr,
                            haveMeta ? gTaskWalk.nIndexRules : 0,
                            durSecFromBytes(entry.size()));
                    added++;
                }
            }
            // Meta-only "occurrence" clones from the old expand path are ignored:
            // one recording stays one card; multi-day schedules live in dues[].
            entry.close();
            entry = dir.openNextFile();
        }
        dir.close();
    }

    // Newest recording first, so each box opens on its latest take.
    sortIndex();
    saveCatalog();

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

    // Static: Meta is ~1.7 KB; stack allocation from the web handler (loopTask
    // ~8 KB) overflowed the canary and rebooted in a flash loop.
    static Meta m;
    clearMeta(m);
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
    fillMemoFromMeta(out, stem, kind, m);
    out->doneMask = doneMaskOf(stem, kind);
    return true;
}

bool loadNoteRepeat(Kind kind, const char *stem, RepeatRule *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!sdOk || !stem || !stem[0]) return false;
    static Meta m;
    clearMeta(m);
    if (!readMeta(kind, stem, m) || !m.hasRepeat) return false;
    out->valid = true;
    copyUtf8(out->freq, sizeof(out->freq), m.repeatFreq);
    copyUtf8(out->from, sizeof(out->from), m.repeatFrom);
    copyUtf8(out->until, sizeof(out->until), m.repeatUntil);
    copyUtf8(out->times, sizeof(out->times), m.repeatTimes);
    copyUtf8(out->action, sizeof(out->action),
             m.repeatAction[0] ? m.repeatAction : m.title);
    out->monthday = m.repeatMonthday;
    out->month = m.repeatMonth;
    copyUtf8(out->byDay, sizeof(out->byDay), m.repeatByDay);
    copyUtf8(out->monthdays, sizeof(out->monthdays), m.repeatMonthdays);
    copyUtf8(out->dates, sizeof(out->dates), m.repeatDates);
    return true;
}

int loadNoteSchedules(Kind kind, const char *stem, RepeatRule *out, int maxOut, char *shotDues,
                      size_t shotDuesN, char *shotActs, size_t shotActsN, bool *hasTasks) {
    if (shotDues && shotDuesN) shotDues[0] = 0;
    if (shotActs && shotActsN) shotActs[0] = 0;
    if (hasTasks) *hasTasks = false;
    if (!sdOk || !stem || !stem[0] || !out || maxOut <= 0) return 0;
    char path[64];
    notePath(path, sizeof(path), kind, stem, ".meta.json");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    String body;
    body.reserve((size_t)f.size() + 1);
    while (f.available()) body += (char)f.read();
    f.close();
    walkTasks(body, gTaskWalk);
    if (hasTasks) *hasTasks = gTaskWalk.found;
    if (!gTaskWalk.found) return 0;
    int n = gTaskWalk.nRules;
    if (n > maxOut) n = maxOut;
    for (int i = 0; i < n; i++) out[i] = gTaskWalk.rules[i];
    if (shotDues && shotDuesN) copyUtf8(shotDues, shotDuesN, gTaskWalk.shotDues);
    if (shotActs && shotActsN) copyUtf8(shotActs, shotActsN, gTaskWalk.shotActs);
    return n;
}

int loadTaskHumanSummaries(Kind kind, const char *stem, char *out, size_t n) {
    if (!out || n == 0) return 0;
    out[0] = 0;
    if (!sdOk || !stem || !stem[0]) return 0;
    char path[64];
    notePath(path, sizeof(path), kind, stem, ".meta.json");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    String body;
    body.reserve((size_t)f.size() + 1);
    while (f.available()) body += (char)f.read();
    f.close();

    int at = body.indexOf("\"tasks\"");
    if (at < 0) return 0;
    at = body.indexOf(':', at);
    if (at < 0) return 0;
    at++;
    while (at < (int)body.length() &&
           (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t'))
        at++;
    if (at >= (int)body.length() || body[at] != '[') return 0;

    size_t used = 0;
    int count = 0;
    int depth = 0;
    int objStart = -1;
    bool inStr = false;
    for (int i = at; i < (int)body.length() && count < 8; i++) {
        char c = body[i];
        if (inStr) {
            if (c == '\\' && i + 1 < (int)body.length()) {
                i++;
                continue;
            }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            inStr = true;
            continue;
        }
        if (c == '{') {
            if (depth == 0) objStart = i;
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0 && objStart >= 0) {
                String one = body.substring(objStart, i + 1);
                char sum[192] = "";
                fieldStr(one, "human_readable_summary", sum, sizeof(sum));
                if (sum[0]) {
                    appendNlField(out, n, used, sum);
                    count++;
                }
                objStart = -1;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return count;
}

bool loadPendingMeta(const char *base, MemoItem *out) {
    if (!sdOk || !base || !base[0] || !out) return false;
    char path[80];
    pendingPath(path, sizeof(path), base, ".meta.json");
    static Meta m;
    clearMeta(m);
    if (!readMetaPath(path, m)) return false;
    memset(out, 0, sizeof(*out));
    fillMemoFromMeta(out, base, Kind::Note, m);
    return true;
}

// ---------------------------------------------------------------- naming

// Highest serial ever handed out, persisted on the card. Without it the next
// serial is just "highest file on disk + 1": deleting the newest note frees its
// number, and sidecars left by a partial delete (notably .done) are then
// inherited by the next note that happens to get the same name.
static const char *kSerialFloorPath = "/fieldnote/.seq";

static int readSerialFloor() {
    File f = SD_MMC.open(kSerialFloorPath, FILE_READ);
    if (!f) return 0;
    String s = f.readStringUntil('\n');
    f.close();
    int v = s.toInt();
    return (v > 0 && v < 99999) ? v : 0;
}

static void writeSerialFloor(int serial) {
    if (serial <= readSerialFloor()) return;
    SD_MMC.remove(kSerialFloorPath);
    File f = SD_MMC.open(kSerialFloorPath, FILE_WRITE);
    if (!f) return;
    f.printf("%d\n", serial);
    f.close();
}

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
    const int floor = readSerialFloor();
    return (highest > floor ? highest : floor) + 1;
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
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".asr.parts",
                                 ".meta.json"};
    int done = 0;
    char src[80], dst[80];

    // Source may be in any box folder or pending. Searching only Note+Calendar
    // used to leave todo→calendar reprocesses stuck in todos/ (monthly habits).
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

        for (Kind c : {Kind::Calendar, Kind::Todo, Kind::Note}) {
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
    // Never overwrite an existing note: a half-deleted note can still own
    // sidecars, and reusing its serial would silently merge two histories.
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".asr.parts",
                                 ".meta.json", ".done"};
    bool freeSerial = false;
    for (int attempt = 0; attempt < 64 && serial <= 99999; attempt++, serial++) {
        snprintf(newBase, sizeof(newBase), "%s%03d", kindKey(kind), serial);
        bool taken = false;
        for (const char *ext : exts) {
            char probe[80];
            notePath(probe, sizeof(probe), kind, newBase, ext);
            if (SD_MMC.exists(probe)) { taken = true; break; }
        }
        if (!taken) { freeSerial = true; break; }
    }
    if (!freeSerial) return -1;

    int moved = renameIntoKind(stagingBase, kind, newBase);
    if (moved <= 0) return -1;
    writeSerialFloor(serial);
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
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".asr.parts",
                                 ".meta.json"};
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

int listTempRecordings(char out[][24], int maxOut) {
    if (!sdOk || !out || maxOut <= 0) return 0;
    int n = 0;
    String dirPath = String(kRoot) + "/" + kindFolder(Kind::Note);
    File dir = SD_MMC.open(dirPath.c_str());
    if (!dir) return 0;
    File entry = dir.openNextFile();
    while (entry && n < maxOut) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        size_t len = strlen(base);
        if (len > 4 && base[0] != '.' && isNoteAudio(base) && !strncmp(base, "tmp", 3)) {
            size_t stemLen = len - 4;
            if (stemLen > 3 && stemLen < 24) {
                snprintf(out[n], 24, "%.*s", (int)stemLen, base);
                n++;
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    if (entry) entry.close();
    dir.close();
    return n;
}

int stageTempRecording(const char *tmpBase, char *outPending, size_t n) {
    if (!tmpBase || strncmp(tmpBase, "tmp", 3) != 0) return -1;
    char path[80];
    notePath(path, sizeof(path), Kind::Note, tmpBase, ".wav");
    if (!SD_MMC.exists(path)) return -1;
    return stageToPending(tmpBase, outPending, n);
}

// Stages interrupted notes/tmpNNN.wav into pending/ when the user asks
// (console `u tmp` or web). Boot does not call this.
int recoverTempRecordings() {
    char found[16][24];
    int n = listTempRecordings(found, 16);
    int recovered = 0;
    for (int i = 0; i < n; i++) {
        char staged[24];
        if (stageTempRecording(found[i], staged, sizeof(staged)) > 0) recovered++;
    }
    if (recovered) {
        Serial.printf("[store] recovered %d interrupted recording(s) into pending/\n",
                      recovered);
    }
    return recovered;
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

int listSyncQueue(char out[][24], int maxOut) {
    if (!sdOk || !out || maxOut <= 0) return 0;
    int n = listPending(out, maxOut);

    File dir = SD_MMC.open(kPendingDir);
    if (!dir) return n;

    char failed[16][24];
    int nf = 0;
    File entry = dir.openNextFile();
    while (entry && nf < 16) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        if (isNoteAudio(base) && !strncmp(base, "failed", 6)) {
            snprintf(failed[nf], 24, "%.*s", (int)(strlen(base) - 4), base);
            nf++;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    if (entry) entry.close();
    dir.close();

    for (int i = 1; i < nf; i++) {
        char key[24];
        strncpy(key, failed[i], sizeof(key) - 1);
        key[sizeof(key) - 1] = 0;
        int j = i - 1;
        while (j >= 0 && atoi(failed[j] + 6) > atoi(key + 6)) {
            strncpy(failed[j + 1], failed[j], sizeof(failed[0]) - 1);
            failed[j + 1][sizeof(failed[0]) - 1] = 0;
            j--;
        }
        strncpy(failed[j + 1], key, sizeof(failed[0]) - 1);
        failed[j + 1][sizeof(failed[0]) - 1] = 0;
    }

    for (int i = 0; i < nf && n < maxOut; i++) {
        strncpy(out[n], failed[i], sizeof(out[0]) - 1);
        out[n][sizeof(out[0]) - 1] = 0;
        n++;
    }
    return n;
}

int syncQueueCount() {
    char names[16][24];
    return listSyncQueue(names, 16);
}

// ---------------------------------------------------------------- migration

// Moves every file with this base name into the folder for `kind`.
int moveNoteToKind(const char *base, Kind kind, Kind from) {
    if (!sdOk || !base || !base[0]) return -1;
    char targetDir[48];
    snprintf(targetDir, sizeof(targetDir), "%s/%s", kRoot, kindFolder(kind));
    SD_MMC.mkdir(targetDir);

    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".asr.parts",
                                 ".meta.json"};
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
            // Only count a note that actually moved. moveNoteToKind() returns
            // the number of files relocated; a destination that already exists
            // can fail forever, and counting it printed "migrated 2" every boot.
            if (moveNoteToKind(stem, target) > 0) moved++;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return moved;
}

// ------------------------------------------------------------- on-disk catalog
//
// Authoritative note directory on the card (CrossPoint-style library.idx idea):
// `/fieldnote/.catalog.idx` holds every IndexNote + the rrule pool. PSRAM is only
// a working cache that grows to match. Cold boot prefers loading this file when
// its wavCount fingerprint still matches the card, skipping a full meta rescan.
//
// Deep-sleep still uses a one-shot `.index.snap` + RTC token so a key wake does
// not rebuild anything; that path is unchanged in spirit.
static const char *kCatalogPath = "/fieldnote/.catalog.idx";
static const char *kCatalogStagePath = "/fieldnote/.catalog.stage";
static const uint32_t kCatalogMagic = 0x31434154;  // "TAC1" LE
static const uint32_t kCatalogVersion = 4;  // v4: keep undated todo placeholders (dtstart=0)

struct CatalogHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t itemSize;
    uint32_t ruleSize;
    uint32_t count;
    uint32_t ruleCount;
    uint32_t wavCount;
    uint32_t reserved;
};

static bool saveCatalog() {
    if (!sdOk || !items || !gRulePool) return false;
    const uint32_t t0 = millis();
    SD_MMC.remove(kCatalogStagePath);
    File f = SD_MMC.open(kCatalogStagePath, FILE_WRITE);
    if (!f) return false;
    CatalogHeader h = {kCatalogMagic,
                       kCatalogVersion,
                       (uint32_t)sizeof(IndexNote),
                       (uint32_t)sizeof(RruleIndex),
                       (uint32_t)nItems,
                       (uint32_t)gRuleCount,
                       (uint32_t)countCardNotes(),
                       0};
    const size_t body = (size_t)nItems * sizeof(IndexNote);
    const size_t rules = (size_t)gRuleCount * sizeof(RruleIndex);
    bool ok = f.write((const uint8_t *)&h, sizeof(h)) == sizeof(h);
    if (ok && body) ok = f.write((const uint8_t *)items, body) == body;
    if (ok && rules) ok = f.write((const uint8_t *)gRulePool, rules) == rules;
    f.close();
    if (!ok) {
        SD_MMC.remove(kCatalogStagePath);
        Serial.println("[store] catalog stage write FAILED");
        return false;
    }
    SD_MMC.remove(kCatalogPath);
    ok = SD_MMC.rename(kCatalogStagePath, kCatalogPath);
    Serial.printf("[store] catalog %s, %d note(s), %d rule(s), wav=%u, %lu ms\n",
                  ok ? "saved" : "rename FAILED", nItems, gRuleCount, (unsigned)h.wavCount,
                  (unsigned long)(millis() - t0));
    return ok;
}

static bool loadCatalog() {
    if (!ensureIndexMem()) return false;
    File f = SD_MMC.open(kCatalogPath, FILE_READ);
    if (!f) return false;
    CatalogHeader h;
    bool ok = f.read((uint8_t *)&h, sizeof(h)) == sizeof(h) && h.magic == kCatalogMagic &&
              h.version == kCatalogVersion && h.itemSize == sizeof(IndexNote) &&
              h.ruleSize == sizeof(RruleIndex) && h.count <= (uint32_t)kMaxItems &&
              h.ruleCount <= (uint32_t)kMaxRules;
    const size_t body = ok ? (size_t)h.count * sizeof(IndexNote) : 0;
    const size_t rules = ok ? (size_t)h.ruleCount * sizeof(RruleIndex) : 0;
    if (ok) ok = (size_t)f.size() == sizeof(h) + body + rules;
    if (ok) {
        int wavNow = countCardNotes();
        if ((uint32_t)wavNow != h.wavCount) {
            Serial.printf("[store] catalog stale (wav %u vs file %u), rescanning\n",
                          (unsigned)wavNow, (unsigned)h.wavCount);
            ok = false;
        }
    }
    if (ok) ok = ensureItemsCap((int)h.count) && ensureRulesCap((int)h.ruleCount ? (int)h.ruleCount : 1);
    if (ok && body) ok = (size_t)f.read((uint8_t *)items, body) == body;
    if (ok && rules) ok = (size_t)f.read((uint8_t *)gRulePool, rules) == rules;
    f.close();
    if (!ok) {
        nItems = 0;
        gRuleCount = 0;
        return false;
    }
    nItems = (int)h.count;
    gRuleCount = (int)h.ruleCount;
    return true;
}

// ------------------------------------------------------------- sleep snapshot
//
// The index survives deep sleep as a file, so a wake does not have to rebuild it.
// The token ties the file to this one sleep (RTC-cleared on non-sleep resets).
static const char *kSnapshotPath = "/fieldnote/.index.snap";
static const uint32_t kSnapshotMagic = 0x58444E49;   // "INDX"

struct SnapshotHeader {
    uint32_t magic;
    uint32_t token;
    uint32_t itemSize;
    uint32_t count;
    uint32_t ruleSize;
    uint32_t ruleCount;
};

RTC_DATA_ATTR static uint32_t snapshotToken = 0;

void storeSuspend() {
    snapshotToken = 0;
    if (!sdOk || !items || !gRulePool) return;
    saveCatalog();  // keep the durable catalog current across sleep too
    const uint32_t t0 = millis();
    File f = SD_MMC.open(kSnapshotPath, FILE_WRITE);
    if (!f) return;
    SnapshotHeader h = {kSnapshotMagic, esp_random() | 1u, (uint32_t)sizeof(IndexNote),
                        (uint32_t)nItems, (uint32_t)sizeof(RruleIndex), (uint32_t)gRuleCount};
    const size_t body = (size_t)nItems * sizeof(IndexNote);
    const size_t rules = (size_t)gRuleCount * sizeof(RruleIndex);
    bool ok = f.write((const uint8_t *)&h, sizeof(h)) == sizeof(h);
    if (ok && body) ok = f.write((const uint8_t *)items, body) == body;
    if (ok && rules) ok = f.write((const uint8_t *)gRulePool, rules) == rules;
    f.close();
    if (ok) snapshotToken = h.token;
    Serial.printf("[store] index snapshot %s, %d note(s), %lu ms\n", ok ? "saved" : "FAILED",
                  nItems, (unsigned long)(millis() - t0));
}

static bool resumeFromSnapshot() {
    const uint32_t token = snapshotToken;
    snapshotToken = 0;
    if (!token || !ensureIndexMem()) return false;
    File f = SD_MMC.open(kSnapshotPath, FILE_READ);
    if (!f) return false;
    SnapshotHeader h;
    bool ok = f.read((uint8_t *)&h, sizeof(h)) == sizeof(h) && h.magic == kSnapshotMagic &&
              h.token == token && h.itemSize == sizeof(IndexNote) &&
              h.count <= (uint32_t)kMaxItems && h.ruleSize == sizeof(RruleIndex) &&
              h.ruleCount <= (uint32_t)kMaxRules;
    const size_t body = ok ? (size_t)h.count * sizeof(IndexNote) : 0;
    const size_t rules = ok ? (size_t)h.ruleCount * sizeof(RruleIndex) : 0;
    if (ok) ok = (size_t)f.size() == sizeof(h) + body + rules;
    if (ok) ok = ensureItemsCap((int)h.count) && ensureRulesCap((int)h.ruleCount ? (int)h.ruleCount : 1);
    if (ok && body) ok = (size_t)f.read((uint8_t *)items, body) == body;
    if (ok && rules) ok = (size_t)f.read((uint8_t *)gRulePool, rules) == rules;
    f.close();
    if (!ok) {
        nItems = 0;
        gRuleCount = 0;
        return false;
    }
    nItems = (int)h.count;
    gRuleCount = (int)h.ruleCount;
    return true;
}

void storeBegin(bool resume) {
    const uint32_t t0 = millis();
    SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
    sdOk = SD_MMC.begin("/sdcard", true);
    if (!sdOk) return;
    if (!ensureIndexMem()) {
        Serial.println("[store] continuing without a note index (PSRAM alloc failed)");
    }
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

    int moved = migrateFlatFiles();
    if (moved > 0) Serial.printf("migrated %d note(s) into kind folders\n", moved);
    const uint32_t tPrep = millis();

    int added = -1;
    if (loadCatalog()) {
        added = nItems;
        Serial.printf("[store] catalog loaded %d note(s), %d rule(s)\n", nItems, gRuleCount);
    } else {
        added = scanAudioFiles();
        Serial.printf("indexed %d of %d note(s) on the card\n", nItems, added);
    }
    int ruled = 0, daily = 0;
    for (int i = 0; i < nItems; i++) {
        if (!items[i].nRules) continue;
        ruled++;
        for (int r = 0; r < items[i].nRules; r++) {
            const RruleIndex *rule = noteRule(items[i], r);
            if (rule && rule->freq == 1) {
                daily++;
                break;
            }
        }
    }
    Serial.printf("[store] schedule rules on %d note(s), %d daily, %d in the pool\n", ruled, daily,
                  gRuleCount);
    if (added >= 0 && added > nItems) {
        Serial.printf("[store] WARNING: %d note(s) could not fit the PSRAM cache\n",
                      added - nItems);
    }
    Serial.printf("[store] mount %lu, folders+migrate %lu, catalog/scan %lu ms\n",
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

// Home TODAY counters. Calendar counts every task that hits today (one rrule /
// one-shot per hit), same as web Today rows. Todo counts every open non-someday
// todo.
const IndexNote *indexNoteAt(int i) {
    if (!items || i < 0 || i >= nItems) return nullptr;
    return &items[i];
}

const RruleIndex *indexRuleAt(const IndexNote *it, int i) {
    if (!it) return nullptr;
    return noteRule(*it, i);
}

int indexWavDurationSec(const char *file) {
    const IndexNote *it = indexNoteByFile(file);
    return it ? (int)it->durSec : 0;
}

bool indexRuleHitsDate(const RruleIndex *r, const char *isoDate) {
    if (!r || !isoDate || strlen(isoDate) < 10) return false;
    return ruleHits(*r, isoDate);
}

void indexRuleDueOnDate(const RruleIndex *r, const char *isoDate, char *out, size_t n) {
    if (!out || n < 11) return;
    out[0] = 0;
    if (!r || !isoDate || strlen(isoDate) < 10) return;
    formatDue(out, n, isoDate, (uint16_t)minuteOfRule(*r));
}

bool indexRuleNextDue(const RruleIndex *r, const char *fromDay, char *out, size_t n,
                      int maxDays) {
    if (!out || n < 11) return false;
    out[0] = 0;
    if (!r || !fromDay || strlen(fromDay) < 10) return false;
    if (maxDays < 1) maxDays = 1;
    if (maxDays > 400) maxDays = 400;
    char day[16];
    memcpy(day, fromDay, 10);
    day[10] = 0;

    // Jump to the next plausible calendar day for yearly/monthly instead of
    // scanning hundreds of empty days (that stalled the web page for minutes).
    if (r->freq == 4) {
        int y = atoi(day);
        int wantM = r->bymonth ? (int)r->bymonth : 0;
        int wantD = r->bymonthday ? (int)r->bymonthday : 0;
        if (!wantM || !wantD) {
            struct tm st;
            time_t ts = (time_t)r->dtstart_ts;
            if (localtime_r(&ts, &st)) {
                if (!wantM) wantM = st.tm_mon + 1;
                if (!wantD) wantD = st.tm_mday;
            }
        }
        if (wantM >= 1 && wantD >= 1) {
            int m = (day[5] - '0') * 10 + (day[6] - '0');
            int d = (day[8] - '0') * 10 + (day[9] - '0');
            if (m > wantM || (m == wantM && d > wantD)) y++;
            for (int guard = 0; guard < 40; guard++, y++) {
                char cand[16];
                snprintf(cand, sizeof(cand), "%04d-%02d-%02d", y, wantM, wantD);
                if (ruleHits(*r, cand)) {
                    formatDue(out, n, cand, (uint16_t)minuteOfRule(*r));
                    return out[0] != 0;
                }
            }
            return false;
        }
    } else if (r->freq == 3) {
        int wantD = r->bymonthday ? (int)r->bymonthday : 0;
        if (!wantD) {
            struct tm st;
            time_t ts = (time_t)r->dtstart_ts;
            if (localtime_r(&ts, &st)) wantD = st.tm_mday;
        }
        if (wantD >= 1) {
            int y = atoi(day);
            int m = (day[5] - '0') * 10 + (day[6] - '0');
            int d = (day[8] - '0') * 10 + (day[9] - '0');
            if (d > wantD) {
                m++;
                if (m > 12) {
                    m = 1;
                    y++;
                }
            }
            for (int guard = 0; guard < 48; guard++) {
                char cand[16];
                snprintf(cand, sizeof(cand), "%04d-%02d-%02d", y, m, wantD);
                if (ruleHits(*r, cand)) {
                    formatDue(out, n, cand, (uint16_t)minuteOfRule(*r));
                    return out[0] != 0;
                }
                m++;
                if (m > 12) {
                    m = 1;
                    y++;
                }
            }
            return false;
        }
    } else if (r->freq == 2) {
        // Weekly: advance day-by-day only within one week stretch, then jump
        // by interval weeks instead of scanning hundreds of empty days.
        int interval = r->interval ? (int)r->interval : 1;
        for (int guard = 0; guard < 60; guard++) {
            if (ruleHits(*r, day)) {
                formatDue(out, n, day, (uint16_t)minuteOfRule(*r));
                return out[0] != 0;
            }
            char next[16];
            int step = 1;
            struct tm tm;
            time_t ts = dayStartTs(day);
            if (ts && localtime_r(&ts, &tm)) {
                uint8_t mask = r->byday_mask;
                if (!mask) {
                    struct tm st;
                    time_t sts = (time_t)r->dtstart_ts;
                    if (localtime_r(&sts, &st)) mask = (uint8_t)(1u << st.tm_wday);
                }
                // After Saturday (or last masked weekday), jump by interval weeks.
                if (mask && tm.tm_wday == 6)
                    step = 1 + 7 * (interval - 1);
            }
            if (!shiftIsoDate(day, step, next, sizeof(next))) break;
            memcpy(day, next, 11);
        }
        return false;
    } else if (r->freq == 1) {
        int interval = r->interval ? (int)r->interval : 1;
        for (int guard = 0; guard < 400; guard++) {
            if (ruleHits(*r, day)) {
                formatDue(out, n, day, (uint16_t)minuteOfRule(*r));
                return out[0] != 0;
            }
            char next[16];
            if (!shiftIsoDate(day, interval, next, sizeof(next))) break;
            memcpy(day, next, 11);
        }
        return false;
    }

    for (int i = 0; i < maxDays; i++) {
        if (ruleHits(*r, day)) {
            formatDue(out, n, day, (uint16_t)minuteOfRule(*r));
            return out[0] != 0;
        }
        char next[16];
        if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
        memcpy(day, next, 11);
    }
    return false;
}


const IndexNote *indexNoteByFile(const char *file) {
    if (!items || !file || !file[0]) return nullptr;
    for (int i = 0; i < nItems; i++) {
        if (!strcmp(items[i].file, file)) return &items[i];
    }
    return nullptr;
}

bool indexActiveOnDate(const IndexNote *it, const char *isoDate) {
    if (!it || !isoDate || strlen(isoDate) < 10) return false;
    return indexActiveOn(*it, isoDate);
}

bool indexHasOccurrenceAfter(const IndexNote *it, const char *isoDate) {
    if (!it || !isoDate || strlen(isoDate) < 10) return false;
    time_t today = dayStartTs(isoDate);
    if (!today) return false;
    time_t tomorrow = today + 86400;
    if (!it->nRules) return false;
    for (int i = 0; i < it->nRules; i++) {
        const RruleIndex *r = noteRule(*it, i);
        if (!r) continue;
        if (r->until_ts && (time_t)r->until_ts < tomorrow) continue;
        if (r->freq == 0) {
            if ((time_t)r->dtstart_ts >= tomorrow) return true;
            continue;
        }
        return true;
    }
    return false;
}

bool indexHasOccurrenceInNextDays(const IndexNote *it, const char *fromDate, int days) {
    if (!it || !fromDate || strlen(fromDate) < 10 || days <= 0 || !it->nRules) return false;
    for (int d = 1; d <= days; d++) {
        char day[16];
        if (!shiftIsoDate(fromDate, d, day, sizeof(day))) continue;
        if (indexActiveOn(*it, day)) return true;
    }
    return false;
}

int indexHitsOnDate(const IndexNote *it, const char *isoDate, char dues[][20], int maxOut) {
    if (!it || !isoDate || strlen(isoDate) < 10 || !dues || maxOut <= 0) return 0;
    int n = 0;
    for (int ri = 0; ri < it->nRules && n < maxOut; ri++) {
        const RruleIndex *r = noteRule(*it, ri);
        if (!r || !ruleHits(*r, isoDate)) continue;
        formatDue(dues[n], 20, isoDate, (uint16_t)minuteOfRule(*r));
        n++;
    }
    return n;
}

int indexHitsInNextDays(const IndexNote *it, const char *fromDate, int days,
                        char dues[][20], int maxOut) {
    if (!it || !fromDate || strlen(fromDate) < 10 || days <= 0 || !dues || maxOut <= 0)
        return 0;
    int n = 0;
    for (int d = 1; d <= days && n < maxOut; d++) {
        char day[16];
        if (!shiftIsoDate(fromDate, d, day, sizeof(day))) continue;
        n += indexHitsOnDate(it, day, dues + n, maxOut - n);
    }
    return n;
}

static int collectTodayCalendarTasks(TodayTask *out, int maxOut) {
    if (!items) return 0;
    ensureFreshDues();
    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (strlen(today) < 10) return 0;

    int n = 0;
    uint8_t cal = (uint8_t)Kind::Calendar;
    for (int i = 0; i < nItems; i++) {
        if (items[i].kind != cal) continue;
        for (int ri = 0; ri < items[i].nRules; ri++) {
            const RruleIndex *r = noteRule(items[i], ri);
            if (!r || !ruleHits(*r, today)) continue;
            if (out && n < maxOut) {
                out[n].itemAt = (uint16_t)i;
                formatDue(out[n].due, sizeof(out[n].due), today, (uint16_t)minuteOfRule(*r));
            }
            n++;
        }
    }
    if (out && n > 1) {
        int cap = n < maxOut ? n : maxOut;
        for (int a = 0; a < cap; a++) {
            int best = a;
            for (int b = a + 1; b < cap; b++)
                if (strcmp(out[b].due, out[best].due) < 0) best = b;
            if (best != a) {
                TodayTask tmp = out[a];
                out[a] = out[best];
                out[best] = tmp;
            }
        }
    }
    return n;
}

int fillTodayCalendarTasks(TodayTask *out, int maxOut) {
    if (!out || maxOut <= 0) return 0;
    return collectTodayCalendarTasks(out, maxOut);
}

int fillUpcomingCalendarTasks(TodayTask *out, int maxOut, int daySpan) {
    if (!out || maxOut <= 0 || !items) return 0;
    if (daySpan < 1) daySpan = 1;
    if (daySpan > 60) daySpan = 60;
    ensureFreshDues();
    char day[16] = "";
    clockDateIso(day, sizeof(day));
    if (strlen(day) < 10) return 0;

    int n = 0;
    uint8_t cal = (uint8_t)Kind::Calendar;
    for (int d = 0; d < daySpan && n < maxOut; d++) {
        for (int i = 0; i < nItems && n < maxOut; i++) {
            if (items[i].kind != cal) continue;
            for (int ri = 0; ri < items[i].nRules && n < maxOut; ri++) {
                const RruleIndex *r = noteRule(items[i], ri);
                if (!r || !ruleHits(*r, day)) continue;
                out[n].itemAt = (uint16_t)i;
                formatDue(out[n].due, sizeof(out[n].due), day, (uint16_t)minuteOfRule(*r));
                n++;
            }
        }
        char next[16];
        if (!shiftIsoDate(day, 1, next, sizeof(next))) break;
        memcpy(day, next, 11);
    }
    if (n > 1) {
        for (int a = 0; a < n; a++) {
            int best = a;
            for (int b = a + 1; b < n; b++)
                if (strcmp(out[b].due, out[best].due) < 0) best = b;
            if (best != a) {
                TodayTask tmp = out[a];
                out[a] = out[best];
                out[best] = tmp;
            }
        }
    }
    return n;
}

static int collectUndatedTodoTasks(TodayTask *out, int maxOut) {
    if (!items) return 0;
    int n = 0;
    uint8_t todo = (uint8_t)Kind::Todo;
    for (int i = 0; i < nItems; i++) {
        if (items[i].kind != todo) continue;
        for (int ri = 0; ri < items[i].nRules; ri++) {
            const RruleIndex *r = noteRule(items[i], ri);
            if (!ruleIsUndatedTodo(r)) continue;
            if (out && n < maxOut) {
                out[n].itemAt = (uint16_t)i;
                out[n].due[0] = 0;
            }
            n++;
        }
        // Pre-v3 catalog: todo note with no rules still means one undated task.
        if (items[i].nRules == 0) {
            if (out && n < maxOut) {
                out[n].itemAt = (uint16_t)i;
                out[n].due[0] = 0;
            }
            n++;
        }
    }
    return n;
}

int todayCount(const char *kindKeyName) {
    if (!sdOk || !items || !kindKeyName || !kindKeyName[0]) return 0;
    Kind want = kindFromKey(kindKeyName);
    if (want == Kind::Note) return 0;
    if (want == Kind::Calendar) return collectTodayCalendarTasks(nullptr, 0);
    if (want == Kind::Todo) return collectUndatedTodoTasks(nullptr, 0);
    return 0;
}

int fillUndatedTodoTasks(TodayTask *out, int maxOut) {
    if (!out || maxOut <= 0) return 0;
    return collectUndatedTodoTasks(out, maxOut);
}

int todayItems(Kind kind, const IndexNote **out, int maxOut) {
    if (!sdOk || !items || !out || maxOut <= 0) return 0;
    ensureFreshDues();
    if (kind == Kind::Note || kind == Kind::Any) return 0;

    char today[16] = "";
    clockDateIso(today, sizeof(today));
    if (!today[0]) return 0;

    // Calendar: notes with a hit today. Todo: notes that own at least one
    // undated task (Home counter uses fillUndatedTodoTasks for per-task rows).
    int n = 0;
    uint8_t wantByte = (uint8_t)kind;
    for (int i = 0; i < nItems && n < maxOut; i++) {
        if (items[i].kind != wantByte) continue;
        bool include = false;
        if (kind == Kind::Todo) {
            if (items[i].nRules == 0) {
                include = true;
            } else {
                for (int ri = 0; ri < items[i].nRules; ri++) {
                    if (ruleIsUndatedTodo(noteRule(items[i], ri))) {
                        include = true;
                        break;
                    }
                }
            }
        } else if (indexActiveOn(items[i], today)) {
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
// Returns the number of files removed, or a negative number when the delete was
// incomplete, so the caller can surface the failure instead of claiming success.
int deleteNote(const char *base, Kind kind) {
    if (!sdOk || !base || !base[0]) return -1;
    // .done is the Open/Done bitmask for web Today/Tasks; leave it behind and
    // a later note that reuses the serial could inherit stale ticks.
    static const char *exts[] = {".wav", ".txt", ".json", ".asr.json", ".asr.parts",
                                 ".meta.json", ".done"};
    int found = 0, removed = 0;
    char path[80];
    for (const char *ext : exts) {
        // Resolve per extension so a half-migrated note still gets cleaned up.
        char name[64];
        snprintf(name, sizeof(name), "%s%s", base, ext);
        if (resolveNoteFile(name, path, sizeof(path))) {
            found++;
            if (SD_MMC.remove(path)) removed++;
            else Serial.printf("[store] could not remove %s\n", path);
        }
    }
    // Drop the failure counter too, if the note was pending.
    snprintf(path, sizeof(path), "%s/%s.tries", kPendingDir, base);
    SD_MMC.remove(path);
    // Rebuild even after a partial delete: a stale in-RAM entry would keep
    // showing a note whose audio is already gone.
    if (found) scanAudioFiles();
    if (found != removed) {
        Serial.printf("[store] incomplete delete of %s: %d/%d file(s) removed\n",
                      base, removed, found);
        return -removed;
    }
    return removed;
}

// ---------------------------------------------------------------- completion (UI Open/Done)
//
// One sidecar per note: /fieldnote/<box>/<base>.done
// New format: newline-separated occurrence keys (YYYY-MM-DD or YYYY-MM-DDTHH:MM)
// from rrule hits. Ticking Tuesday 08:00 does not mark Wednesday 08:00.
// Legacy files that were a single decimal bitmask are ignored (treated as empty).

static const int kMaxDoneKeys = 128;

static void donePath(char *out, size_t n, const char *base, Kind kind) {
    notePath(out, n, kind, base, ".done");
}

static bool dueKeyLooksValid(const char *k) {
    if (!k || strlen(k) < 10) return false;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            if (k[i] != '-') return false;
        } else if (k[i] < '0' || k[i] > '9') {
            return false;
        }
    }
    if (!k[10]) return true;
    if (k[10] != 'T' || strlen(k) < 16) return false;
    return k[13] == ':' && k[11] >= '0' && k[11] <= '9';
}

static char gDoneCacheBase[24];
static uint8_t gDoneCacheKind = 255;
static char gDoneCacheKeys[kMaxDoneKeys][20];
static int gDoneCacheN = -1;

static void invalidateDoneCache() {
    gDoneCacheN = -1;
    gDoneCacheBase[0] = 0;
    gDoneCacheKind = 255;
}

static int loadDoneKeys(const char *base, Kind kind, char keys[][20], int maxOut) {
    if (!sdOk || !base || !keys || maxOut <= 0) return 0;
    char path[80];
    donePath(path, sizeof(path), base, kind);
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    String body;
    body.reserve((size_t)f.size() + 1);
    while (f.available()) body += (char)f.read();
    f.close();
    body.trim();
    if (!body.length()) return 0;
    // Legacy uint16 decimal mask: a single integer line. Drop it.
    bool onlyDigits = true;
    for (unsigned i = 0; i < body.length(); i++) {
        char c = body[i];
        if (c == '\n' || c == '\r' || c == ' ') continue;
        if (c < '0' || c > '9') {
            onlyDigits = false;
            break;
        }
    }
    if (onlyDigits) return 0;

    int n = 0;
    int start = 0;
    while (start <= (int)body.length() && n < maxOut) {
        int nl = body.indexOf('\n', start);
        if (nl < 0) nl = body.length();
        String one = body.substring(start, nl);
        one.trim();
        if (one.length() && dueKeyLooksValid(one.c_str())) {
            strncpy(keys[n], one.c_str(), 19);
            keys[n][19] = 0;
            n++;
        }
        start = nl + 1;
    }
    return n;
}

static bool saveDoneKeys(const char *base, Kind kind, char keys[][20], int n) {
    if (!sdOk || !base) return false;
    char path[80];
    donePath(path, sizeof(path), base, kind);
    if (n <= 0) {
        SD_MMC.remove(path);
        return true;
    }
    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) return false;
    for (int i = 0; i < n; i++) {
        if (!keys[i][0]) continue;
        f.println(keys[i]);
    }
    f.close();
    return true;
}

bool occurrenceIsDone(const char *base, Kind kind, const char *dueIso) {
    if (!dueIso || !dueIso[0] || !base) return false;
    int n = gDoneCacheN;
    if (n < 0 || gDoneCacheKind != (uint8_t)kind || strcmp(gDoneCacheBase, base) != 0) {
        strncpy(gDoneCacheBase, base, sizeof(gDoneCacheBase) - 1);
        gDoneCacheBase[sizeof(gDoneCacheBase) - 1] = 0;
        gDoneCacheKind = (uint8_t)kind;
        n = loadDoneKeys(base, kind, gDoneCacheKeys, kMaxDoneKeys);
        gDoneCacheN = n;
    }
    for (int i = 0; i < n; i++)
        if (!strcmp(gDoneCacheKeys[i], dueIso)) return true;
    return false;
}

bool toggleOccurrence(const char *base, Kind kind, const char *dueIso) {
    if (!sdOk || !base || !dueKeyLooksValid(dueIso)) return false;
    invalidateDoneCache();
    // Static: 128×20 on loopTask stack tripped the canary during web ticks.
    static char keys[kMaxDoneKeys][20];
    int n = loadDoneKeys(base, kind, keys, kMaxDoneKeys);
    int found = -1;
    for (int i = 0; i < n; i++) {
        if (!strcmp(keys[i], dueIso)) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        for (int i = found; i + 1 < n; i++) memcpy(keys[i], keys[i + 1], 20);
        n--;
    } else {
        if (n >= kMaxDoneKeys) {
            // Drop oldest key to make room.
            for (int i = 0; i + 1 < n; i++) memcpy(keys[i], keys[i + 1], 20);
            n--;
        }
        strncpy(keys[n], dueIso, 19);
        keys[n][19] = 0;
        n++;
    }
    return saveDoneKeys(base, kind, keys, n);
}

bool markOccurrenceDone(const char *base, Kind kind, const char *dueIso) {
    if (!sdOk || !base || !dueKeyLooksValid(dueIso)) return false;
    if (occurrenceIsDone(base, kind, dueIso)) return true;
    invalidateDoneCache();
    static char keys[kMaxDoneKeys][20];
    int n = loadDoneKeys(base, kind, keys, kMaxDoneKeys);
    if (n >= kMaxDoneKeys) {
        for (int i = 0; i + 1 < n; i++) memcpy(keys[i], keys[i + 1], 20);
        n--;
    }
    strncpy(keys[n], dueIso, 19);
    keys[n][19] = 0;
    n++;
    return saveDoneKeys(base, kind, keys, n);
}

bool indexRuleFirstOpenDue(const RruleIndex *r, const char *base, Kind kind, char *out,
                           size_t n, int maxDays) {
    if (!out || n < 11) return false;
    out[0] = 0;
    if (!r || !r->dtstart_ts) return false;
    (void)maxDays;

    char day[16] = "";
    formatTsDay((time_t)r->dtstart_ts, day);
    if (strlen(day) < 10) return false;

    // Jump to the day after the latest completed hit for this rule, then take
    // the next rrule hit. Avoids a multi-year day walk on every page build.
    // Use gDoneCacheKeys only — a local keys[128][20] (~2.5 KB) blew loopTask.
    int nk = 0;
    if (base && gDoneCacheN >= 0 && gDoneCacheKind == (uint8_t)kind &&
        !strcmp(gDoneCacheBase, base)) {
        nk = gDoneCacheN;
    } else {
        nk = loadDoneKeys(base, kind, gDoneCacheKeys, kMaxDoneKeys);
        strncpy(gDoneCacheBase, base ? base : "", sizeof(gDoneCacheBase) - 1);
        gDoneCacheBase[sizeof(gDoneCacheBase) - 1] = 0;
        gDoneCacheKind = (uint8_t)kind;
        gDoneCacheN = nk;
    }

    char latest[20] = "";
    uint16_t wantMin = (uint16_t)minuteOfRule(*r);
    for (int i = 0; i < nk; i++) {
        if (strlen(gDoneCacheKeys[i]) < 10) continue;
        char kd[12];
        memcpy(kd, gDoneCacheKeys[i], 10);
        kd[10] = 0;
        if (!ruleHits(*r, kd)) continue;
        char expect[20];
        formatDue(expect, sizeof(expect), kd, wantMin);
        if (strcmp(expect, gDoneCacheKeys[i]) != 0) continue;
        if (!latest[0] || strcmp(gDoneCacheKeys[i], latest) > 0) {
            strncpy(latest, gDoneCacheKeys[i], sizeof(latest) - 1);
            latest[sizeof(latest) - 1] = 0;
        }
    }
    if (latest[0]) {
        char next[16];
        if (shiftIsoDate(latest, 1, next, sizeof(next))) memcpy(day, next, 11);
    }

    // At most a few skips if the jump landed on an already-done hit.
    for (int guard = 0; guard < kMaxDoneKeys + 4; guard++) {
        char due[20] = "";
        if (!indexRuleNextDue(r, day, due, sizeof(due), 400)) return false;
        if (!occurrenceIsDone(base, kind, due)) {
            strncpy(out, due, n - 1);
            out[n - 1] = 0;
            return true;
        }
        char next[16];
        if (!shiftIsoDate(due, 1, next, sizeof(next))) return false;
        memcpy(day, next, 11);
    }
    return false;
}

uint16_t doneMaskOf(const char *base, Kind kind) {
    (void)base;
    (void)kind;
    return 0;
}

bool toggleAction(const char *base, Kind kind, int actionIndex) {
    (void)base;
    (void)kind;
    (void)actionIndex;
    return false;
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
