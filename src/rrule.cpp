#include "rrule.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

bool rruleDateToIso10(const char *token, char *out, size_t n) {
    if (!token || !out || n < 11) return false;
    // YYYY-MM-DD…
    if (strlen(token) >= 10 && token[4] == '-' && token[7] == '-') {
        memcpy(out, token, 10);
        out[10] = 0;
        return true;
    }
    // YYYYMMDD or YYYYMMDDTHHMMSSZ
    if (strlen(token) >= 8 && token[0] >= '0' && token[0] <= '9') {
        int y = (token[0] - '0') * 1000 + (token[1] - '0') * 100 + (token[2] - '0') * 10 +
                (token[3] - '0');
        int m = (token[4] - '0') * 10 + (token[5] - '0');
        int d = (token[6] - '0') * 10 + (token[7] - '0');
        if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) return false;
        snprintf(out, n, "%04d-%02d-%02d", y, m, d);
        return true;
    }
    return false;
}

static void appendCsv(char *dest, size_t destN, const char *token) {
    if (!dest || !token || !token[0]) return;
    size_t len = strlen(dest);
    size_t tlen = strlen(token);
    if (len + (len ? 1 : 0) + tlen + 1 > destN) return;
    if (len) dest[len++] = ',';
    memcpy(dest + len, token, tlen);
    dest[len + tlen] = 0;
}

static bool isByDayCode(const char *p) {
    static const char *kDays[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
    for (const char *d : kDays) {
        if (p[0] == d[0] && p[1] == d[1]) return true;
    }
    return false;
}

static bool csvHasToken(const char *csv, const char *tok) {
    if (!csv || !tok || !tok[0]) return false;
    size_t tlen = strlen(tok);
    const char *p = csv;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        if (!strncmp(p, tok, tlen) && (p[tlen] == 0 || p[tlen] == ',' || p[tlen] == ' '))
            return true;
        while (*p && *p != ',') p++;
    }
    return false;
}

bool rruleParseOne(const char *rrule, RruleParsed *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->hour = -1;
    out->minute = -1;
    if (!rrule || !rrule[0]) return false;

    // Working copy — RRULE strings are short.
    char buf[192];
    size_t n = strlen(rrule);
    if (n >= sizeof(buf)) return false;
    memcpy(buf, rrule, n + 1);
    for (size_t i = 0; i < n; i++) {
        if (buf[i] >= 'a' && buf[i] <= 'z') buf[i] = (char)(buf[i] - 32);
    }

    char *save = nullptr;
    for (char *part = strtok_r(buf, ";", &save); part; part = strtok_r(nullptr, ";", &save)) {
        char *eq = strchr(part, '=');
        if (!eq || eq == part) return false;
        *eq = 0;
        const char *key = part;
        const char *val = eq + 1;
        while (*key == ' ') key++;
        while (*val == ' ') val++;

        if (!strcmp(key, "FREQ")) {
            if (!strcmp(val, "DAILY"))
                snprintf(out->freq, sizeof(out->freq), "daily");
            else if (!strcmp(val, "WEEKLY"))
                snprintf(out->freq, sizeof(out->freq), "weekly");
            else if (!strcmp(val, "MONTHLY"))
                snprintf(out->freq, sizeof(out->freq), "monthly");
            else if (!strcmp(val, "YEARLY"))
                snprintf(out->freq, sizeof(out->freq), "yearly");
            else
                return false;
        } else if (!strcmp(key, "BYDAY")) {
            const char *p = val;
            while (*p) {
                while (*p == ',' || *p == ' ') p++;
                if (!*p) break;
                int nth = 0;
                if (*p == '+' || *p == '-' || (*p >= '0' && *p <= '9')) {
                    nth = atoi(p);
                    if (*p == '+' || *p == '-') p++;
                    while (*p >= '0' && *p <= '9') p++;
                    if (nth < -5 || nth > 5 || nth == 0) return false;
                }
                if (!isByDayCode(p)) return false;
                char code[8];
                if (nth)
                    snprintf(code, sizeof(code), "%d%c%c", nth, p[0], p[1]);
                else
                    snprintf(code, sizeof(code), "%c%c", p[0], p[1]);
                if (!csvHasToken(out->byDay, code))
                    appendCsv(out->byDay, sizeof(out->byDay), code);
                p += 2;
            }
        } else if (!strcmp(key, "BYMONTHDAY")) {
            const char *p = val;
            while (*p) {
                while (*p == ',' || *p == ' ') p++;
                if (!*p) break;
                int sign = 1;
                if (*p == '+') p++;
                else if (*p == '-') {
                    sign = -1;
                    p++;
                }
                int d = atoi(p) * sign;
                if (d < -31 || d > 31 || d == 0) return false;
                char num[8];
                snprintf(num, sizeof(num), "%d", d);
                if (!csvHasToken(out->monthdays, num))
                    appendCsv(out->monthdays, sizeof(out->monthdays), num);
                while (*p >= '0' && *p <= '9') p++;
            }
        } else if (!strcmp(key, "BYMONTH")) {
            // One month per rrule for yearly multi-date. Comma list → reject in v1
            // unless single value (keep simple).
            if (strchr(val, ',')) return false;
            int m = atoi(val);
            if (m < 1 || m > 12) return false;
            out->month = m;
        } else if (!strcmp(key, "UNTIL")) {
            if (!rruleDateToIso10(val, out->until, sizeof(out->until))) return false;
        } else if (!strcmp(key, "INTERVAL")) {
            int v = atoi(val);
            if (v < 1 || v > 366) return false;
            out->interval = v;
        } else if (!strcmp(key, "BYSETPOS")) {
            if (strchr(val, ',')) return false;
            int v = atoi(val);
            if (v < -31 || v > 31 || v == 0) return false;
            out->bysetpos = v;
        } else if (!strcmp(key, "WKST")) {
            // Ignore WKST=MO default; other values still ok to ignore for our expand.
            continue;
        } else if (!strcmp(key, "BYHOUR")) {
            if (strchr(val, ',')) return false;
            int h = atoi(val);
            if (h < 0 || h > 23) return false;
            out->hour = h;
        } else if (!strcmp(key, "BYMINUTE")) {
            if (strchr(val, ',')) return false;
            int mi = atoi(val);
            if (mi < 0 || mi > 59) return false;
            out->minute = mi;
        } else if (!strcmp(key, "COUNT")) {
            if (strchr(val, ',')) return false;
            int c = atoi(val);
            if (c < 1 || c > 366) return false;
            out->count = c;
        } else {
            // COUNT, BYSETPOS, BYHOUR lists, … → unsupported
            return false;
        }
    }
    if (out->hour >= 0 && out->minute < 0) out->minute = 0;
    if (out->minute >= 0 && out->hour < 0) return false;
    if (!out->interval) out->interval = 1;

    if (!out->freq[0]) return false;
    if (!strcmp(out->freq, "daily")) {
        // times come from meta.times
    } else if (!strcmp(out->freq, "weekly")) {
        if (!out->byDay[0]) return false;
    } else if (!strcmp(out->freq, "monthly")) {
        if (!out->monthdays[0] && !out->byDay[0]) return false;
    } else if (!strcmp(out->freq, "yearly")) {
        if (out->month >= 1 && out->monthdays[0]) {
            out->monthday = atoi(out->monthdays);
            if (out->monthday < -31 || out->monthday == 0 || out->monthday > 31) return false;
        } else if (!(out->month >= 1 && out->byDay[0])) {
            return false;
        }
    } else {
        return false;
    }
    out->ok = true;
    return true;
}
