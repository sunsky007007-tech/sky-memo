#include "net.h"
#include "clock.h"
#include "config.h"
#include "store.h"
#include "ui.h"
#include "wifistore.h"
#include <Arduino.h>
#include <Preferences.h>
#include <SD_MMC.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_random.h>
#include <esp_mac.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <time.h>

static WebServer server(80);
static void invalidateRootCache();  // defined alongside the root page cache below
static Preferences prefs;
static bool portal = false;
static bool running = false;
static char statusLine[48] = "Wi-Fi off";
static String savedSsid;
static String savedPass;

// ---------------------------------------------------------------- access token
//
// Every page and every action requires a token.
//
// Without one the device is open to anyone on the same network: a browser pointed
// at its address lists every recording, plays them, downloads them, and can delete
// them or replace the API key through a plain URL. On a home LAN that is a mild
// concern; on a shared or public network it means the notes are not private at all.
//
// The token is generated once, stored in NVS, and shown both on the serial console
// and on the Settings screen. It travels in the query string on the first visit and
// is then kept in a cookie so normal browsing needs nothing special.
//
// Cookie rather than header auth because the page is used from a phone browser: an
// HTTP Basic prompt on every reload is worse than one hidden cookie. The token is
// still required for any state-changing request, so a cookie alone cannot be
// borrowed by a link from another site -- the actions verify it, not just the page.
static char accessToken[17] = "";   // 8 random bytes as hex, plus NUL

static void generateToken() {
    uint8_t raw[8];
    // esp_random() is a hardware RNG seeded from RF noise; adequate here because the
    // token only has to be unguessable to someone on the same LAN, not to a nation
    // state, and it can be rotated by clearing it.
    esp_fill_random(raw, sizeof(raw));
    for (int i = 0; i < 8; i++) {
        snprintf(accessToken + i * 2, 3, "%02x", raw[i]);
    }
}

// Loads the token, creating one on first use.
static void tokenBegin() {
    prefs.begin("fieldnote", false);
    String t = prefs.getString("token", "");
    if (t.length() == 16) {
        strncpy(accessToken, t.c_str(), sizeof(accessToken) - 1);
        accessToken[sizeof(accessToken) - 1] = 0;
    } else {
        generateToken();
        prefs.putString("token", accessToken);
        // The token is shown on the device's Settings screen; do not echo it
        // into a serial log that is routinely captured and shared.
        Serial.println("[web] access token created; read it from the Settings screen");
    }
    prefs.end();
}

const char *netAccessToken() { return accessToken; }

// True when at least one slot holds a network.
bool netAnyProfileSaved() {
    for (int i = 0; i < kMaxWifiProfiles; i++) {
        WifiProfile tmp;
        if (wifiGetProfile(i, &tmp)) return true;
    }
    return false;
}

// Issues a new token. Any browser holding the old one has to be given the new URL,
// which is the point: this is the "someone else has seen my page" button.
void netRotateToken() {
    generateToken();
    prefs.begin("fieldnote", false);
    prefs.putString("token", accessToken);
    prefs.end();
    // Never print the token: serial logs are often captured, and the token is
    // the only thing standing between a LAN neighbour and every recording.
    Serial.println("[web] access token rotated (see Settings screen)");
    invalidateRootCache();  // the cached page still embeds the old token
}

// True when the request carries the token, either as ?t= or as the cookie.
static bool tokenOk() {
    if (!accessToken[0]) return false;     // never fail open: tokenBegin() runs in startServer()
    if (server.hasArg("t") && server.arg("t") == accessToken) return true;
    // Cookie requires "Cookie" to be registered with collectHeaders() in
    // startServer(); without that this branch never matches and every reload after
    // the first returns 401.
    if (server.hasHeader("Cookie")) {
        String c = server.header("Cookie");
        int at = c.indexOf("t=");
        if (at >= 0) {
            String v = c.substring(at + 2);
            int semi = v.indexOf(';');
            if (semi >= 0) v = v.substring(0, semi);
            if (v == accessToken) return true;
        }
    }
    return false;
}

// Sends the "wrong token" response. Deliberately plain: it must not leak whether the
// token was close, and it must not render any note data.
static void denyAccess() {
    server.sendHeader("Cache-Control", "no-store");
    server.send(401, "text/plain",
                "Access token required.\n"
                "Open the address shown on the device screen, including ?t=...\n");
}

// True when the request looks like it came from the page itself.
//
// The state-changing routes are plain GET links, which is convenient on the device
// but means any cross-site request could trigger them: an <img src="/forget?f=...">
// on some other page, or a prefetcher following a link. Browsers send Sec-Fetch-Site
// on modern requests, so a cross-site value is rejected outright. Requests without
// the header (older browsers, curl) are allowed, because the token is still required
// and a same-site cookie is not sent cross-site anyway.
static bool sameSiteRequest() {
    if (server.hasHeader("Sec-Fetch-Site")) {
        String v = server.header("Sec-Fetch-Site");
        return v == "same-origin" || v == "none";
    }
    // Older clients and curl send no Fetch Metadata. Do not simply trust them:
    // check Origin/Referer so a link from another site cannot ride along with
    // the cookie. A bare direct request with neither header is still allowed.
    String mine = String("http://") + server.hostHeader();
    if (server.hasHeader("Origin")) return server.header("Origin") == mine;
    if (server.hasHeader("Referer")) return server.header("Referer").startsWith(mine + "/");
    return true;
}

// Set while a console scan owns the radio, so netLoop does not start a connect
// in the middle of it.
static volatile bool scanning = false;

// A switch to another saved network is in flight. `fallbackProfile` is the slot
// to return to if it does not come up: picking an out-of-range network should
// not strand the device offline.
static bool switchPending = false;
static int fallbackProfile = -1;
static uint32_t fallbackAt = 0;

// How long to wait for a manual switch before giving up and going back.
static const uint32_t kSwitchTimeoutMs = 25000;

// True when the station is associated *and* holds a usable address. Defined
// near the bottom with netOnline(); declared here because netLoop() and the
// portal code need it before that point.
static bool linkUp();

// Defined further down; netConnectAny() walks the probe results and needs it here.
bool netConnectSlot(int slot);
int netProbeAll(int *slots, int maxSlots);
// Applies a diagnostic MAC override before the station interface is created.
static void applyMacOverride();

// Defined with the MAC diagnostics further down; the event handler needs to count
// authentication rejections as they arrive.
static void noteAuthReject(const char *ssid);
static void clearAuthRejects();

// Access point lifetime bookkeeping. `portalUsedAt` is refreshed whenever a page
// is served; `portalConnectedAt` marks when the station came up so the AP can be
// retired shortly afterwards.
static uint32_t portalUsedAt = 0;
static uint32_t portalConnectedAt = 0;

// How long the setup AP stays up with no requests. Long enough to walk through
// the page, short enough that a forgotten hotspot does not flatten the battery.
static const uint32_t kPortalIdleMs = 5UL * 60UL * 1000UL;

// Called from each handler so any page view counts as activity.
static void portalTouch() {
    portalUsedAt = millis();
    // A web request is proof that somebody is using the device, so it must also
    // postpone the idle sleep. Without this the device could go to sleep in the
    // middle of a browsing session, because the sleep timer only watched keys.
    noteUse();
}

// Last disconnect reason reported by the driver. Reason 15 (4WAY_HANDSHAKE_
// TIMEOUT) means the password was rejected; 201 (NO_AP_FOUND) means the SSID
// is not in range; 8 (ASSOC_LEAVE) is a normal local disconnect. Without this
// the log only shows "disconnected" and the cause has to be guessed.
static volatile uint8_t lastReason = 0;
static volatile int reasonCount = 0;

// Set by the event handler when the link state changes, so the UI can repaint
// without net.cpp needing to know about the display. Cleared by the caller.
static volatile bool linkChanged = false;

// Set when the station dropped, so netLoop retries soon instead of waiting out
// the full retry interval. Consumed by netLoop.
static volatile bool linkDropped = false;

static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info);

// WiFi.onEvent appends: each call adds another callback, so registering in
// several code paths made every event fire four times. That inflated the
// disconnect counter and meant any future per-event work would run repeatedly.
// This wrapper registers exactly once.
static bool eventHookInstalled = false;
static void ensureWifiEvents() {
    if (eventHookInstalled) return;
    WiFi.onEvent(onWifiEvent);
    eventHookInstalled = true;
}

void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        lastReason = info.wifi_sta_disconnected.reason;
        reasonCount++;
        linkChanged = true;
        linkDropped = true;
        Serial.printf("[wifi] disconnected, reason=%u\n", (unsigned)lastReason);
        // Same three codes netConnectSlot() treats as "credentials refused". Counted
        // here as well so the count covers attempts on every path, not just that one.
        if (lastReason == 2 || lastReason == 14 || lastReason == 15) {
            noteAuthReject(savedSsid.c_str());
        }
    } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        linkChanged = true;
        clearAuthRejects();
        Serial.printf("[wifi] got ip %s\n", WiFi.localIP().toString().c_str());
    } else if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
        Serial.println("[wifi] associated");
    }
}

// True once per link change. Returning true consumes the flag.
bool netTakeLinkChanged() {
    if (!linkChanged) return false;
    linkChanged = false;
    return true;
}

// ---------------------------------------------------------------- web UI

// Escapes text for HTML body content.
static String esc(const char *s) {
    String out;
    if (!s) return out;
    out.reserve(strlen(s) + 8);
    for (const char *p = s; *p; p++) {
        switch (*p) {
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out += *p;
        }
    }
    return out;
}

// Days from today to an ISO date (YYYY-MM-DD). Negative means the date has
// passed. Uses a civil-calendar day count so month and year boundaries are
// handled without special cases.
static long daysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097L + (long)doe - 719468L;
}

static long dayIndex(const char *isoDate) {
    if (!isoDate || strlen(isoDate) < 10) return 0;
    int y = atoi(String(isoDate).substring(0, 4).c_str());
    int m = atoi(String(isoDate).substring(5, 7).c_str());
    int d = atoi(String(isoDate).substring(8, 10).c_str());
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
    return daysFromCivil(y, m, d);
}

// Human label for how far away a due date is. Only near dates get a word; the
// absolute date is always shown beside it, so nothing is lost.
static const char *relativeDayLabel(const char *isoDate, int *daysOut) {
    char today[16] = "";
    clockDateIso(today, sizeof(today));
    long diff = dayIndex(isoDate) - dayIndex(today);
    if (daysOut) *daysOut = (int)diff;
    switch (diff) {
    case 0: return "Today";
    case 1: return "Tomorrow";
    case -1: return "Yesterday";
    default: return "";
    }
}

// "2026-11-15" -> "15 Nov 2026". `withTime` appends "HH:MM" when present.
static String prettyDateTime(const char *iso, bool withTime) {
    String c = iso ? iso : "";
    if (c.length() < 10) return "";
    String date = c.substring(0, 10);
    static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int mo = date.substring(5, 7).toInt();
    String out = String(date.substring(8, 10).toInt()) + " " +
                 (mo >= 1 && mo <= 12 ? mon[mo - 1] : "") + " " + date.substring(0, 4);
    if (withTime && c.length() >= 16) out += ", " + c.substring(11, 16);
    return out;
}

// A microphone glyph, drawn as CSS so no font or icon dependency is needed.
static const char *kMicIcon =
    "<svg viewBox='0 0 24 24' width='11' height='11' fill='none' stroke='currentColor' "
    "stroke-width='2.2' stroke-linecap='round'><rect x='9' y='3' width='6' height='11' "
    "rx='3'/><path d='M5 11a7 7 0 0 0 14 0M12 18v3'/></svg>";

// A calendar glyph, same approach.
static const char *kCalIcon =
    "<svg viewBox='0 0 24 24' width='12' height='12' fill='none' stroke='currentColor' "
    "stroke-width='2.2' stroke-linecap='round'><rect x='3' y='5' width='18' height='16' "
    "rx='2'/><path d='M3 10h18M8 3v4M16 3v4'/></svg>";

// Tickable title for one occurrence: prefer a task title that mentions the
// same clock, else "HH:MM · note title".
static String tickLabelForOccurrence(const MemoItem *m, const char *iso) {
    const char *fallback = (m && m->title[0]) ? m->title : (m ? m->file : "");
    String tim;
    if (iso && strlen(iso) >= 16) tim = String(iso).substring(11, 16);
    if (tim.length() && m && m->taskTitles[0]) {
        String a = m->taskTitles;
        int start = 0;
        while (start <= (int)a.length()) {
            int nl = a.indexOf('\n', start);
            if (nl < 0) nl = a.length();
            String one = a.substring(start, nl);
            one.trim();
            if (one.length() && one.indexOf(tim) >= 0) return one;
            if (one.length() && tim[0] == '0' && one.indexOf(tim.substring(1)) >= 0)
                return one;
            start = nl + 1;
        }
    }
    if (tim.length()) {
        String out = tim;
        out += " · ";
        out += fallback;
        return out;
    }
    return String(fallback);
}

static void appendOccurrenceRow(String &out, const MemoItem *m, int idx, bool done,
                                const char *iso, const char *view,
                                const char *labelOverride = nullptr,
                                const char *metaOverride = nullptr,
                                bool seriesAdvance = false, int ruleIdx = 0,
                                bool tickable = true, bool ended = false) {
    if (!m || !iso || !iso[0]) return;
    (void)idx;
    // Keyed by occurrence due (rrule instance), not by a 16-slot bit index.
    String tick = String("/tick?f=") + m->file + "&k=calendar&d=" + String(iso) +
                  "&v=" + view;
    if (seriesAdvance) {
        tick += "&series=1&ri=";
        tick += String(ruleIdx);
    }
    String label = (labelOverride && labelOverride[0])
                       ? String(labelOverride)
                       : tickLabelForOccurrence(m, iso);
    bool recurring = metaOverride && metaOverride[0];
    // Series rows on Tasks stay Open visually; click advances the next due.
    if (seriesAdvance) done = false;
    if (ended) done = true;
    out += "<div class='task-row";
    if (done) out += " is-done";
    if (recurring || seriesAdvance || ended) out += " is-repeat";
    out += "' data-done='";
    out += done ? "1" : "0";
    out += "' data-mask='";
    out += done ? "1" : "0";
    if (seriesAdvance) out += "' data-series='1";
    if (ended) out += "' data-ended='1";
    out += "' data-ticks=\"";
    if (tickable) out += tick;
    out += "\">";
    if (tickable) {
        out += "<a class='check";
        if (done) out += " on";
        out += "' href=\"";
        out += tick;
        out += "\" aria-label=toggle></a>";
    } else {
        out += "<span class='check on' aria-hidden=true></span>";
    }
    out += "<div class=body><div class=t>";
    out += esc(label.c_str());
    out += "</div><div class=m>";
    if (recurring || seriesAdvance || ended) {
        out += "<span class=repeat>";
        out += esc(metaOverride && metaOverride[0] ? metaOverride : "");
        out += "</span>";
        out += " · <span class=next-due>";
        String pretty = prettyDateTime(iso, true);
        out += esc(pretty.length() ? pretty.c_str() : iso);
        out += "</span> · ";
    } else if (iso && iso[0]) {
        String pretty = prettyDateTime(iso, true);
        out += esc(pretty.length() ? pretty.c_str() : iso);
        out += " · ";
    }
    out += "Memory #";
    out += esc(m->file);
    out += "</div></div>";
    if (ended) out += "<span class=tag-done>Ended</span>";
    else if (done) out += "<span class=tag-done>Done</span>";
    else out += "<span class=tag-open>Open</span>";
    out += "</div>";
}

// Today / Tasks list order: Open first, then by due ascending. Date-only dues
// sort after timed ones on the same day; missing due goes last.
static constexpr int kMaxOccRows = 96;
struct OccRow {
    char file[24];
    char due[20];
    char label[160];
    char meta[96];  // period badge for recurring; empty → pretty due
    uint8_t idx;
    uint8_t done;
    uint8_t series;  // Tasks advance-on-click recurring row
    uint8_t ended;   // exhausted series → 已完成 tab, not tickable
    uint8_t ruleIdx;
    uint16_t seq;
};
// Shared scratch: Tasks emit finishes before Today collects.
static OccRow gOccRows[kMaxOccRows];
static OccRow gOccRowsDone[kMaxOccRows];

static void dueSortKey(const char *iso, char *out, size_t n) {
    if (!out || n < 2) return;
    if (!iso || !iso[0]) {
        snprintf(out, n, "\x7f");
        return;
    }
    size_t len = strlen(iso);
    if (len >= 16) {
        // YYYY-MM-DDTHH:MM
        snprintf(out, n, "%.16s", iso);
        return;
    }
    if (len >= 10) {
        // Date-only → after any HH:MM that day.
        snprintf(out, n, "%.10sT99:99", iso);
        return;
    }
    snprintf(out, n, "\x7f");
}

static int cmpOccRow(const void *a, const void *b) {
    const OccRow *x = (const OccRow *)a;
    const OccRow *y = (const OccRow *)b;
    if (x->done != y->done) return (int)x->done - (int)y->done;
    char kx[24], ky[24];
    dueSortKey(x->due, kx, sizeof(kx));
    dueSortKey(y->due, ky, sizeof(ky));
    int c = strcmp(kx, ky);
    if (c) return c;
    return (int)x->seq - (int)y->seq;
}

static bool pushOccRow(OccRow *rows, int *n, int maxN, const MemoItem *m, int idx,
                       bool done, const char *iso, const char *labelOverride,
                       const char *metaOverride = nullptr, bool seriesAdvance = false,
                       int ruleIdx = 0, bool ended = false) {
    if (!rows || !n || *n >= maxN || !m || !m->file[0]) return false;
    OccRow &r = rows[*n];
    memset(&r, 0, sizeof(r));
    strncpy(r.file, m->file, sizeof(r.file) - 1);
    if (iso && iso[0]) strncpy(r.due, iso, sizeof(r.due) - 1);
    if (labelOverride && labelOverride[0]) {
        strncpy(r.label, labelOverride, sizeof(r.label) - 1);
    } else {
        String lab = tickLabelForOccurrence(m, iso);
        strncpy(r.label, lab.c_str(), sizeof(r.label) - 1);
    }
    if (metaOverride && metaOverride[0])
        strncpy(r.meta, metaOverride, sizeof(r.meta) - 1);
    r.idx = (uint8_t)idx;
    r.done = (ended || (!seriesAdvance && done)) ? 1 : 0;
    r.series = seriesAdvance ? 1 : 0;
    r.ended = ended ? 1 : 0;
    r.ruleIdx = (uint8_t)ruleIdx;
    r.seq = (uint16_t)(*n);
    (*n)++;
    return true;
}

static void emitOccRows(String &out, OccRow *rows, int n, const char *view) {
    if (!rows || n <= 0) return;
    qsort(rows, (size_t)n, sizeof(OccRow), cmpOccRow);
    // Static: MemoItem is ~1.6 KB; stack copy blew loopTask canary.
    static MemoItem stub;
    for (int i = 0; i < n; i++) {
        memset(&stub, 0, sizeof(stub));
        strncpy(stub.file, rows[i].file, sizeof(stub.file) - 1);
        bool ended = rows[i].ended != 0;
        appendOccurrenceRow(out, &stub, rows[i].idx, rows[i].done != 0, rows[i].due,
                            view, rows[i].label, rows[i].meta, rows[i].series != 0,
                            rows[i].ruleIdx, !ended /* tickable */, ended);
    }
}


static void appendRuleClock(char *out, size_t n, const RruleIndex *r) {
    if (!out || !r || n < 2) return;
    size_t len = strlen(out);
    if (r->hour >= 0 && r->minute >= 0) {
        if (len + 7 < n) snprintf(out + len, n - len, " %02d:%02d", r->hour, r->minute);
        return;
    }
    if (!r->fuzzy_period) return;
    const char *fz = "";
    switch (r->fuzzy_period) {
        case 1: fz = "早上"; break;
        case 2: fz = "中午"; break;
        case 3: fz = "下午"; break;
        case 4: fz = "晚上"; break;
        case 5: fz = "夜里"; break;
    }
    if (!fz[0]) return;
    if (len + strlen(fz) + 2 < n) {
        out[len++] = ' ';
        strncpy(out + len, fz, n - len - 1);
    }
}

// Finite COUNT/UNTIL → date span or "共N次", not open-ended 每天/每周.
// calendar020 is DAILY;COUNT=5 for one work week — must not look perpetual.
static bool formatFiniteSeriesMeta(const RruleIndex *r, char *out, size_t n,
                                   int startMon, int startMday) {
    if (!r || !out || n < 8) return false;
    int endMon = 0, endMday = 0;
    if (r->until_ts) {
        struct tm te;
        time_t ts = (time_t)r->until_ts;
        if (localtime_r(&ts, &te)) {
            endMon = te.tm_mon + 1;
            endMday = te.tm_mday;
        }
    } else if (r->count > 0 && r->dtstart_ts) {
        int stepDays = 1;
        if (r->freq == 1) stepDays = r->interval ? (int)r->interval : 1;
        else if (r->freq == 2) stepDays = 7 * (r->interval ? (int)r->interval : 1);
        else
            return false;  // monthly/yearly span needs calendar math; use 共N次
        if (r->freq == 1 || r->freq == 2) {
            time_t endTs =
                (time_t)r->dtstart_ts + (time_t)(r->count - 1) * stepDays * 86400;
            struct tm te;
            if (localtime_r(&endTs, &te)) {
                endMon = te.tm_mon + 1;
                endMday = te.tm_mday;
            }
        }
    } else {
        return false;
    }
    if (startMon >= 1 && startMday >= 1 && endMon >= 1 && endMday >= 1) {
        if (startMon == endMon && startMday == endMday)
            snprintf(out, n, "%d/%d", startMon, startMday);
        else
            snprintf(out, n, "%d/%d–%d/%d", startMon, startMday, endMon, endMday);
        appendRuleClock(out, n, r);
        return true;
    }
    if (r->count > 0) {
        snprintf(out, n, "共%u次", (unsigned)r->count);
        appendRuleClock(out, n, r);
        return true;
    }
    return false;
}

// Series subtitle for Tasks. Yearly/monthly use the anniversary pattern
// (每年 5月30日), not the shared task dtstart — one note can hold 5/30 and
// 9/30 with the same dtstart, which used to paint both rows as 5月30日.
static void ruleSeriesMeta(const RruleIndex *r, char *out, size_t n) {
    if (!out || n < 8) return;
    out[0] = 0;
    if (!r) return;
    char startDay[12] = "";
    int startMon = 0, startMday = 0;
    if (r->dtstart_ts) {
        struct tm t;
        time_t ts = (time_t)r->dtstart_ts;
        if (localtime_r(&ts, &t)) {
            snprintf(startDay, sizeof(startDay), "%04d-%02d-%02d", t.tm_year + 1900,
                     t.tm_mon + 1, t.tm_mday);
            startMon = t.tm_mon + 1;
            startMday = t.tm_mday;
        }
    }
    int month = r->bymonth ? (int)r->bymonth : startMon;
    int mday = r->bymonthday ? (int)r->bymonthday : startMday;
    (void)startDay;

    // Short bounded runs (下周每天打卡 COUNT=5): show the span, not 每天.
    if ((r->count > 0 || r->until_ts) && formatFiniteSeriesMeta(r, out, n, startMon, startMday))
        return;

    if (r->freq == 4) {
        if (month >= 1 && mday >= 1) {
            if (r->interval > 1)
                snprintf(out, n, "每%u年 %d月%d日", (unsigned)r->interval, month, mday);
            else
                snprintf(out, n, "每年 %d月%d日", month, mday);
        } else {
            strncpy(out, r->interval > 1 ? "每多年" : "每年", n - 1);
        }
        appendRuleClock(out, n, r);
        return;
    }
    if (r->freq == 3) {
        if (r->count > 0) {
            snprintf(out, n, "共%u次", (unsigned)r->count);
            appendRuleClock(out, n, r);
            return;
        }
        if (mday >= 1) {
            if (r->interval > 1)
                snprintf(out, n, "每%u月 %d日", (unsigned)r->interval, mday);
            else
                snprintf(out, n, "每月 %d日", mday);
        } else {
            strncpy(out, r->interval > 1 ? "每多月" : "每月", n - 1);
        }
        appendRuleClock(out, n, r);
        return;
    }
    if (r->freq == 2) {
        static const char *kDays[] = {"日", "一", "二", "三", "四", "五", "六"};
        char days[48] = "";
        size_t dlen = 0;
        for (int d = 0; d < 7; d++) {
            if (!(r->byday_mask & (1u << d))) continue;
            if (dlen && dlen + 3 < sizeof(days)) {
                days[dlen++] = (char)0xE3;
                days[dlen++] = (char)0x80;
                days[dlen++] = (char)0x81;  // UTF-8 、
                days[dlen] = 0;
            }
            size_t one = strlen(kDays[d]);
            if (dlen + one + 1 >= sizeof(days)) break;
            memcpy(days + dlen, kDays[d], one);
            dlen += one;
            days[dlen] = 0;
        }
        if (days[0]) {
            if (r->interval > 1)
                snprintf(out, n, "每%u周周%s", (unsigned)r->interval, days);
            else
                snprintf(out, n, "每周%s", days);
        } else if (r->interval > 1) {
            snprintf(out, n, "每%u周", (unsigned)r->interval);
        } else {
            strncpy(out, "每周", n - 1);
        }
        appendRuleClock(out, n, r);
        return;
    }
    if (r->freq == 1) {
        if (r->interval > 1)
            snprintf(out, n, "每%u天", (unsigned)r->interval);
        else
            strncpy(out, "每天", n - 1);
        appendRuleClock(out, n, r);
        return;
    }
}

static void ruleTaskLabel(const MemoItem *m, const RruleIndex *r, char *out, size_t n) {
    if (!out || n < 2) return;
    out[0] = 0;
    if (m && r && memoTaskTitleAt(m, (int)r->task_idx, out, n) && out[0]) return;
    if (m && m->title[0]) {
        strncpy(out, m->title, n - 1);
        out[n - 1] = 0;
        return;
    }
    if (m && m->file[0]) {
        strncpy(out, m->file, n - 1);
        out[n - 1] = 0;
    }
}

// Split a newline-joined meta field into <li> rows (actions / remember).
static void appendPlainList(String &html, const char *raw, const char *ulClass) {
    if (!raw || !raw[0]) return;
    html += "<ul class=\"";
    html += ulClass;
    html += "\">";
    String t = raw;
    int start = 0;
    while (start <= (int)t.length()) {
        int nl = t.indexOf('\n', start);
        if (nl < 0) nl = t.length();
        String one = t.substring(start, nl);
        one.trim();
        if (one.length()) {
            html += "<li>";
            html += esc(one.c_str());
            html += "</li>";
        }
        start = nl + 1;
    }
    html += "</ul>";
}

// WAV length + optional file mtime (fallback when meta.json has no created).
static int wavDurationSec(Kind kind, const char *stem, char *recordedOut = nullptr,
                          size_t recordedLen = 0) {
    if (recordedOut && recordedLen) recordedOut[0] = 0;
    if (!stem || !stem[0]) return 0;
    char path[80];
    notePath(path, sizeof(path), kind, stem, ".wav");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    if (recordedOut && recordedLen > 16) {
        time_t stamped = f.getLastWrite();
        if (stamped > 100000) {
            struct tm tm;
            if (localtime_r(&stamped, &tm)) {
                snprintf(recordedOut, recordedLen, "%04d-%02d-%02dT%02d:%02d",
                         tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                         tm.tm_min);
            }
        }
    }
    uint8_t h[12];
    if (f.read(h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        f.close();
        return 0;
    }
    uint32_t rate = 0, dataBytes = 0;
    uint16_t channels = 0, bits = 0;
    for (int guard = 0; guard < 16; guard++) {
        uint8_t ck[8];
        if (f.read(ck, 8) != 8) break;
        uint32_t size = (uint32_t)ck[4] | ((uint32_t)ck[5] << 8) |
                        ((uint32_t)ck[6] << 16) | ((uint32_t)ck[7] << 24);
        uint32_t body = f.position();
        if (!memcmp(ck, "fmt ", 4)) {
            uint8_t fmt[16];
            if (f.read(fmt, 16) != 16) break;
            channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
            rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                   ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
            f.seek(body + size + (size & 1));
        } else if (!memcmp(ck, "data", 4)) {
            uint32_t real = (uint32_t)(f.size() > body ? f.size() - body : 0);
            dataBytes = (size == 0xFFFFFFFFu || size > real) ? real : size;
            break;
        } else {
            f.seek(body + size + (size & 1));
        }
    }
    f.close();
    if (!rate || !channels || !bits || !dataBytes) return 0;
    uint32_t bps = rate * channels * (bits / 8);
    if (!bps) return 0;
    return (int)(dataBytes / bps);
}

static String fmtMmSs(int sec) {
    if (sec < 0) sec = 0;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d:%02d", sec / 60, sec % 60);
    return String(buf);
}

// One card from meta.json fields: title, kind, due, summary, topics,
// taskTitles, facts, created. Recurring Schedule uses catalog rrules.
static void appendCard(String &html, const MemoItem *m, Kind kind, bool recurring,
                       const IndexNote *cat = nullptr) {
    html += "<article class=card data-kind=\"";
    html += kindKey(kind);
    html += "\" data-file=\"";
    html += esc(m->file);
    html += "\" data-forget=\"/forget?f=";
    html += String(m->file) + "&k=" + kindKey(kind) + "&v=memories";
    html += "\"><div class=row><label class=mem-pick><input type=checkbox data-mem-pick></label>";
    html += "<span class=id>#";
    char num[8];
    snprintf(num, sizeof(num), "%03d", serialOf(m->file));
    html += num;
    html += " · ";
    html += kindKey(kind);
    html += F("</span></div>");

    html += "<h3>" + esc(m->title) + "</h3>";

    // Recording time lives once, above the audio player (.rec). Do not also
    // print created under the title — that duplicated the same stamp.
    if (!m->created[0] && m->due[0]) {
        html += "<div class=when>Due ";
        html += prettyDateTime(m->due, true);
        html += F("</div>");
    }

    // Recurring notes already explain themselves in Schedule below. Do not also
    // print the expanded dues window ("16 times · first → last") — that was the
    // old tick-list range, not something the user said.
    if (recurring) {
        char today[16] = "";
        clockDateIso(today, sizeof(today));
        bool activeToday = today[0] && memoActiveOnDate(m, today);
        if (activeToday) {
            html += F("<div class='due soon'>");
            html += kCalIcon;
            html += F("<b>Today</b></div>");
        }
    } else if (m->due[0]) {
        int daysOut = 0;
        const char *rel = relativeDayLabel(m->due, &daysOut);
        html += "<div class='due";
        if (daysOut == 0) html += " soon";
        else if (daysOut < 0) html += " overdue";
        html += "'>";
        html += kCalIcon;
        if (rel[0]) {
            html += "<b>";
            html += rel;
            html += F("</b><span class=sep>&middot;</span>");
        }
        html += "<span>" + prettyDateTime(m->due, true) + "</span>";
        html += F("</div>");
    } else if (m->someday) {
        html += F("<div class='due someday'>");
        html += kCalIcon;
        html += F("<span>Someday</span></div>");
    }

    if (m->summary[0]) {
        html += "<p class=summary>" + esc(m->summary) + "</p>";
    }
    if (m->topics[0]) {
        html += F("<div class=topics>");
        String t = m->topics;
        int start = 0;
        while (start < (int)t.length()) {
            int comma = t.indexOf(',', start);
            if (comma < 0) comma = t.length();
            String one = t.substring(start, comma);
            one.trim();
            if (one.length()) html += "<span class=pill>" + esc(one.c_str()) + "</span>";
            start = comma + 1;
        }
        html += F("</div>");
    }

    // remember / facts: durable statements from meta.json (key "facts", alias "remember")
    if (m->facts[0]) {
        html += F("<div class=block><div class=label>Remember</div>");
        appendPlainList(html, m->facts, "facts");
        html += F("</div>");
    }

    // Schedule (recurring series) and Tasks (one-shots / todos) can both appear
    // on the same card when a note mixes WEEKLY + a single dated task.
    int seriesN = 0;
    if (cat) {
        for (int ri = 0; ri < cat->nRules; ri++) {
            const RruleIndex *rr = indexRuleAt(cat, ri);
            if (rr && rr->freq != 0) seriesN++;
        }
    }
    if (seriesN > 0) {
        html += F("<div class=block><div class=label>Schedule</div><ul class=action-list>");
        for (int ri = 0; ri < cat->nRules; ri++) {
            const RruleIndex *rr = indexRuleAt(cat, ri);
            if (!rr || rr->freq == 0) continue;
            char meta[96] = "";
            ruleSeriesMeta(rr, meta, sizeof(meta));
            char label[160] = "";
            ruleTaskLabel(m, rr, label, sizeof(label));
            html += "<li>";
            if (meta[0]) {
                html += "<span class=repeat>";
                html += esc(meta);
                html += "</span>";
                if (label[0]) html += "<span class=sep>&middot;</span>";
            }
            if (label[0]) html += esc(label);
            html += "</li>";
        }
        html += F("</ul></div>");
    }

    int shotN = 0;
    if (cat) {
        for (int ri = 0; ri < cat->nRules; ri++) {
            const RruleIndex *rr = indexRuleAt(cat, ri);
            if (rr && rr->freq == 0) shotN++;
        }
    }
    // Tasks: oneshot catalog rules; or title fallback when there are no rules
    // at all. Skip when only recurring series exist — those belong in Schedule
    // (do not re-list the same taskTitles underneath).
    if (shotN > 0 || (seriesN == 0 && m->taskTitles[0])) {
        html += F("<div class=block><div class=label>");
        html += (kind == Kind::Todo) ? F("Todo") : F("Tasks");
        html += F("</div><ul class=action-list>");
        int emitted = 0;
        if (cat) {
            for (int ri = 0; ri < cat->nRules; ri++) {
                const RruleIndex *rr = indexRuleAt(cat, ri);
                if (!rr || rr->freq != 0) continue;
                char dueOne[24] = "";
                if (rr->dtstart_ts) {
                    time_t ts = (time_t)rr->dtstart_ts;
                    struct tm t;
                    localtime_r(&ts, &t);
                    if (rr->hour >= 0 && rr->minute >= 0)
                        snprintf(dueOne, sizeof(dueOne), "%04d-%02d-%02dT%02d:%02d",
                                 t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, rr->hour,
                                 rr->minute);
                    else
                        snprintf(dueOne, sizeof(dueOne), "%04d-%02d-%02d", t.tm_year + 1900,
                                 t.tm_mon + 1, t.tm_mday);
                }
                char label[160] = "";
                ruleTaskLabel(m, rr, label, sizeof(label));
                if (!label[0]) continue;
                html += "<li>";
                if (dueOne[0] && kind != Kind::Todo) {
                    String pretty = prettyDateTime(dueOne, true);
                    html += "<span class=action-due>";
                    html += esc(pretty.length() ? pretty.c_str() : dueOne);
                    html += "</span><span class=sep>&middot;</span>";
                }
                html += esc(label);
                html += "</li>";
                emitted++;
            }
        }
        if (!emitted && m->taskTitles[0]) {
            int n = memoTaskTitleCount(m);
            for (int i = 0; i < n && i < 8; i++) {
                char actOne[160] = "";
                if (!memoTaskTitleAt(m, i, actOne, sizeof(actOne)) || !actOne[0]) continue;
                html += "<li>";
                html += esc(actOne);
                html += "</li>";
            }
        }
        html += F("</ul></div>");
    }

    String wav = String(m->file) + ".wav";
    const char *recAt = m->created;
    int durSec = indexWavDurationSec(m->file);
    String durLabel = fmtMmSs(durSec);
    html += F("<div class=rec>");
    html += kMicIcon;
    if (recAt[0]) {
        html += F("<span>录制 ");
        html += prettyDateTime(recAt, true);
        html += F("</span>");
    } else {
        html += F("<span>录制时间未知</span>");
    }
    html += F("<span class=sep>&middot;</span><span>时长 ");
    html += durLabel;
    html += F("</span></div>");
    html += "<div class=player data-dur=\"";
    html += String(durSec);
    html += "\">";
    html += F("<button type=button class=play aria-label=play>&#9654;</button>"
              "<div class=bar><i></i></div>"
              "<span class=time>0:00 / ");
    html += durLabel;
    html += F("</span>"
              "<span class=speaker aria-hidden=true>"
              "<svg viewBox='0 0 24 24' width='16' height='16' fill='none' stroke='currentColor' "
              "stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
              "<polygon points='11 5 6 9 2 9 2 15 6 15 11 19 11 5'/>"
              "<path d='M15.5 8.5a5 5 0 0 1 0 7M18.5 5.5a9 9 0 0 1 0 13'/>"
              "</svg></span>"
              "<audio preload=none src=\"/audio?f=");
    html += wav;
    html += F("\"></audio></div><div class=actions>");
    html += "<a class=\"btn sm\" href=\"/download?f=";
    html += String(m->file) + ".txt\" data-dl=\"";
    html += String(m->file) + ".txt\">下载txt</a>";
    html += "<a class=\"btn ghost sm\" href=\"/download?f=";
    html += wav + "\" data-dl=\"";
    html += wav + "\">下载wav</a>";
    html += "<a class=\"btn danger sm\" href=\"/forget?f=";
    html += String(m->file) + "&k=" + kindKey(kind) +
            "&v=memories\" data-forget>删除</a>";
    html += "<a class=\"btn ghost sm\" href=\"/download?f=";
    html += String(m->file) + ".meta.json\" data-dl=\"";
    html += String(m->file) + ".meta.json\">下载json</a>";
    html += F("</div></article>");
}

// Stylesheet kept in one string so the page is a single response.
// Desktop chrome mirrors sky_web_desktop.html; narrow screens use the phone
// prototype bottom dock (sky_web_prototype.html).
static const char *kCss =
    "<style>"
    ":root{--bg:#eceff2;--paper:#fafbfc;--ink:#14181c;--muted:#5c6570;--line:#d5dade;"
    "--accent:#0b6e4f;--accent-soft:#d8efe6;--warn:#b42318;"
    "--stat1:#e2e6ea;--stat2:#ddd8ef;--stat3:#efe6c8;--stat4:#d8efe6}"
    "*{box-sizing:border-box}"
    "html{height:100%}"
    "body{margin:0;background:var(--bg);color:var(--ink);"
    "font:16px/1.5 'DM Sans',system-ui,sans-serif;min-height:100vh;min-height:100dvh}"
    "header.top{position:sticky;top:0;z-index:20;display:flex;align-items:center;"
    "justify-content:space-between;gap:16px;padding:14px 28px;"
    "background:rgba(250,251,252,.92);border-bottom:1px solid var(--line);"
    "backdrop-filter:blur(10px)}"
    ".brand{font-size:1.35rem;font-weight:700;letter-spacing:-.04em}"
    "nav{display:flex;gap:6px;flex-wrap:wrap;align-items:center}"
    "nav a{padding:8px 14px;border-radius:999px;text-decoration:none;color:var(--muted);"
    "font-size:.9rem;font-weight:600;border:0;background:transparent}"
    "nav a.on{background:var(--accent);color:#fff}"
    "nav a:not(.on):hover{background:#e2e6ea}"
    "main{padding:28px 28px 64px;max-width:1120px;margin:0 auto}"
    ".dock{display:none}"
    /* Phone: edge-to-edge like prototype — top chrome hidden, dock + safe area. */
    "@media(max-width:700px){"
    "header.top{display:none}"
    "main{padding:max(12px,env(safe-area-inset-top)) 16px "
    "calc(96px + env(safe-area-inset-bottom)) 16px;max-width:none}"
    ".filters{top:0}"
    ".dock{display:flex;flex-wrap:nowrap;position:fixed;"
    "left:max(10px,env(safe-area-inset-left));"
    "right:max(10px,env(safe-area-inset-right));"
    "bottom:max(12px,env(safe-area-inset-bottom));z-index:30;"
    "height:56px;border-radius:999px;background:rgba(28,34,40,.94);"
    "align-items:center;justify-content:space-evenly;padding:0 6px;"
    "backdrop-filter:blur(8px);box-sizing:border-box;overflow:hidden;"
    "-webkit-tap-highlight-color:transparent;touch-action:manipulation}"
    ".dock a,.dock button.tool{border:0;background:transparent;color:#9aa3ad;"
    "flex:0 0 auto;width:36px;height:36px;border-radius:50%;display:grid;"
    "place-items:center;text-decoration:none;font:inherit;font-size:1rem;"
    "font-weight:700;line-height:1;padding:0;margin:0;cursor:pointer;"
    "-webkit-appearance:none;appearance:none}"
    ".dock a.on,.dock button.tool.on{background:var(--accent);color:#fff}"
    "html:fullscreen,html:-webkit-full-screen{background:var(--bg)}"
    "html:fullscreen body,html:-webkit-full-screen body{min-height:100%}"
    "}"
    ".page-title{font-family:'Instrument Serif',Georgia,serif;font-size:3rem;font-weight:400;"
    "margin:0 0 8px;letter-spacing:-.02em}"
    ".status-pill{display:inline-flex;align-items:center;gap:6px;background:#1c2228;color:#fff;"
    "font-size:.72rem;font-weight:700;letter-spacing:.06em;text-transform:uppercase;"
    "padding:6px 10px;border-radius:999px;margin-bottom:18px}"
    ".panel{border-radius:20px;padding:20px;background:var(--paper);border:1px solid var(--line);"
    "margin-bottom:18px}"
    ".panel .label{font-size:.68rem;letter-spacing:.12em;text-transform:uppercase;"
    "color:var(--muted);margin-bottom:8px}"
    ".today-bulk{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:12px}"
    ".hidden{display:none!important}"
    ".task-row{display:flex;gap:12px;align-items:flex-start;background:var(--paper);"
    "border-radius:14px;padding:12px;margin-bottom:8px;border:1px solid transparent}"
    ".task-row:hover{border-color:var(--line)}"
    ".task-row.is-done{opacity:.6}"
    ".task-row.is-done .t{color:var(--muted);text-decoration:line-through}"
    ".check{width:22px;height:22px;border-radius:50%;border:2px solid #9aa3ad;flex:none;"
    "display:block;text-decoration:none;box-sizing:border-box;"
    "-webkit-tap-highlight-color:transparent;touch-action:manipulation}"
    ".check.on{background:var(--accent);border-color:var(--accent);"
    "box-shadow:inset 0 0 0 3px var(--paper)}"
    /* Series rows stay Open; press fills the circle, release clears it. */
    ".task-row[data-series='1'] .check:active,"
    ".task-row[data-series='1'] .check.press{"
    "background:var(--accent);border-color:var(--accent);"
    "box-shadow:inset 0 0 0 3px var(--paper)}"
    ".task-row .body{flex:1;min-width:0}"
    ".task-row .t{font-weight:700}"
    ".task-row .m{font-size:.78rem;color:var(--muted);margin-top:3px}"
    ".task-row.is-repeat{border-color:#c5dde8}"
    ".repeat{display:inline;color:#1a5f7a;font-weight:700;"
    "background:#e4f1f5;padding:1px 7px;border-radius:6px}"
    ".action-list .repeat{margin-right:4px}"
    ".tag-open,.tag-done{font-size:.72rem;font-weight:700;padding:4px 8px;border-radius:999px;"
    "flex:none}"
    ".tag-open{background:#fff;border:1px solid var(--line)}"
    ".tag-done{background:#dce8e0;color:#2f6b45}"
    ".grid{display:grid;gap:16px;grid-template-columns:repeat(auto-fill,minmax(280px,1fr))}"
    ".card{background:var(--paper);border:1px solid var(--line);border-radius:18px;padding:16px}"
    ".card.selected{border-color:var(--accent);box-shadow:inset 0 0 0 1px var(--accent)}"
    ".row{display:flex;align-items:center;gap:10px;margin-bottom:6px}"
    ".id{font-size:13px;color:var(--muted);font-variant-numeric:tabular-nums;flex:1}"
    ".mem-pick{display:grid;place-items:center;width:22px;height:22px;flex:none;cursor:pointer;margin:0}"
    ".mem-pick input{width:16px;height:16px;accent-color:var(--accent);cursor:pointer;margin:0}"
    ".mem-batch{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin:0 0 16px}"
    ".mem-sel-count{font-size:.82rem;color:var(--muted);margin-left:4px}"
    ".card h3{margin:2px 0 6px;font-size:17px;line-height:1.3}"
    ".btn.secondary{background:#d8dde2;color:var(--ink)}"
    ".cal-layout{display:grid;grid-template-columns:1.2fr .9fr;gap:20px;align-items:start}"
    "@media(max-width:900px){.cal-layout{grid-template-columns:1fr}}"
    ".cal-head{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px;"
    "flex-wrap:wrap}"
    ".cal-head .controls{display:flex;gap:8px;align-items:center;flex-wrap:wrap}"
    ".iconbtn{width:40px;height:40px;border-radius:12px;border:1px solid var(--line);"
    "background:var(--paper);cursor:pointer;font:inherit;margin:0;padding:0;color:var(--ink)}"
    ".cal-grid{display:grid;grid-template-columns:repeat(7,1fr);gap:8px}"
    ".dow{text-align:center;font-size:.68rem;color:var(--muted);letter-spacing:.06em;"
    "text-transform:uppercase;padding-bottom:4px}"
    ".day{aspect-ratio:1.15;border-radius:14px;background:#e2e6ea;display:flex;"
    "flex-direction:column;align-items:center;justify-content:center;font-weight:600;"
    "cursor:pointer;border:2px solid transparent;position:relative}"
    ".day.sel{border-color:var(--accent);background:var(--paper)}"
    ".day.muted{opacity:.45}"
    ".day .dot{width:5px;height:5px;border-radius:50%;background:var(--accent);"
    "position:absolute;bottom:8px}"
    ".agenda-card{background:var(--paper);border:1px solid var(--line);border-radius:18px;padding:18px}"
    ".agenda-row{display:grid;grid-template-columns:88px 1fr auto;gap:12px;padding:12px 0;"
    "border-bottom:1px solid var(--line);align-items:start}"
    ".agenda-row:last-child{border-bottom:0}"
    ".agenda-row .time{font-size:.8rem;color:var(--muted)}"
    ".agenda-row .t{font-weight:700}"
    ".agenda-row .m{font-size:.78rem;color:var(--muted);margin-top:3px}"
    ".badge{font-size:.68rem;font-weight:700;letter-spacing:.06em;text-transform:uppercase;"
    "background:var(--accent-soft);color:var(--accent);padding:4px 8px;border-radius:999px;"
    "align-self:start}"
    ".when{font-size:13px;color:var(--muted);margin-bottom:8px}"
    ".meta{font-size:13px;color:var(--muted);margin-bottom:10px}"
    ".stats{display:grid;grid-template-columns:repeat(4,1fr);gap:12px;margin:0 0 22px}"
    "@media(max-width:700px){.stats{grid-template-columns:1fr 1fr}.page-title{font-size:2.2rem}}"
    ".stat{border-radius:16px;padding:14px;background:var(--stat1);min-height:72px}"
    ".stat b{display:block;font-size:1.4rem}"
    ".stat span{font-size:11px;letter-spacing:.08em;text-transform:uppercase;color:var(--muted)}"
    ".stat.s2{background:var(--stat2)}.stat.s3{background:var(--stat3)}.stat.s4{background:var(--stat4)}"
    ".toolbar{margin:0 0 10px}.search{width:100%;border:0;border-radius:999px;padding:12px 16px;"
    "background:#e2e6ea;font:inherit;outline:none}"
    ".filters{display:flex;flex-wrap:wrap;gap:6px;margin:0 0 14px;padding:8px 0;"
    "position:sticky;top:64px;z-index:15;background:var(--bg)}"
    ".chip{border:0;border-radius:999px;padding:7px 12px;background:#e2e6ea;font:inherit;"
    "font-size:13px;font-weight:600;cursor:pointer;margin-top:0;color:var(--ink)}"
    ".chip.on{background:var(--accent);color:#fff}"
    ".action-list{list-style:none;margin:0;padding:0;font-size:14px}"
    ".action-list li{padding:6px 0;border-bottom:1px solid var(--line)}"
    ".action-list li:last-child{border-bottom:0}"
    ".action-list .action-due{color:var(--muted);font-variant-numeric:tabular-nums}"
    ".view{display:none}.view.on{display:block}"
    ".due{display:inline-flex;align-items:center;gap:6px;font-size:13px;"
    "padding:5px 10px;border-radius:8px;background:#eef1f6;color:#3a4a63;margin:0 0 10px}"
    ".due svg{flex:0 0 auto;opacity:.75}"
    ".due b{font-weight:700}"
    ".due .sep{opacity:.45}"
    ".due.soon{background:#fdece8;color:#b03a22}"
    ".due.overdue{background:#fbe3e0;color:#a5281a}"
    ".due.someday{background:#f0eee9;color:#6b6b6b}"
    ".rec{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:12px;"
    "color:#8f8f8f;margin:8px 0 6px;letter-spacing:.01em}"
    ".rec svg{flex:none;opacity:.75}"
    ".rec .sep{opacity:.45}"
    ".summary{margin:0 0 10px;font-size:14px;line-height:1.45;color:#3a3a3a}"
    ".topics{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:10px}"
    ".pill{font-size:12px;padding:3px 9px;border-radius:999px;background:#e8ecf0;color:#555}"
    ".block{margin:0 0 10px}"
    ".label{font-size:11px;text-transform:uppercase;letter-spacing:.07em;color:#8a8a8a;"
    "margin-bottom:5px}"
    ".todo,.facts{list-style:none;margin:0;padding:0;font-size:14px}"
    ".todo li,.facts li{margin:3px 0;line-height:1.4}"
    ".todo a{display:flex;gap:8px;align-items:flex-start;text-decoration:none;color:var(--ink)}"
    ".box{flex:0 0 15px;width:15px;height:15px;border:1.5px solid #c9c6c0;border-radius:4px;"
    "margin-top:2px;font-size:11px;line-height:13px;text-align:center;color:#fff}"
    ".todo li.done .box{background:#3f7a4f;border-color:#3f7a4f}"
    ".todo li.done a{color:#9a9a9a;text-decoration:line-through}"
    ".facts li{padding-left:14px;position:relative;color:#3a3a3a}"
    ".facts li:before{content:'';position:absolute;left:2px;top:8px;width:4px;height:4px;"
    "border-radius:50%;background:#c9c6c0}"
    ".eyebrow{font-size:.7rem;letter-spacing:.14em;text-transform:uppercase;"
    "color:var(--muted);margin:0 0 6px}"
    ".sub{color:var(--muted);margin:0 0 22px;max-width:42rem;line-height:1.45}"
    ".setup-grid{display:grid;grid-template-columns:1fr 1fr;gap:16px}"
    "@media(max-width:800px){.setup-grid{grid-template-columns:1fr}}"
    ".setup-card{background:var(--paper);border:1px solid var(--line);border-radius:18px;padding:20px}"
    ".setup-card h3{margin:0 0 8px;font-size:1.15rem}"
    ".setup-card p{color:var(--muted);margin:0 0 14px;line-height:1.4;font-size:.9rem}"
    ".setup-card code{font-size:.85em}"
    ".wifi-slots{display:flex;flex-direction:column;gap:8px;margin-bottom:14px}"
    ".wifi-slot{display:flex;align-items:center;gap:10px;border:1px solid var(--line);"
    "border-radius:12px;padding:10px 12px;background:#f4f6f8}"
    ".wifi-slot.on{background:var(--accent-soft);border-color:var(--accent)}"
    ".wifi-slot.empty{opacity:.72}"
    ".wifi-slot .slot-n{width:28px;height:28px;border-radius:50%;display:grid;place-items:center;"
    "flex:none;font-size:.75rem;font-weight:700;background:#dde3e8;color:var(--ink)}"
    ".wifi-slot.on .slot-n{background:var(--accent);color:#fff}"
    ".wifi-slot .slot-body{flex:1;min-width:0}"
    ".wifi-slot .slot-ssid{font-weight:700;font-size:.92rem;overflow:hidden;text-overflow:ellipsis;"
    "white-space:nowrap}"
    ".wifi-slot .slot-meta{font-size:.75rem;color:var(--muted);margin-top:2px}"
    ".wifi-slot .slot-act{display:flex;gap:6px;flex:none;flex-wrap:wrap;justify-content:flex-end}"
    "input.field,select.field{width:100%;border:1px solid var(--line);border-radius:10px;"
    "padding:10px 12px;font:inherit;margin:0 0 8px;background:#fff;box-sizing:border-box}"
    ".btn.sm{padding:8px 12px;font-size:.8rem;flex:0 0 auto;margin-top:0}"
    ".btn.danger{background:transparent;color:var(--warn)}"
    ".profadd{margin-top:4px}"
    ".pwrow{display:flex;gap:8px;align-items:stretch}"
    ".pwrow input{flex:1;margin:0}"
    ".pwbtn{flex:0 0 auto;margin-top:0;padding:8px 12px;font-size:13px;"
    "background:transparent;color:var(--muted);border:1px solid var(--line);border-radius:10px}"
    "select{font:inherit;padding:8px 10px;border:1px solid var(--line);border-radius:8px;"
    "width:100%;margin:4px 0;background:#fff}"
    ".player{display:flex;align-items:center;gap:10px;background:#1c2228;color:#fff;"
    "border-radius:12px;padding:10px 12px;margin:8px 0 8px;font-size:.75rem}"
    ".player audio{display:none}"
    ".player .play{width:28px;height:28px;border-radius:50%;border:0;background:#fff;color:#1c2228;"
    "display:grid;place-items:center;flex:none;cursor:pointer;margin:0;padding:0;font-size:11px;"
    "font-weight:700}"
    ".player .bar{flex:1;height:3px;background:#3a434c;border-radius:2px;overflow:hidden;cursor:pointer}"
    ".player .bar i{display:block;width:0;height:100%;background:#7dffa8;font-style:normal}"
    ".player .time{flex:none;min-width:5.5em;color:#c5ccd3;font-variant-numeric:tabular-nums;"
    "white-space:nowrap}"
    ".player .speaker{display:grid;place-items:center;flex:none;opacity:.9}"
    ".actions{display:flex;gap:8px;flex-wrap:wrap;align-items:center}"
    ".actions .btn.sm{padding:8px 12px;font-size:.8rem;margin:0}"
    ".actions .btn.busy{opacity:.45;pointer-events:none}"
    ".btn{font-size:.88rem;font-weight:700;padding:10px 16px;border-radius:999px;text-decoration:none;"
    "background:var(--accent);color:#fff;border:0;cursor:pointer;display:inline-block}"
    ".btn.ghost{background:transparent;color:var(--ink);border:1px solid var(--line)}"
    ".empty{color:var(--muted);font-size:14px;padding:8px 0}"
    "section{margin-top:0}"
    "section h2{font-size:13px;text-transform:uppercase;letter-spacing:.08em;"
    "color:var(--muted);margin:0 0 12px}"
    "input{font:inherit;padding:8px 10px;border:1px solid var(--line);border-radius:8px;"
    "width:100%;margin:4px 0}"
    "button{font:inherit;padding:8px 16px;border:0;border-radius:999px;"
    "background:var(--accent);color:#fff;margin-top:6px;cursor:pointer;font-weight:700}"
    "</style>";
// Escapes a string as a JavaScript literal body, including the surrounding
// quotes. The closing tag is split so a value containing "</script>" cannot
// terminate the inline script block early.
static String jsString(const char *s) {
    String out = "\"";
    if (s) {
        for (const char *p = s; *p; p++) {
            unsigned char c = (unsigned char)*p;
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '<':
                // Break the sequence so the parser never sees "</script".
                out += "\\u003c";
                break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
            }
        }
    }
    out += "\"";
    return out;
}

// Full-page HTML is expensive on ESP32 (~5s for 64 memories). Keep a short
 // RAM cache so phone refreshes / dock revisits are not a full SD rebuild every
 // time. Mutations (tick/forget/settings) clear it.
static String cachedRootHtml;
static uint32_t cachedRootAt = 0;
// Cold / rebuild still reads SD for Today labels; cache keeps repeat opens snappy.
static const uint32_t kRootCacheMs = 300000;

static void invalidateRootCache() {
    cachedRootHtml = "";
    cachedRootAt = 0;
}

static void isoDateFromTs(time_t ts, char *out, size_t n) {
    if (!out || n < 11) return;
    out[0] = 0;
    if (ts <= 0) return;
    struct tm t;
    if (!localtime_r(&ts, &t)) return;
    snprintf(out, n, "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
}

static const char *rruleFreqName(uint8_t freq) {
    switch (freq) {
        case 1: return "daily";
        case 2: return "weekly";
        case 3: return "monthly";
        case 4: return "yearly";
        default: return "";
    }
}

static void appendCalRepeatJson(String &json, bool &first, const RruleIndex *r,
                                const char *title, const char *file) {
    if (!r) return;
    const char *freq = rruleFreqName(r->freq);
    if (!freq[0]) return;
    if (!first) json += ",";
    first = false;
    char from[12] = "";
    char until[12] = "";
    isoDateFromTs((time_t)r->dtstart_ts, from, sizeof(from));
    if (r->until_ts) isoDateFromTs((time_t)r->until_ts, until, sizeof(until));
    json += "{\"freq\":";
    json += jsString(freq);
    json += ",\"from\":";
    json += jsString(from);
    json += ",\"until\":";
    json += jsString(until);
    json += ",\"monthday\":";
    json += String(r->bymonthday > 0 ? (int)r->bymonthday : 0);
    json += ",\"month\":";
    json += String((int)r->bymonth);
    json += ",\"monthdays\":[";
    if (r->freq == 3 && r->bymonthday >= 1) json += String((int)r->bymonthday);
    json += "],\"dates\":[";
    if (r->freq == 4 && r->bymonth >= 1 && r->bymonthday >= 1) {
        char md[8];
        snprintf(md, sizeof(md), "%02d-%02d", r->bymonth, r->bymonthday);
        json += jsString(md);
    }
    json += "],\"byDay\":[";
    if (r->freq == 2 && r->byday_mask) {
        static const char *kDays[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
        bool dFirst = true;
        for (int d = 0; d < 7; d++) {
            if (!(r->byday_mask & (1u << d))) continue;
            if (!dFirst) json += ",";
            dFirst = false;
            json += jsString(kDays[d]);
        }
    }
    json += "],\"times\":[";
    if (r->hour >= 0 && r->minute >= 0) {
        char hhmm[8];
        snprintf(hhmm, sizeof(hhmm), "%02d:%02d", r->hour, r->minute);
        json += jsString(hhmm);
    }
    json += "],\"title\":";
    json += jsString(title && title[0] ? title : file);
    json += ",\"file\":";
    json += jsString(file);
    json += "}";
}

static void appendCalEventJson(String &json, bool &first, const char *iso, const char *title,
                               const char *file) {
    if (!iso || strlen(iso) < 10) return;
    if (!first) json += ",";
    first = false;
    char date[11];
    memcpy(date, iso, 10);
    date[10] = 0;
    String tim = (strlen(iso) >= 16) ? String(iso).substring(11, 16) : "";
    json += "{\"d\":\"";
    json += date;
    json += "\",\"t\":";
    json += jsString(tim.c_str());
    json += ",\"title\":";
    json += jsString(title && title[0] ? title : file);
    json += ",\"file\":";
    json += jsString(file);
    json += "}";
}

static int cmpTodayTaskByItem(const void *a, const void *b) {
    const TodayTask *x = (const TodayTask *)a;
    const TodayTask *y = (const TodayTask *)b;
    if (x->itemAt != y->itemAt) return (int)x->itemAt - (int)y->itemAt;
    return strcmp(x->due, y->due);
}

// FAT usedBytes() walks the card. Cache a minute so Today + Setup do not
// pay for it twice on one page, or on every refresh.
static int sdFreePctCached() {
    static uint32_t at = 0;
    static int pct = 0;
    if (at && (millis() - at) < 60000) return pct;
    pct = 0;
    uint64_t total = SD_MMC.totalBytes();
    uint64_t used = SD_MMC.usedBytes();
    if (total > 0) {
        uint64_t freeB = total > used ? total - used : 0;
        pct = (int)((freeB * 100ULL) / total);
        if (pct > 100) pct = 100;
    }
    at = millis();
    return pct;
}

static void handleRoot() {
    if (!tokenOk()) { denyAccess(); return; }
    // The token arrived in the URL on this visit, so set it as a cookie. From then on
    // the browser sends it automatically and the address bar can stay clean; the
    // token is only needed once, which is what the device screen shows.
    if (server.hasArg("t") && accessToken[0]) {
        String cookie = "t=";
        cookie += accessToken;
        cookie += "; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000";
        server.sendHeader("Set-Cookie", cookie);
    }
    portalTouch();
    const uint32_t tGen = millis();
    Serial.printf("[web] / build start\n");
    if (cachedRootHtml.length() && (millis() - cachedRootAt) < kRootCacheMs) {
        server.sendHeader("Cache-Control", "no-store, must-revalidate");
        server.sendHeader("Pragma", "no-cache");
        server.send(200, "text/html; charset=utf-8", cachedRootHtml);
        uint32_t took = millis() - tGen;
        if (took > 50) {
            Serial.printf("[web] / cache hit %u bytes, %lu ms\n",
                          (unsigned)cachedRootHtml.length(), (unsigned long)took);
        }
        return;
    }
    String html;
    // ~160 KB with a full card; reserve once to avoid heap churn while scanning.
    html.reserve(180000);
    html += F("<!doctype html><html lang=zh-CN><meta charset=utf-8>");
    html += F("<meta name=viewport content='width=device-width,initial-scale=1,viewport-fit=cover'>");
    html += F("<meta name=theme-color content=#eceff2>");
    html += F("<meta name=apple-mobile-web-app-capable content=yes>");
    html += F("<meta name=apple-mobile-web-app-status-bar-style content=default>");
    html += F("<meta name=mobile-web-app-capable content=yes>");
    html += F("<title>SKY</title>");
    // No Google Fonts: phones (esp. CN networks) stall on fonts.googleapis.com.
    // CSS already falls back to Georgia / system-ui.
    html += F(kCss);
    html += F("<header class=top><div class=brand>sky</div><nav id=nav>");
    html += F("<a class=on href=#today data-go=today>Today</a>");
    html += F("<a href=#memories data-go=memories>Memories</a>");
    html += F("<a href=#tasks data-go=tasks>Tasks</a>");
    html += F("<a href=#calendar data-go=calendar>Calendar</a>");
    html += F("<a href=#setup data-go=setup>Setup</a>");
    html += F("</nav></header><main>");

    // Catalog in RAM lists every filed note. Calendar/Todo cards stay
    // catalog-only (title/created + rrule Schedule) so / does not re-read ~90
    // meta.json files. Note cards load meta so Remember (facts), summary, and
    // topics show again — notes are fewer and that is where facts live.
    const uint32_t tCards = millis();
    int nCal = memoCount(Kind::Calendar);
    int nTodo = memoCount(Kind::Todo);
    int nNote = memoCount(Kind::Note);
    String memCards;
    memCards.reserve(40000);
    int nTaskOcc = 0, nTaskDoneOcc = 0;
    String taskRows;
    taskRows.reserve(12000);
    String taskDoneRows;
    taskDoneRows.reserve(8000);
    int nTaskOpen = 0, nTaskActive = 0, nTaskFinished = 0;
    String calEventsJson;
    calEventsJson.reserve(12000);
    calEventsJson = "[";
    bool calEvFirst = true;
    String calRepeatsJson;
    calRepeatsJson.reserve(1500);
    calRepeatsJson = "[";
    bool calRepFirst = true;

    auto memoFromCatalog = [](MemoItem *out, const IndexNote *cat, Kind k) {
        memset(out, 0, sizeof(*out));
        if (!out || !cat) return;
        strncpy(out->file, cat->file, sizeof(out->file) - 1);
        strncpy(out->title, cat->title, sizeof(out->title) - 1);
        strncpy(out->due, cat->due, sizeof(out->due) - 1);
        strncpy(out->created, cat->created, sizeof(out->created) - 1);
        out->someday = cat->someday != 0;
        out->kind = k;
    };

    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        int nKind = memoCount(k);
        static MemoItem note;
        for (int i = 0; i < nKind; i++) {
            if ((i & 3) == 0) delay(0);  // keep the TCP stack alive while scanning
            const IndexNote *cat = memoAt(k, i);
            if (!cat || !cat->file[0]) continue;
            // Need meta for summary / topics / facts / taskTitles on every card.
            // Catalog alone has title+due+rules, but Memories Tasks rows need
            // tasks[].title (and calendar oneshots used to look empty without it).
            if (!loadNoteMeta(k, cat->file, &note)) memoFromCatalog(&note, cat, k);
            bool isRepeat = false;
            if (k == Kind::Calendar) {
                for (int ri = 0; ri < cat->nRules; ri++) {
                    const RruleIndex *rr = indexRuleAt(cat, ri);
                    if (rr && rr->freq != 0) {
                        isRepeat = true;
                        break;
                    }
                }
            }
            appendCard(memCards, &note, k, isRepeat, cat);
            // Tasks + calendar JSON from catalog rules (no meta re-read).
            if (k == Kind::Calendar && cat->nRules > 0) {
                for (int ri = 0; ri < cat->nRules; ri++) {
                    const RruleIndex *rr = indexRuleAt(cat, ri);
                    if (!rr) continue;
                    char label[160] = "";
                    ruleTaskLabel(&note, rr, label, sizeof(label));
                    if (rr->freq == 0) {
                        char dueOne[20] = "";
                        char startDay[12] = "";
                        isoDateFromTs((time_t)rr->dtstart_ts, startDay, sizeof(startDay));
                        if (!startDay[0]) continue;
                        indexRuleDueOnDate(rr, startDay, dueOne, sizeof(dueOne));
                        if (!dueOne[0]) continue;
                        bool done = occurrenceIsDone(cat->file, Kind::Calendar, dueOne);
                        if (done) {
                            if (nTaskDoneOcc < kMaxOccRows) {
                                pushOccRow(gOccRowsDone, &nTaskDoneOcc, kMaxOccRows, &note, 0,
                                           true, dueOne, label[0] ? label : nullptr, nullptr);
                                nTaskFinished++;
                            }
                        } else if (nTaskOcc < kMaxOccRows) {
                            pushOccRow(gOccRows, &nTaskOcc, kMaxOccRows, &note, 0, false,
                                       dueOne, label[0] ? label : nullptr, nullptr);
                            nTaskActive++;
                            nTaskOpen++;
                        }
                        continue;
                    }
                    char tickDue[20] = "";
                    char meta[96] = "";
                    ruleSeriesMeta(rr, meta, sizeof(meta));
                    if (indexRuleFirstOpenDue(rr, cat->file, Kind::Calendar, tickDue,
                                              sizeof(tickDue), 400)) {
                        if (nTaskOcc < kMaxOccRows) {
                            pushOccRow(gOccRows, &nTaskOcc, kMaxOccRows, &note, 0, false,
                                       tickDue, label[0] ? label : nullptr, meta, true, ri);
                            nTaskActive++;
                            nTaskOpen++;
                        }
                    } else if (nTaskDoneOcc < kMaxOccRows) {
                        // Exhausted COUNT/UNTIL (or fully ticked): 已完成 tab.
                        char endedDue[20] = "";
                        isoDateFromTs((time_t)rr->dtstart_ts, endedDue, sizeof(endedDue));
                        if (rr->hour >= 0 && rr->minute >= 0 && strlen(endedDue) >= 10) {
                            char timed[20];
                            snprintf(timed, sizeof(timed), "%.10sT%02d:%02d", endedDue, rr->hour,
                                     rr->minute);
                            strncpy(endedDue, timed, sizeof(endedDue) - 1);
                        }
                        if (!endedDue[0]) continue;
                        char endedMeta[96] = "";
                        if (meta[0])
                            snprintf(endedMeta, sizeof(endedMeta), "已结束 · %s", meta);
                        else
                            strncpy(endedMeta, "已结束", sizeof(endedMeta) - 1);
                        pushOccRow(gOccRowsDone, &nTaskDoneOcc, kMaxOccRows, &note, 0, true,
                                   endedDue, label[0] ? label : nullptr, endedMeta, false, ri,
                                   true /* ended */);
                        nTaskFinished++;
                    }
                }
            }
            if (k != Kind::Calendar) continue;
            if (cat->nRules > 0) {
                for (int ri = 0; ri < cat->nRules; ri++) {
                    const RruleIndex *rr = indexRuleAt(cat, ri);
                    if (!rr) continue;
                    const char *show = note.title[0] ? note.title : note.file;
                    if (rr->freq == 0) {
                        char dueOne[20] = "";
                        isoDateFromTs((time_t)rr->dtstart_ts, dueOne, sizeof(dueOne));
                        if (dueOne[0] && rr->hour >= 0 && rr->minute >= 0) {
                            char timed[20];
                            snprintf(timed, sizeof(timed), "%sT%02d:%02d", dueOne, rr->hour,
                                     rr->minute);
                            appendCalEventJson(calEventsJson, calEvFirst, timed, show, note.file);
                        } else {
                            appendCalEventJson(calEventsJson, calEvFirst, dueOne, show, note.file);
                        }
                    } else {
                        appendCalRepeatJson(calRepeatsJson, calRepFirst, rr, show, note.file);
                    }
                }
            } else if (note.due[0]) {
                // No catalog rules: emit the next due from the index row.
                if (!calEvFirst) calEventsJson += ",";
                calEvFirst = false;
                char date[11];
                memcpy(date, note.due, 10);
                date[10] = 0;
                String tim = (strlen(note.due) >= 16) ? String(note.due).substring(11, 16) : "";
                calEventsJson += "{\"d\":\"";
                calEventsJson += date;
                calEventsJson += "\",\"t\":";
                calEventsJson += jsString(tim.c_str());
                calEventsJson += ",\"title\":";
                calEventsJson += jsString(note.title[0] ? note.title : note.file);
                calEventsJson += ",\"file\":";
                calEventsJson += jsString(note.file);
                calEventsJson += "}";
            }
        }
    }
    const uint32_t tAfterCards = millis();
    emitOccRows(taskRows, gOccRows, nTaskOcc, "tasks");
    emitOccRows(taskDoneRows, gOccRowsDone, nTaskDoneOcc, "tasks");
    int nAll = nCal + nTodo + nNote;

    // Today: one row per rrule hit today. Done is keyed by that due instance.
    html += F("<section class='view on' id=v-today>");
    html += F("<h1 class=page-title>Today.</h1>");
    {
        int freePct = sdFreePctCached();
        html += "<div class=status-pill>";
        html += String(freePct);
        html += "% free · ";
        html += String(nAll);
        html += " memories · ";
        html += esc(netAddress());
        html += "</div>";
    }
    html += F("<div class='panel today-list' id=today-list>");
    html += F("<div class=label>Today</div>");
    html += F("<div class=today-bulk>"
              "<button type=button class='btn sm' data-today-all=done>全部完成</button>"
              "<button type=button class='btn ghost sm' data-today-all=open>全部未完成</button>"
              "</div>");
    {
        char todayIsoLocal[16] = "";
        clockDateIso(todayIsoLocal, sizeof(todayIsoLocal));
        static TodayTask todayHits[512];
        int tn = fillTodayCalendarTasks(todayHits, 512);
        if (tn > 1) qsort(todayHits, (size_t)tn, sizeof(TodayTask), cmpTodayTaskByItem);
        int nTodayOcc = 0;
        String todayRows;
        todayRows.reserve(8000);
        static MemoItem todayNote;
        int lastTodayAt = -1;
        for (int i = 0; i < tn; i++) {
            const IndexNote *it = indexNoteAt(todayHits[i].itemAt);
            if (!it) continue;
            if ((int)todayHits[i].itemAt != lastTodayAt) {
                memoFromCatalog(&todayNote, it, (Kind)it->kind);
                lastTodayAt = (int)todayHits[i].itemAt;
            }
            const MemoItem *m = &todayNote;
            const char *dueHit = todayHits[i].due;
            // Catalog title is enough for Today rows; skip meta.json here.
            bool done = occurrenceIsDone(it->file, Kind::Calendar, dueHit);
            pushOccRow(gOccRows, &nTodayOcc, kMaxOccRows, m, 0, done, dueHit,
                       m->title[0] ? m->title : nullptr);
        }
        emitOccRows(todayRows, gOccRows, nTodayOcc, "today");
        if (nTodayOcc == 0) html += F("<div class=empty>今天没有可勾选的安排。</div>");
        else html += todayRows;
    }
    html += F("</div></section>");

    // Pending / failed recordings: still on the card, not filed into a box.
    // Without these cards the web Memories page looked empty after Cloud failed.
    {
        char syncNames[16][24];
        int nSync = listSyncQueue(syncNames, 16);
        for (int si = 0; si < nSync; si++) {
            const char *base = syncNames[si];
            bool isFail = !strncmp(base, "failed", 6);
            char wavPath[80];
            pendingPath(wavPath, sizeof(wavPath), base, ".wav");
            File wf = SD_MMC.open(wavPath, FILE_READ);
            size_t nbytes = wf ? wf.size() : 0;
            if (wf) wf.close();
            int durSec = 0;
            if (nbytes > 44) durSec = (int)((nbytes - 44) / (16000 * 2));
            String durLabel = fmtMmSs(durSec);
            String wav = String(base) + ".wav";
            memCards += "<article class=card data-kind=\"sync\" data-file=\"";
            memCards += esc(base);
            memCards += "\"><div class=row><span class=id>";
            memCards += isFail ? "failed" : "pending";
            memCards += " · sync</span></div><h3>";
            memCards += esc(base);
            memCards += "</h3><p class=summary>";
            memCards += isFail ? "云端处理失败，录音仍在卡上，可播放。"
                               : "等待上传 / 转写。";
            memCards += "</p><div class=rec>";
            memCards += kMicIcon;
            memCards += "<span>";
            memCards += isFail ? "未归档" : "排队中";
            memCards += "</span><span class=sep>&middot;</span><span>时长 ";
            memCards += durLabel;
            memCards += "</span></div><div class=player data-dur=\"";
            memCards += String(durSec);
            memCards += "\"><button type=button class=play aria-label=play>&#9654;</button>"
                        "<div class=bar><i></i></div><span class=time>0:00 / ";
            memCards += durLabel;
            memCards += "</span><span class=speaker aria-hidden=true></span>"
                        "<audio preload=none src=\"/audio?f=";
            memCards += wav;
            memCards += "\"></audio></div><div class=actions>";
            memCards += "<a class=\"btn ghost sm\" href=\"/download?f=";
            memCards += wav + "\" data-dl=\"";
            memCards += wav + "\">下载wav</a></div></article>";
        }
    }

    // Memories: stats + search + All/Calendar/Todo/Note + full cards
    html += F("<section class=view id=v-memories><h1 class=page-title>Memories.</h1>");
    html += "<div class=stats><div class='stat'><b>";
    html += String(nAll);
    html += "</b><span>Memories</span></div><div class='stat s2'><b>";
    html += String(nCal);
    html += "</b><span>Calendar</span></div><div class='stat s3'><b>";
    html += String(nTodo);
    html += "</b><span>Todos</span></div><div class='stat s4'><b>";
    html += String(nNote);
    html += "</b><span>Notes</span></div></div>";
    html += F("<div class=toolbar><input class=search id=mem-search type=search "
              "placeholder='搜索记忆…' autocomplete=off></div>");
    html += F("<div class=filters id=mem-filters>");
    html += F("<button type=button class='chip on' data-kind=\"all\">All</button>");
    html += F("<button type=button class=chip data-kind=\"calendar\">Calendar</button>");
    html += F("<button type=button class=chip data-kind=\"todo\">Todo</button>");
    html += F("<button type=button class=chip data-kind=\"note\">Note</button>"
              "<button type=button class=chip data-kind=\"sync\">Sync</button></div>");
    html += F("<div class=mem-batch>"
              "<button type=button class='btn secondary sm' id=mem-select-visible>全选当前</button>"
              "<button type=button class='btn secondary sm' id=mem-clear-sel>取消选择</button>"
              "<button type=button class='btn danger sm' id=mem-batch-del "
              "title='删除已选卡片对应的音频与文件'>批量删除</button>"
              "<span class=mem-sel-count id=mem-sel-count>已选 0</span></div>");
    html += F("<div class=grid id=mem-grid>");
    if (memCards.length()) html += memCards;
    else html += F("<div class=empty>还没有记忆。</div>");
    html += F("</div></section>");

    calEventsJson += "]";
    calRepeatsJson += "]";
    char todayIso[16] = "";
    clockDateIso(todayIso, sizeof(todayIso));

    // Calendar: month grid + agenda from calendar due/dues.
    html += F("<section class=view id=v-calendar>");
    html += F("<div class=cal-head><h1 class=page-title style=margin:0>Calendar.</h1>"
              "<div class=controls>"
              "<button type=button class=iconbtn id=cal-prev aria-label=prev>&lsaquo;</button>"
              "<button type=button class='btn ghost sm' id=cal-label>Month</button>"
              "<button type=button class=iconbtn id=cal-next aria-label=next>&rsaquo;</button>"
              "<button type=button class='btn sm' id=jumpToday>Today</button>"
              "</div></div>");
    html += F("<div class=cal-layout><div><div class=cal-grid id=calGrid></div></div>"
              "<div class=agenda-card><div class=label>Agenda</div>"
              "<h2 class=page-title style='font-size:1.6rem;margin:4px 0 14px' id=agendaTitle></h2>"
              "<div id=agendaList></div></div></div></section>");

    // Tasks: one row per calendar rule. Open tab = active; Done tab = finished
    // one-shots + exhausted series.
    html += F("<section class=view id=v-tasks>");
    html += F("<h1 class=page-title>Tasks.</h1>");
    html += "<div class=status-pill>";
    html += String(nTaskOpen);
    html += " open · ";
    html += String(nTaskFinished);
    html += " done</div>";
    html += F("<div class=filters id=task-tabs style=margin:0 0 14px>");
    html += "<button type=button class='chip on' data-task-tab=open>进行中 ";
    html += String(nTaskActive);
    html += "</button>";
    html += "<button type=button class=chip data-task-tab=done>已完成 ";
    html += String(nTaskFinished);
    html += "</button></div>";
    html += F("<div class='panel today-list' id=task-list>");
    html += F("<div class=label>Calendar</div>");
    // Batch: one click-equivalent per row. Series advance once; one-shots mark
    // done. Undo only applies to one-shots (series ticks are one-way).
    html += F("<div class='today-bulk' id=task-bulk-open>"
              "<button type=button class='btn sm' data-task-batch=tick "
              "title='单次标完成；周期推进到下一次'>全部勾选一次</button>"
              "</div>");
    html += F("<div class='today-bulk hidden' id=task-bulk-done>"
              "<button type=button class='btn ghost sm' data-task-batch=undo "
              "title='仅还原已完成的单次任务'>还原单次</button>"
              "</div>");
    html += F("<div id=task-list-open>");
    if (taskRows.length()) html += taskRows;
    else html += F("<div class=empty>没有进行中的日历任务。</div>");
    html += F("</div><div id=task-list-done class=hidden>");
    if (taskDoneRows.length()) html += taskDoneRows;
    else html += F("<div class=empty>还没有已完成或已结束的任务。</div>");
    html += F("</div></div></section>");

    // Setup: prototype card grid — Wi‑Fi / API key / token / storage.
    // Reachable over the device AP (192.168.4.1) when there is no STA network.
    html += F("<section class=view id=v-setup>");
    html += F("<div class=eyebrow>Device</div>");
    html += F("<h1 class=page-title>Setup.</h1>");
    html += F("<p class=sub>与墨水屏 Settings 同源：网络档位、API Key、访问 Token。</p>");
    html += F("<div class=setup-grid>");

    // --- Wi‑Fi profiles card ---
    html += F("<div class=setup-card><h3>Wi‑Fi profiles</h3>"
              "<p>固定 5 个档位；可编辑、切换、清除。设备离线时仍可通过 AP 打开本页。</p>"
              "<div class=wifi-slots aria-label='5 个 Wi‑Fi 档位'>");
    int activeIdx = wifiActiveProfile();
    bool anySaved = false;
    for (int i = 0; i < kMaxWifiProfiles; i++) {
        WifiProfile wp;
        bool have = wifiGetProfile(i, &wp);
        if (have) anySaved = true;
        html += "<div class='wifi-slot";
        if (have && i == activeIdx) html += " on";
        else if (!have) html += " empty";
        html += "'>";
        html += "<span class=slot-n>" + String(i + 1) + "</span>";
        html += "<div class=slot-body><div class=slot-ssid>";
        if (have) html += esc(wp.ssid);
        else html += F("空档");
        html += "</div><div class=slot-meta>";
        if (have && i == activeIdx) html += F("当前连接 · 已保存密码");
        else if (have) html += F("已保存 · 点选切换");
        else html += F("未配置");
        html += "</div></div><div class=slot-act>";
        if (have) {
            if (i != activeIdx) {
                html += "<a class=\"btn secondary sm\" href=\"/use?i=" + String(i) +
                        "\">切换</a>";
            }
            html += "<a class=\"btn secondary sm\" href=\"/#setup\" onclick=\"editSlot(" +
                    String(i) + ");return false;\">编辑</a>";
            html += "<a class=\"btn danger sm\" href=\"/clear?i=" + String(i) +
                    "\" onclick=\"return confirm('清除 '+(WIFI[" + String(i) +
                    "].s||'此网络')+'？')\">清除</a>";
        } else {
            html += "<a class=\"btn sm\" href=\"/#setup\" onclick=\"editSlot(" +
                    String(i) + ");return false;\">配置</a>";
        }
        html += "</div></div>";
    }
    html += F("</div>");
    if (!anySaved) {
        html += F("<p>还没有保存网络。在下方填入后保存，设备会自动连接。</p>");
    }

    WifiProfile first;
    bool firstSaved = wifiGetProfile(0, &first);
    html += F("<form method=POST action=/wifi class=profadd id=netform>");
    html += F("<div class=label id=formlabel>");
    html += firstSaved ? F("编辑档位 1 · 密码留空则保留原密码")
                       : F("添加网络");
    html += F("</div>");
    html += F("<select class=field name=slot id=slotsel onchange=\"loadSlot(this.value)\">");
    for (int i = 0; i < kMaxWifiProfiles; i++) {
        WifiProfile wp;
        bool have = wifiGetProfile(i, &wp);
        html += "<option value=" + String(i) + ">档位 " + String(i + 1);
        if (have) html += " · " + esc(wp.ssid);
        html += "</option>";
    }
    html += F("</select>");
    html += F("<input class=field name=ssid id=ssidin maxlength=32 "
              "placeholder='网络名称 (SSID)' value='");
    if (firstSaved) html += esc(first.ssid);
    html += F("'>");
    // Never echo a stored password back into the page: anyone who can read the
    // setup HTML once (proxy, saved page, shared screen) would obtain every
    // saved Wi-Fi credential. handleWifi() treats an empty pass as "keep".
    html += F("<div class=pwrow><input class=field name=pass id=passin type=password "
              "maxlength=64 placeholder='密码（留空则保持不变）' value=''>"
              "<button type=button class=pwbtn onclick=\"togglePw()\" "
              "id=pwbtn aria-label='show password'>显示</button></div>");
    html += F("<button type=submit class=btn>保存网络</button>");
    html += F("</form></div>");

    // --- API key card ---
    html += F("<div class=setup-card><h3>API key</h3>"
              "<p>归档用 DashScope；可在此覆盖编译进固件的 key。</p>");
    {
        const char *k = apiKeyCurrent();
        bool fromNvs = k && strcmp(k, SKY_API_KEY) != 0;
        html += F("<p>");
        html += apiKeyLooksValid() ? (fromNvs ? "设备上已保存 key。"
                                              : "正在使用固件内置 key。")
                                   : "尚未配置 key。";
        html += F("</p>");
    }
    html += F("<form method=POST action=/apikey class=profadd>");
    html += F("<input class=field name=key type=password maxlength=200 "
              "placeholder='sk-...' autocomplete=off>");
    html += F("<button type=submit class='btn ghost'>Update key</button></form>"
              "<p>留空保存可回退到固件默认。</p></div>");

    // --- Access token card ---
    html += F("<div class=setup-card><h3>Access token</h3>"
              "<p>墨水屏显示的 <code>?t=</code>；首次打开写入 Cookie。</p>");
    html += F("<input class=field readonly value='");
    html += esc(accessToken);
    html += F("'>");
    html += F("<a class='btn ghost' href=/rotate "
              "onclick=\"return confirm('轮换后旧链接与 Cookie 将失效，确定？')\">"
              "Rotate token</a></div>");

    // --- Interrupted tmp recordings (power-cut leftovers) ---
    {
        char tmps[16][24];
        int nTmp = listTempRecordings(tmps, 16);
        html += F("<div class=setup-card><h3>未完成录音</h3>");
        if (nTmp <= 0) {
            html += F("<p>没有中断留下的 tmp 录音。</p></div>");
        } else {
            html += F("<p>录到一半断电等留下的草稿。确认后可上传识别，或删除。</p>");
            for (int i = 0; i < nTmp; i++) {
                char recorded[18] = "";
                int durSec = wavDurationSec(Kind::Note, tmps[i], recorded, sizeof(recorded));
                String durLabel = fmtMmSs(durSec);
                String wav = String(tmps[i]) + ".wav";
                html += F("<div class=wifi-slot style=margin-top:8px>");
                html += F("<div class=slot-body><div class=slot-ssid>");
                html += esc(tmps[i]);
                html += F("</div><div class=slot-meta>时长 ");
                html += durLabel;
                if (recorded[0]) {
                    html += F(" · ");
                    html += prettyDateTime(recorded, true);
                }
                html += F("</div></div><div class=slot-act style=flex-wrap:wrap>");
                // Same custom player as Memories: native <audio controls> on a
                // multi-MB WAV over the device radio often never starts on phones.
                html += "<div class=player data-dur=\"";
                html += String(durSec);
                html += "\">";
                html += F("<button type=button class=play aria-label=play>&#9654;</button>"
                          "<div class=bar><i></i></div>"
                          "<span class=time>0:00 / ");
                html += durLabel;
                html += F("</span>"
                          "<audio preload=none src=\"/audio?f=");
                html += wav;
                html += F("\"></audio></div>");
                html += "<a class=\"btn sm\" href=\"/tmp/stage?f=";
                html += esc(tmps[i]);
                html += "\" onclick=\"return confirm('将 ";
                html += esc(tmps[i]);
                html += " 加入待同步并识别？')\">处理</a>";
                html += "<a class=\"btn danger sm\" href=\"/tmp/forget?f=";
                html += esc(tmps[i]);
                html += "\" onclick=\"return confirm('删除 ";
                html += esc(tmps[i]);
                html += "？')\">删除</a>";
                html += F("</div></div>");
            }
            html += F("</div>");
        }
    }

    // --- Storage card ---
    html += F("<div class=setup-card><h3>Storage</h3>"
              "<p>SD 余量与记忆数量；Forget 删除卡上文件。</p>");
    {
        int freePct = sdFreePctCached();
        html += "<div class=pill style='background:#e2e6ea;color:var(--ink);"
                "text-transform:none;letter-spacing:0;font-weight:600;margin:0'>";
        html += String(freePct);
        html += "% free · ";
        html += String(nAll);
        html += " memories</div>";
    }
    html += F("</div>");

    // --- Battery card (same scale as ink Settings) ---
    html += F("<div class=setup-card><h3>Battery</h3>"
              "<p>与墨水屏 Settings 同源：单节锂电池，3.3–4.2 V 估算。</p>");
    {
        int pct = batteryPercent();
        int mv = batteryMilliVolts();
        html += "<div class=pill style='background:#e2e6ea;color:var(--ink);"
                "text-transform:none;letter-spacing:0;font-weight:600;margin:0'>";
        html += String(pct);
        html += "% · ";
        html += String(mv / 1000);
        html += ".";
        int frac = (mv % 1000) / 10;
        if (frac < 10) html += "0";
        html += String(frac);
        html += " V</div>";
    }
    html += F("</div></div></section>");
    html += F("</main>");
    // Phone prototype bottom dock (visible ≤700px). Must precede <script>
    // so #dock [data-go] exists when click handlers bind.
    html += F("<nav class=dock id=dock aria-label=Primary>"
              "<a class=on href=#today data-go=today title=Today>⌂</a>"
              "<a href=#memories data-go=memories title=Memories>☰</a>"
              "<a href=#tasks data-go=tasks title=Tasks>✓</a>"
              "<a href=#calendar data-go=calendar title=Calendar>▦</a>"
              "<a href=#setup data-go=setup title=Setup>⚙</a>"
              "<button type=button class=tool id=reloadBtn title=刷新 aria-label=刷新>↻</button>"
              "<button type=button class=tool id=fsBtn title=全屏 aria-label=全屏>⛶</button>"
              "</nav>");

    // Saved credentials as a JS table, plus page behaviours.
    html += F("<script>var CAL_TODAY=");
    html += jsString(todayIso[0] ? todayIso : "");
    html += F(";var CAL_EVENTS=");
    html += calEventsJson;
    html += F(";var CAL_REPEATS=");
    html += calRepeatsJson;
    // Only SSIDs reach the browser. The password used to be embedded here
    // verbatim, handing every saved network credential to anyone who could
    // load the page once. fillSlot() now leaves the password box empty and
    // handleWifi() keeps the stored value when the field is blank.
    html += F(";var WIFI=[");
    for (int i = 0; i < kMaxWifiProfiles; i++) {
        WifiProfile wp;
        bool have = wifiGetProfile(i, &wp);
        if (i) html += ",";
        html += "{\"s\":";
        html += jsString(have ? wp.ssid : "");
        html += ",\"p\":\"\"}";
    }
    html += F("];"
              "function togglePw(){var i=document.getElementById('passin'),"
              "b=document.getElementById('pwbtn');"
              "if(i.type==='password'){i.type='text';b.textContent='隐藏';}"
              "else{i.type='password';b.textContent='显示';}}"
              "function fillSlot(idx,scroll){"
              "var w=WIFI[idx]||{s:'',p:''};"
              "document.getElementById('ssidin').value=w.s;"
              "var pin=document.getElementById('passin');"
              "pin.value=w.p;pin.type='password';"
              "document.getElementById('pwbtn').textContent='显示';"
              "document.getElementById('formlabel').textContent="
              "w.s?'编辑档位 '+(idx+1)+' · 密码留空则保留原密码':'添加网络';"
              "if(scroll)document.getElementById('netform')"
              ".scrollIntoView({behavior:'smooth'});}"
              "function editSlot(idx){"
              "document.getElementById('slotsel').value=idx;"
              "fillSlot(idx,true);}"
              "function loadSlot(idx){fillSlot(idx,false);}"
              "function show(name){"
              "['today','memories','tasks','calendar','setup'].forEach(function(v){"
              "var el=document.getElementById('v-'+v);if(el)el.classList.toggle('on',v===name);});"
              "document.querySelectorAll('#nav a,#dock [data-go]').forEach(function(a){"
              "a.classList.toggle('on',a.dataset.go===name);});"
              // Persist the tab in ?v= so refresh / phone restore stay put.
              // Hash alone used to be wiped on boot (forced Today).
              "try{var u=new URL(location.href);u.searchParams.set('v',name);u.hash='';"
              "history.replaceState(null,'',u.pathname+u.search+(u.hash||''));}"
              "catch(e){if(location.hash!=='#'+name)location.hash=name;}"
              "window.scrollTo(0,0);}"
              "document.querySelectorAll('#nav [data-go],#dock [data-go]').forEach(function(a){"
              "a.addEventListener('click',function(e){e.preventDefault();show(a.dataset.go);});});"
              "function isFs(){return!!(document.fullscreenElement||"
              "document.webkitFullscreenElement);}"
              "function syncFsBtn(){var b=document.getElementById('fsBtn');"
              "if(!b)return;var on=isFs();b.classList.toggle('on',on);"
              "b.title=on?'退出全屏':'全屏';b.setAttribute('aria-label',b.title);}"
              "function toggleFs(){"
              "var root=document.documentElement;"
              "if(isFs()){"
              "var x=document.exitFullscreen||document.webkitExitFullscreen;"
              "if(x)x.call(document);syncFsBtn();return;}"
              "var req=root.requestFullscreen||root.webkitRequestFullscreen;"
              "if(!req){alert('此浏览器不支持全屏。iPhone 可用「分享 → 添加到主屏幕」隐藏地址栏。');"
              "return;}"
              "var p=req.call(root,{navigationUI:'hide'});"
              "if(p&&p.then)p.then(syncFsBtn).catch(function(){"
              "alert('无法进入全屏。iPhone 请用「分享 → 添加到主屏幕」。');});"
              "else syncFsBtn();}"
              "var fsBtn=document.getElementById('fsBtn');"
              "if(fsBtn)fsBtn.addEventListener('click',function(e){"
              "e.preventDefault();toggleFs();});"
              "document.addEventListener('fullscreenchange',syncFsBtn);"
              "document.addEventListener('webkitfullscreenchange',syncFsBtn);"
              "syncFsBtn();"
              // Standalone home-screen apps have no browser pull-to-refresh.
              "function reloadNow(){"
              "var on=document.querySelector('#dock [data-go].on');"
              "var name=on&&on.dataset.go?on.dataset.go:'today';"
              "var u=new URL(location.href);"
              "u.searchParams.set('v',name);"
              "u.searchParams.set('_',String(Date.now()));"
              "u.hash='';"
              "location.replace(u.toString());}"
              "var reloadBtn=document.getElementById('reloadBtn');"
              "if(reloadBtn)reloadBtn.addEventListener('click',function(e){"
              "e.preventDefault();reloadNow();});"
              // Prefer ?v= (redirects / replaceState), else #hash, else Today.
              // Forcing Today on every load ignored #setup and bounced Setup→Today
              // after refresh or when the phone restored the previous tab.
              "var boot='today',tabs=['today','memories','tasks','calendar','setup'];"
              "try{var qv=new URLSearchParams(location.search).get('v');"
              "if(qv&&tabs.indexOf(qv)>=0)boot=qv;"
              "else{var h=(location.hash||'').replace(/^#/,'');"
              "if(h&&tabs.indexOf(h)>=0)boot=h;}}"
              "catch(e){}"
              "show(boot);"
              "var memKind='all';"
              "function memCards(){return[].slice.call(document.querySelectorAll('#mem-grid .card'));}"
              "function updateMemSelCount(){"
              "var n=memCards().filter(function(c){"
              "var box=c.querySelector('[data-mem-pick]');return box&&box.checked;}).length;"
              "var el=document.getElementById('mem-sel-count');"
              "if(el)el.textContent='已选 '+n;"
              "memCards().forEach(function(c){"
              "var box=c.querySelector('[data-mem-pick]');"
              "c.classList.toggle('selected',!!(box&&box.checked));});}"
              "function filterMem(kind){if(kind)memKind=kind;"
              "document.querySelectorAll('#mem-filters .chip').forEach(function(b){"
              "b.classList.toggle('on',(b.getAttribute('data-kind')||'')===memKind);});"
              "var q=((document.getElementById('mem-search')||{}).value||'').trim().toLowerCase();"
              "memCards().forEach(function(c){"
              "var k=c.getAttribute('data-kind')||'';"
              "var ok=memKind==='all'||k===memKind;"
              "var t=!q||(c.textContent||'').toLowerCase().indexOf(q)>=0;"
              "c.style.display=(ok&&t)?'':'none';});"
              "updateMemSelCount();}"
              "var memFilters=document.getElementById('mem-filters');"
              "if(memFilters)memFilters.addEventListener('click',function(e){"
              "var b=e.target.closest('.chip');if(!b)return;"
              "e.preventDefault();filterMem(b.getAttribute('data-kind')||'all');});"
              "var memSearch=document.getElementById('mem-search');"
              "if(memSearch)memSearch.addEventListener('input',function(){filterMem();});"
              "var memGridEl=document.getElementById('mem-grid');"
              "if(memGridEl)memGridEl.addEventListener('change',function(e){"
              "if(e.target&&e.target.matches&&e.target.matches('[data-mem-pick]'))updateMemSelCount();});"
              "var memSelVis=document.getElementById('mem-select-visible');"
              "if(memSelVis)memSelVis.addEventListener('click',function(){"
              "memCards().forEach(function(c){var box=c.querySelector('[data-mem-pick]');"
              "if(box)box.checked=c.style.display!=='none';});updateMemSelCount();});"
              "var memClear=document.getElementById('mem-clear-sel');"
              "if(memClear)memClear.addEventListener('click',function(){"
              "memCards().forEach(function(c){var box=c.querySelector('[data-mem-pick]');"
              "if(box)box.checked=false;});updateMemSelCount();});"
              "var memBatch=document.getElementById('mem-batch-del');"
              "if(memBatch)memBatch.addEventListener('click',async function(){"
              "var sel=memCards().filter(function(c){"
              "var box=c.querySelector('[data-mem-pick]');return box&&box.checked;});"
              "if(!sel.length)return;"
              "if(!confirm('删除 '+sel.length+' 条记忆？将移除对应音频与文件。'))return;"
              "memBatch.classList.add('busy');"
              "for(var i=0;i<sel.length;i++){"
              "var url=sel[i].getAttribute('data-forget');if(!url)continue;"
              "try{await fetch(url,{credentials:'same-origin',redirect:'manual'});}catch(e){}}"
              "location.href='/?v=memories';});"
              "function fmtTime(s){s=isFinite(s)?Math.max(0,s|0):0;"
              "return Math.floor(s/60)+':'+('0'+(s%60)).slice(-2);}"
              "function bindPlayers(){"
              "document.querySelectorAll('.player').forEach(function(p){"
              "if(p.dataset.bound)return;p.dataset.bound='1';"
              "var audio=p.querySelector('audio'),play=p.querySelector('.play'),"
              "bar=p.querySelector('.bar'),fill=bar&&bar.querySelector('i'),"
              "time=p.querySelector('.time'),dur=parseInt(p.dataset.dur||'0',10)||0;"
              "if(!audio||!play)return;"
              "function showTime(){if(!time)return;"
              "var total=audio.duration&&isFinite(audio.duration)?Math.round(audio.duration):dur;"
              "time.textContent=fmtTime(audio.currentTime)+' / '+fmtTime(total);}"
              "play.addEventListener('click',function(){"
              "document.querySelectorAll('.player audio').forEach(function(a){"
              "if(a!==audio){a.pause();var op=a.closest('.player');"
              "var ob=op&&op.querySelector('.play');if(ob)ob.innerHTML='&#9654;';}});"
              "if(audio.paused){audio.play();play.innerHTML='&#10074;&#10074;';}"
              "else{audio.pause();play.innerHTML='&#9654;';}});"
              "audio.addEventListener('timeupdate',function(){showTime();"
              "var total=audio.duration&&isFinite(audio.duration)?audio.duration:dur;"
              "if(fill&&total)fill.style.width=(100*audio.currentTime/total)+'%';});"
              "audio.addEventListener('loadedmetadata',showTime);"
              "audio.addEventListener('ended',function(){play.innerHTML='&#9654;';"
              "if(fill)fill.style.width='0%';showTime();});"
              "if(bar)bar.addEventListener('click',function(e){"
              "var total=audio.duration&&isFinite(audio.duration)?audio.duration:dur;"
              "if(!total)return;var r=bar.getBoundingClientRect();"
              "audio.currentTime=Math.max(0,Math.min(1,(e.clientX-r.left)/r.width))*total;});"
              "showTime();});}"
              "bindPlayers();"
              "async function downloadBlob(url,name){"
              "var r=await fetch(url,{credentials:'same-origin'});"
              "if(!r.ok)throw new Error('http '+r.status);"
              "var blob=await r.blob();"
              "var u=URL.createObjectURL(blob),a=document.createElement('a');"
              "a.href=u;a.download=name||'download';document.body.appendChild(a);a.click();"
              "a.remove();setTimeout(function(){URL.revokeObjectURL(u);},1500);}"
              "var memGrid=document.getElementById('mem-grid');"
              "if(memGrid)memGrid.addEventListener('click',function(e){"
              "var a=e.target.closest('a[data-dl],a[data-forget]');if(!a)return;"
              "e.preventDefault();"
              "if(a.hasAttribute('data-forget')){"
              "if(!confirm('删除这条记忆及其音频与文件？'))return;"
              "a.classList.add('busy');"
              "fetch(a.href,{credentials:'same-origin',redirect:'manual'}).then(function(){"
              "location.href='/?v=memories';})"
              ".catch(function(){a.classList.remove('busy');alert('删除失败');});"
              "return;}"
              "var name=a.getAttribute('data-dl')||'download';"
              "a.classList.add('busy');"
              "downloadBlob(a.href,name).then(function(){a.classList.remove('busy');})"
              ".catch(function(){a.classList.remove('busy');alert('下载失败');});"
              "});"
              // Tick without rebuilding the ~160 KB root page (that was the lag).
              "function paintRowDone(row,done){"
              "row.classList.toggle('is-done',!!done);"
              "row.dataset.done=done?'1':'0';"
              "row.dataset.mask=done?'1':'0';"
              "var c=row.querySelector('.check');if(c)c.classList.toggle('on',!!done);"
              "var tag=row.querySelector('.tag-open,.tag-done');"
              "if(tag){tag.className=done?'tag-done':'tag-open';"
              "tag.textContent=done?'Done':'Open';}}"
              "function paintSeriesAdvance(row,data){"
              "paintRowDone(row,false);"
              "if(!data||!data.next){if(data&&data.exhausted)row.remove();return;}"
              "var nd=row.querySelector('.next-due');"
              "if(nd)nd.textContent=data.pretty||data.next;"
              "var rep=row.querySelector('.repeat');"
              "if(rep&&data.meta)rep.textContent=data.meta;"
              "var a=row.querySelector('a.check');"
              "if(a&&data.href){a.setAttribute('href',data.href);row.dataset.ticks=data.href;}}"
              "function resortTaskList(list){"
              "if(!list)return;"
              "var rows=[].slice.call(list.querySelectorAll('.task-row'));"
              "rows.sort(function(a,b){"
              "return (a.classList.contains('is-done')?1:0)-(b.classList.contains('is-done')?1:0);});"
              "rows.forEach(function(r){list.appendChild(r);});}"
              "function tickFetch(url){"
              "var u=url+(url.indexOf('?')>=0?'&':'?')+'ajax=1';"
              "return fetch(u,{credentials:'same-origin'});}"
              // Today: every row is an occurrence toggle. Parallel is fine —
              // different dues; same-file races are rare for a single day.
              "async function setTodayAll(wantDone){"
              "var list=document.querySelector('#today-list');"
              "var rows=[].slice.call(document.querySelectorAll('#today-list .task-row[data-ticks]'));"
              "var jobs=[];"
              "for(var r=0;r<rows.length;r++){"
              "var row=rows[r];"
              "if(row.dataset.series==='1')continue;"
              "var url=(row.dataset.ticks||'').split('|')[0],"
              "isDone=row.dataset.done==='1';"
              "if(!url||isDone===wantDone)continue;"
              "jobs.push(tickFetch(url));"
              "paintRowDone(row,wantDone);}"
              "resortTaskList(list);"
              "try{await Promise.all(jobs);}catch(e){}}"
              // Tasks: sequential — two series on one note share a .done file.
              "document.querySelectorAll('#task-tabs [data-task-tab]').forEach(function(b){"
              "b.addEventListener('click',function(){"
              "var tab=b.getAttribute('data-task-tab')||'open';"
              "document.querySelectorAll('#task-tabs [data-task-tab]').forEach(function(x){"
              "x.classList.toggle('on',x===b);});"
              "var open=document.getElementById('task-list-open');"
              "var done=document.getElementById('task-list-done');"
              "var bOpen=document.getElementById('task-bulk-open');"
              "var bDone=document.getElementById('task-bulk-done');"
              "if(open)open.classList.toggle('hidden',tab!=='open');"
              "if(done)done.classList.toggle('hidden',tab!=='done');"
              "if(bOpen)bOpen.classList.toggle('hidden',tab!=='open');"
              "if(bDone)bDone.classList.toggle('hidden',tab!=='done');"
              "});});"
              "async function taskBatchTick(){"
              "var list=document.querySelector('#task-list-open');if(!list)return;"
              "var rows=[].slice.call(list.querySelectorAll('.task-row[data-ticks]'));"
              "var btn=document.querySelector('[data-task-batch=tick]');"
              "if(btn){btn.disabled=true;btn.classList.add('busy');}"
              "try{"
              "for(var i=0;i<rows.length;i++){"
              "var row=rows[i];"
              "if(row.classList.contains('tick-busy'))continue;"
              "var a=row.querySelector('a.check');"
              "var url=(a&&a.getAttribute('href'))||(row.dataset.ticks||'').split('|')[0];"
              "if(!url)continue;"
              "if(row.dataset.series==='1'){"
              "row.classList.add('tick-busy');"
              "try{"
              "var r=await tickFetch(url);"
              "if(r.status===401){alert('未授权');break;}"
              "var data=await r.json();"
              "paintSeriesAdvance(row,data);"
              "}catch(e){alert('更新失败');break;}"
              "finally{row.classList.remove('tick-busy');}"
              "continue;}"
              "if(row.dataset.done==='1')continue;"
              "paintRowDone(row,true);"
              "try{"
              "var r2=await tickFetch(url);"
              "if(r2.status===401){paintRowDone(row,false);alert('未授权');break;}"
              "}catch(e){paintRowDone(row,false);alert('更新失败');break;}"
              "}"
              "resortTaskList(list);"
              "}finally{if(btn){btn.disabled=false;btn.classList.remove('busy');}}"
              "}"
              "async function taskBatchUndoOneshots(){"
              "var list=document.querySelector('#task-list-done');if(!list)return;"
              "var rows=[].slice.call(list.querySelectorAll('.task-row[data-ticks]'));"
              "var jobs=[];"
              "for(var i=0;i<rows.length;i++){"
              "var row=rows[i];"
              "if(row.dataset.series==='1'||row.dataset.ended==='1')continue;"
              "if(row.dataset.done!=='1')continue;"
              "var url=(row.dataset.ticks||'').split('|')[0];"
              "if(!url)continue;"
              "paintRowDone(row,false);"
              "jobs.push(tickFetch(url));}"
              "resortTaskList(list);"
              "try{await Promise.all(jobs);}catch(e){alert('更新失败');}}"
              "document.querySelectorAll('[data-today-all]').forEach(function(b){"
              "b.addEventListener('click',function(){"
              "setTodayAll(b.dataset.todayAll==='done');});});"
              "document.querySelectorAll('[data-task-batch]').forEach(function(b){"
              "b.addEventListener('click',function(){"
              "if(b.dataset.taskBatch==='tick')taskBatchTick();"
              "else if(b.dataset.taskBatch==='undo')taskBatchUndoOneshots();"
              "});});"
              "['#today-list','#task-list-open','#task-list-done'].forEach(function(sel){"
              "var list=document.querySelector(sel);if(!list)return;"
              "function clearCheckPress(){"
              "list.querySelectorAll('a.check.press').forEach(function(x){x.classList.remove('press');});}"
              "list.addEventListener('pointerdown',function(e){"
              "var a=e.target.closest('a.check');"
              "if(!a||!list.contains(a))return;"
              "var row=a.closest('.task-row');"
              "if(row&&row.dataset.series==='1')a.classList.add('press');"
              "});"
              "list.addEventListener('pointerup',clearCheckPress);"
              "list.addEventListener('pointercancel',clearCheckPress);"
              "list.addEventListener('pointerleave',function(e){"
              "if(e.target&&e.target.classList&&e.target.classList.contains('check'))"
              "e.target.classList.remove('press');"
              "},true);"
              "list.addEventListener('click',function(e){"
              "var a=e.target.closest('a.check');"
              "if(!a||!list.contains(a))return;"
              "e.preventDefault();"
              "a.classList.remove('press');"
              "var row=a.closest('.task-row');"
              "if(!row||row.classList.contains('tick-busy')||row.dataset.ended==='1')return;"
              "var url=a.getAttribute('href');if(!url)return;"
              "row.classList.add('tick-busy');"
              "if(row.dataset.series==='1'){"
              "tickFetch(url).then(function(r){"
              "if(r.status===401){alert('未授权');return null;}"
              "return r.json();}).then(function(data){"
              "if(data){"
              "if(data.exhausted){row.remove();return;}"
              "paintSeriesAdvance(row,data);}"
              "})"
              ".catch(function(){alert('更新失败');})"
              ".finally(function(){row.classList.remove('tick-busy');"
              "a.classList.remove('press');});"
              "return;}"
              "var wantDone=row.dataset.done!=='1';"
              "paintRowDone(row,wantDone);"
              "resortTaskList(list);"
              "tickFetch(url).then(function(r){"
              "if(r.status===401){paintRowDone(row,!wantDone);resortTaskList(list);"
              "alert('未授权');}}).catch(function(){"
              "paintRowDone(row,!wantDone);resortTaskList(list);alert('更新失败');"
              "}).finally(function(){row.classList.remove('tick-busy');});"
              "});});"
              "(function(){"
              "var grid=document.getElementById('calGrid'),label=document.getElementById('cal-label'),"
              "agendaTitle=document.getElementById('agendaTitle'),agendaList=document.getElementById('agendaList');"
              "if(!grid)return;"
              "var months=['January','February','March','April','May','June','July','August',"
              "'September','October','November','December'];"
              "var dows=['Su','Mo','Tu','We','Th','Fr','Sa'];"
              "var names=['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];"
              "var parts=(CAL_TODAY||'').split('-');"
              "var viewY=parseInt(parts[0],10)||new Date().getFullYear();"
              "var viewM=(parseInt(parts[1],10)||(new Date().getMonth()+1))-1;"
              "var selected=CAL_TODAY||'';"
              "function pad(n){return n<10?'0'+n:''+n;}"
              "function iso(y,m,d){return y+'-'+pad(m+1)+'-'+pad(d);}"
              "function repeatsOn(dayIso){"
              "var out=[];(CAL_REPEATS||[]).forEach(function(r){"
              "if(!r||!r.freq)return;"
              "if(r.from&&dayIso<r.from)return;if(r.until&&dayIso>r.until)return;"
              "if(r.freq==='monthly'){"
              "var mds=(r.monthdays&&r.monthdays.length)?r.monthdays:"
              "(r.monthday?[r.monthday]:[]);if(!mds.length)return;"
              "var dayN=parseInt(dayIso.slice(8,10),10);var hit=false;"
              "for(var mi=0;mi<mds.length;mi++){if((mds[mi]|0)===dayN){hit=true;break;}}"
              "if(!hit)return;}"
              "else if(r.freq==='yearly'){"
              "var ds=(r.dates&&r.dates.length)?r.dates:[];"
              "if(!ds.length&&r.month&&r.monthday){"
              "ds=[(r.month<10?'0':'')+r.month+'-'+(r.monthday<10?'0':'')+r.monthday];}"
              "if(!ds.length)return;var mmdd=dayIso.slice(5,10);var yhit=false;"
              "for(var yi=0;yi<ds.length;yi++){if(ds[yi]===mmdd){yhit=true;break;}}"
              "if(!yhit)return;}"
              "else if(r.freq==='weekly'){"
              "var map={SU:0,MO:1,TU:2,WE:3,TH:4,FR:5,SA:6};"
              "var days=r.byDay||[];if(!days.length)return;"
              "var p=dayIso.split('-');var wd=new Date(+p[0],+p[1]-1,+p[2]).getDay();"
              "var ok=false;for(var i=0;i<days.length;i++){if(map[days[i]]===wd){ok=true;break;}}"
              "if(!ok)return;}"
              "else if(r.freq!=='daily')return;"
              "var times=r.times&&r.times.length?r.times:[''];"
              "times.forEach(function(t){out.push({d:dayIso,t:t||'',title:r.title||'',file:r.file||''});});"
              "});return out;}"
              "function eventsOn(dayIso){"
              "var rows=(CAL_EVENTS||[]).filter(function(e){return e.d===dayIso;})"
              ".concat(repeatsOn(dayIso));"
              "rows.sort(function(a,b){return String(a.t||'').localeCompare(String(b.t||''));});"
              "return rows;}"
              "function markedDays(){var s={};(CAL_EVENTS||[]).forEach(function(e){"
              "if(e.d&&e.d.indexOf(viewY+'-'+pad(viewM+1))===0)s[parseInt(e.d.slice(8,10),10)]=1;});"
              "var dim=new Date(viewY,viewM+1,0).getDate();"
              "for(var day=1;day<=dim;day++){var dayIso=iso(viewY,viewM,day);"
              "if(repeatsOn(dayIso).length)s[day]=1;}"
              "return s;}"
              "function renderAgenda(){"
              "if(!selected){agendaTitle.textContent='';agendaList.innerHTML='';return;}"
              "var p=selected.split('-'),y=+p[0],m=+p[1]-1,d=+p[2];"
              "var dow=new Date(y,m,d).getDay();"
              "agendaTitle.textContent=names[dow]+' '+d+' '+months[m].slice(0,3);"
              "var rows=eventsOn(selected);"
              "if(!rows.length){agendaList.innerHTML=\"<p class=empty>这一天没有带日期的安排。</p>\";return;}"
              "function h(s){return String(s==null?'':s).replace(/[&<>\"']/g,function(c){"
              "return ({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'})[c];});}"
              "agendaList.innerHTML=rows.map(function(r){"
              "return \"<div class=agenda-row><div class=time>\"+h(r.t||'全天')+"
              "\"</div><div><div class=t>\"+h(r.title)+\"</div><div class=m>Memory #\"+h(r.file)+"
              "\"</div></div><span class=badge>calendar</span></div>\";}).join('');}"
              "function renderMonth(){"
              "label.textContent=months[viewM]+' '+viewY;"
              "grid.innerHTML='';"
              "dows.forEach(function(d){var el=document.createElement('div');el.className='dow';"
              "el.textContent=d;grid.appendChild(el);});"
              "var first=new Date(viewY,viewM,1).getDay(),dim=new Date(viewY,viewM+1,0).getDate();"
              "var marks=markedDays();"
              "for(var i=0;i<first;i++){var blank=document.createElement('div');grid.appendChild(blank);}"
              "for(var day=1;day<=dim;day++){"
              "var cell=document.createElement('div'),dayIso=iso(viewY,viewM,day);"
              "cell.className='day'+(dayIso===selected?' sel':'');"
              "cell.appendChild(document.createTextNode(String(day)));"
              "if(marks[day]){var dot=document.createElement('span');dot.className='dot';cell.appendChild(dot);}"
              "cell.addEventListener('click',function(isoDay){return function(){"
              "selected=isoDay;renderMonth();renderAgenda();};}(dayIso));"
              "grid.appendChild(cell);}}"
              "document.getElementById('cal-prev').addEventListener('click',function(){"
              "viewM--;if(viewM<0){viewM=11;viewY--;}renderMonth();});"
              "document.getElementById('cal-next').addEventListener('click',function(){"
              "viewM++;if(viewM>11){viewM=0;viewY++;}renderMonth();});"
              "document.getElementById('jumpToday').addEventListener('click',function(){"
              "if(!CAL_TODAY)return;var p=CAL_TODAY.split('-');"
              "viewY=+p[0];viewM=+p[1]-1;selected=CAL_TODAY;renderMonth();renderAgenda();});"
              "renderMonth();renderAgenda();"
              "})();"
              "</script></body>");
    // The page reflects mutable state (notes, ticked actions), and the browser
    // would otherwise serve a cached copy after a change. This matters most for
    // the tick/forget redirects, which land right back on this page.
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.sendHeader("Pragma", "no-cache");
    uint32_t tSend = millis();
    server.send(200, "text/html; charset=utf-8", html);
    cachedRootHtml = html;
    cachedRootAt = millis();
    uint32_t took = millis() - tGen;
    // Page build plus transfer time. Worth logging: this is the request that blocks
    // the UI for a second or more when it coincides with a panel refresh, and the
    // numbers are what tell whether the cost is in building the HTML or in the
    // socket.
    if (took > 200) {
        Serial.printf("[web] / %u bytes, cards %lu ms, build %lu ms, total %lu ms\n",
                      (unsigned)html.length(),
                      (unsigned long)(tAfterCards - tCards),
                      (unsigned long)(tSend - tGen),
                      (unsigned long)took);
    }
}

// ---------------------------------------------------------------- SD backup over Wi-Fi
//
// Card stays in the ESP32: the Mac pulls /fieldnote via token-gated endpoints,
// then encrypts into a private GitHub repo (see docs/SD卡备份.md). No path
// traversal; only files under /fieldnote, one directory level deep.

static bool backupRelOk(const char *rel) {
    if (!rel || !rel[0] || rel[0] == '/' || strstr(rel, "..")) return false;
    for (const char *p = rel; *p; ++p) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '.' || c == '-' || c == '_')
            continue;
        return false;
    }
    return true;
}

// Lists files under absDir. relPrefix is "" for /fieldnote root, or "calendar".
// Recurses only one level (box folders), matching the on-card layout.
static void backupListDir(String &out, const char *absDir, const char *relPrefix,
                          bool allowSubdirs) {
    File dir = SD_MMC.open(absDir);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }
    File entry = dir.openNextFile();
    while (entry) {
        const char *nm = entry.name();
        const char *base = nm;
        const char *slash = strrchr(nm, '/');
        if (slash && slash[1]) base = slash + 1;
        if (!strcmp(base, ".") || !strcmp(base, "..")) {
            entry.close();
            entry = dir.openNextFile();
            continue;
        }
        if (entry.isDirectory()) {
            if (allowSubdirs && backupRelOk(base)) {
                char childAbs[96];
                char childRel[64];
                snprintf(childAbs, sizeof(childAbs), "%s/%s", absDir, base);
                if (relPrefix && relPrefix[0])
                    snprintf(childRel, sizeof(childRel), "%s/%s", relPrefix, base);
                else
                    snprintf(childRel, sizeof(childRel), "%s", base);
                entry.close();
                backupListDir(out, childAbs, childRel, false);
                entry = dir.openNextFile();
                continue;
            }
            entry.close();
            entry = dir.openNextFile();
            continue;
        }
        if (relPrefix && relPrefix[0]) {
            out += relPrefix;
            out += '/';
        }
        out += base;
        out += '\n';
        entry.close();
        entry = dir.openNextFile();
        delay(0);
    }
    dir.close();
}

static void handleBackupManifest() {
    if (!tokenOk()) {
        denyAccess();
        return;
    }
    portalTouch();
    String body;
    body.reserve(4096);
    backupListDir(body, "/fieldnote", "", true);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "text/plain; charset=utf-8", body);
    Serial.printf("[web] backup manifest %u bytes\n", (unsigned)body.length());
}

static void handleBackupFile() {
    if (!tokenOk()) {
        denyAccess();
        return;
    }
    portalTouch();
    String rel = server.arg("p");
    if (!backupRelOk(rel.c_str())) {
        server.send(400, "text/plain", "bad path");
        return;
    }
    char path[96];
    snprintf(path, sizeof(path), "/fieldnote/%s", rel.c_str());
    File f = SD_MMC.open(path, FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        server.send(404, "text/plain", "not found");
        return;
    }
    const char *base = rel.c_str();
    const char *slash = strrchr(base, '/');
    if (slash && slash[1]) base = slash + 1;
    const char *type = "application/octet-stream";
    if (rel.endsWith(".wav")) type = "audio/wav";
    else if (rel.endsWith(".txt")) type = "text/plain; charset=utf-8";
    else if (rel.endsWith(".json") || rel.endsWith(".meta.json"))
        type = "application/json; charset=utf-8";

    size_t fileSize = f.size();
    server.sendHeader("Content-Disposition",
                      String("attachment; filename=\"") + base + "\"");
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(fileSize);
    server.send(200, type, "");
    WiFiClient client = server.client();
    uint8_t buf[1024];
    size_t left = fileSize;
    while (left && client.connected()) {
        size_t chunk = left > sizeof(buf) ? sizeof(buf) : left;
        int n = f.read(buf, chunk);
        if (n <= 0) break;
        size_t off = 0;
        while (off < (size_t)n && client.connected()) {
            size_t w = client.write(buf + off, (size_t)n - off);
            if (!w) break;
            off += w;
        }
        if (off < (size_t)n) break;
        left -= (size_t)n;
        delay(0);
    }
    f.close();
}

// Streams a card file. Serves both the audio player and the download links.
//
// HTML5 <audio> (especially Safari / Chrome on phones) sends Range and expects
// 206 + Accept-Ranges. Ignoring Range and dumping the whole multi-MB WAV made
// Setup「未完成录音」look unplayable: the control sat at 0:00 until the full
// download finished, or failed outright.
static void handleFile() {
    if (!tokenOk()) { denyAccess(); return; }
    portalTouch();
    String name = server.arg("f");
    char path[80];
    if (!name.length() || !resolveNoteFile(name.c_str(), path, sizeof(path))) {
        server.send(404, "text/plain", "not found");
        return;
    }
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) {
        server.send(404, "text/plain", "cannot open");
        return;
    }

    const char *type = "application/octet-stream";
    if (name.endsWith(".wav")) type = "audio/wav";
    else if (name.endsWith(".txt")) type = "text/plain; charset=utf-8";
    else if (name.endsWith(".json")) type = "application/json; charset=utf-8";

    if (server.uri() == "/download") {
        server.sendHeader("Content-Disposition", "attachment; filename=\"" + name + "\"");
    }

    const size_t fileSize = f.size();
    size_t start = 0;
    size_t end = fileSize ? fileSize - 1 : 0;
    bool partial = false;
    if (fileSize && server.hasHeader("Range")) {
        String range = server.header("Range");
        // Only the simple form browsers use for media: bytes=START-END / START-
        if (range.startsWith("bytes=") && range.indexOf(',') < 0) {
            String spec = range.substring(6);
            int dash = spec.indexOf('-');
            if (dash >= 0) {
                String a = spec.substring(0, dash);
                String b = spec.substring(dash + 1);
                size_t rs = a.length() ? (size_t)a.toInt() : 0;
                size_t re = b.length() ? (size_t)b.toInt() : (fileSize - 1);
                if (rs < fileSize && re >= rs) {
                    start = rs;
                    end = re >= fileSize ? fileSize - 1 : re;
                    partial = true;
                } else {
                    server.sendHeader("Content-Range",
                                      "bytes */" + String((unsigned)fileSize));
                    f.close();
                    server.send(416, "text/plain", "range not satisfiable");
                    return;
                }
            }
        }
    }

    const size_t len = fileSize ? (end - start + 1) : 0;
    server.sendHeader("Accept-Ranges", "bytes");
    server.sendHeader("Cache-Control", "no-store");
    if (partial) {
        server.sendHeader("Content-Range",
                          "bytes " + String((unsigned)start) + "-" +
                              String((unsigned)end) + "/" +
                              String((unsigned)fileSize));
    }
    // Empty send() writes headers (with Content-Length from setContentLength);
    // the body is then pushed in chunks so a 3 MB WAV never sits in RAM.
    server.setContentLength(len);
    server.send(partial ? 206 : 200, type, "");
    if (len) {
        f.seek(start);
        WiFiClient client = server.client();
        uint8_t buf[1024];
        size_t left = len;
        while (left && client.connected()) {
            size_t chunk = left > sizeof(buf) ? sizeof(buf) : left;
            int n = f.read(buf, chunk);
            if (n <= 0) break;
            size_t off = 0;
            while (off < (size_t)n && client.connected()) {
                size_t w = client.write(buf + off, (size_t)n - off);
                if (!w) break;
                off += w;
            }
            if (off < (size_t)n) break;
            left -= (size_t)n;
            delay(0);
        }
    }
    f.close();
}

// Toggles one rrule-instance completion (keyed by due ISO).
//
// The phone/desktop UI uses fetch() and paints the row immediately; those
// callers pass ajax=1 and get a tiny 204. Plain link clicks still 303 back to
// the view so a browser without JS keeps working.
static void handleTick() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    String base = server.arg("f");
    Kind kind = kindFromKey(server.arg("k").c_str());
    String due = server.arg("d");
    bool series = server.hasArg("series");
    int ruleIdx = server.hasArg("ri") ? server.arg("ri").toInt() : -1;
    char nextDue[20] = "";
    char nextMeta[96] = "";
    char nextPretty[48] = "";
    bool ok = false;
    if (base.length() && due.length()) {
        if (series) {
            // Advance one occurrence: mark current done, never toggle off.
            ok = markOccurrenceDone(base.c_str(), kind, due.c_str());
            const IndexNote *it = indexNoteByFile(base.c_str());
            const RruleIndex *rr =
                (it && ruleIdx >= 0) ? indexRuleAt(it, ruleIdx) : nullptr;
            if (rr && indexRuleFirstOpenDue(rr, base.c_str(), kind, nextDue, sizeof(nextDue),
                                            4000)) {
                ruleSeriesMeta(rr, nextMeta, sizeof(nextMeta));
                String pretty = prettyDateTime(nextDue, true);
                strncpy(nextPretty, pretty.length() ? pretty.c_str() : nextDue,
                        sizeof(nextPretty) - 1);
            }
            Serial.printf("[web] series tick %s @ %s -> %s next=%s\n", base.c_str(),
                          due.c_str(), ok ? "ok" : "failed",
                          nextDue[0] ? nextDue : "-");
        } else {
            ok = toggleOccurrence(base.c_str(), kind, due.c_str());
            Serial.printf("[web] tick %s @ %s -> %s\n", base.c_str(), due.c_str(),
                          ok ? "ok" : "failed");
        }
    }
    server.sendHeader("Cache-Control", "no-store");
    if (server.hasArg("ajax")) {
        if (series) {
            String json = "{\"ok\":";
            json += ok ? "1" : "0";
            json += ",\"series\":1,\"done\":0";
            if (nextDue[0]) {
                json += ",\"next\":";
                json += jsString(nextDue);
                json += ",\"pretty\":";
                json += jsString(nextPretty);
                json += ",\"meta\":";
                json += jsString(nextMeta);
                String href = "/tick?f=";
                href += base;
                href += "&k=";
                href += kindKey(kind);
                href += "&d=";
                href += nextDue;
                href += "&v=tasks&series=1&ri=";
                href += String(ruleIdx);
                json += ",\"href\":";
                json += jsString(href.c_str());
            } else {
                json += ",\"next\":\"\",\"exhausted\":1";
            }
            json += "}";
            server.send(200, "application/json; charset=utf-8", json);
            return;
        }
        server.send(204);
        return;
    }
    String view = server.arg("v");
    if (!view.length()) view = "today";
    String back = "/?v=";
    back += view;
    server.sendHeader("Location", back);
    server.send(303);
}

// Removes a note and all of its files.
static void handleForget() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    String base = server.arg("f");
    Kind kind = kindFromKey(server.arg("k").c_str());
    if (base.length()) {
        int n = deleteNote(base.c_str(), kind);
        if (n < 0) {
            Serial.printf("[web] forget %s INCOMPLETE: only %d file(s) removed\n",
                          base.c_str(), -n);
        } else {
            Serial.printf("[web] forget %s removed %d file(s)\n", base.c_str(), n);
        }
    }
    String view = server.arg("v");
    if (!view.length()) view = "memories";
    String back = "/?v=";
    back += view;
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", back);
    server.send(303);
}

// Stages one interrupted notes/tmpNNN.wav into pending/ for ASR+LLM.
static void handleTmpStage() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    String base = server.arg("f");
    if (base.length() && !strncmp(base.c_str(), "tmp", 3)) {
        char pending[24] = "";
        int serial = stageTempRecording(base.c_str(), pending, sizeof(pending));
        if (serial > 0) {
            Serial.printf("[web] staged %s -> %s\n", base.c_str(), pending);
        } else {
            Serial.printf("[web] stage %s failed\n", base.c_str());
        }
    }
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", "/?v=setup");
    server.send(303);
}

// Deletes one interrupted tmp recording.
static void handleTmpForget() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    String base = server.arg("f");
    if (base.length() && !strncmp(base.c_str(), "tmp", 3)) {
        int n = deleteNote(base.c_str(), Kind::Note);
        Serial.printf("[web] tmp forget %s removed %d\n", base.c_str(), n);
    }
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", "/?v=setup");
    server.send(303);
}

static bool restartPending = false;

// Saves a network into the chosen slot and switches to it immediately. No reboot:
// the page is served from this device, so restarting would drop the connection
// the user is on.
//
// An empty password keeps the existing one, so editing an SSID spelling mistake
// does not require retyping the password. A brand-new slot with an empty
// password is treated as an open network.
static void handleWifi() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    String slotArg = server.arg("slot");
    ssid.trim();
    int slot = slotArg.length() ? slotArg.toInt() : 0;
    if (slot < 0 || slot >= kMaxWifiProfiles) slot = 0;

    if (ssid.length()) {
        if (!pass.length()) {
            WifiProfile old;
            if (wifiGetProfile(slot, &old)) pass = old.pass;
        }
        wifiSetProfile(slot, ssid.c_str(), pass.c_str());
        Serial.printf("[wifi] saved \"%s\" into slot %d\n", ssid.c_str(), slot);
        // Adopt it right away so saving and connecting are one action.
        netUseProfile(slot);
    }
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", "/?v=setup");
    server.send(303);
}

// Deletes one saved network without touching the others.
static void handleClearProfile() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    int idx = server.arg("i").toInt();
    if (idx >= 0 && idx < kMaxWifiProfiles) {
        WifiProfile wp;
        // Read before clearing so the log names what was removed.
        if (wifiGetProfile(idx, &wp)) {
            Serial.printf("[wifi] deleted slot %d \"%s\"\n", idx, wp.ssid);
        }
        wifiSetProfile(idx, "", "");
    }
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", "/?v=setup");
    server.send(303);
}

// Switches the active network without touching the saved password.
static void handleUseProfile() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    int idx = server.arg("i").toInt();
    bool ok = netUseProfile(idx);
    Serial.printf("[web] use profile %d -> %s\n", idx, ok ? "ok" : "empty slot");
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", "/?v=setup");
    server.send(303);
}

// Stores the API key, or clears the override when the field is empty.
static void handleApiKey() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    String key = server.arg("key");
    key.trim();
    apiKeySet(key.c_str());
    Serial.printf("[web] api key %s\n", key.length() ? "updated" : "cleared");
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", "/?v=setup");
    server.send(303);
}

// Rotates the access token and sends the browser to the new ?t= URL so the
// session is not locked out of the page that just invalidated itself.
static void handleRotate() {
    if (!tokenOk()) { denyAccess(); return; }
    if (!sameSiteRequest()) { denyAccess(); return; }
    portalTouch();
    invalidateRootCache();
    netRotateToken();
    String loc = "/?t=";
    loc += accessToken;
    loc += "&v=setup";
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Location", loc);
    server.send(303);
}

static void startServer() {
    if (running) return;
    tokenBegin();
    // Register the request headers this server reads.
    //
    // WebServer only stores headers that were named here, and hasHeader() returns
    // false for anything else. Without this the cookie check silently failed: the
    // browser sent the token back correctly, the server never parsed it, and every
    // reload after the first was rejected with a 401. Sec-Fetch-Site is registered
    // for the same reason, so the cross-site guard can see it.
    // Range: HTML5 audio seeking. Origin/Referer: sameSiteRequest() fallback
    // when Sec-Fetch-Site is absent (older WebViews).
    static const char *kHeaders[] = {"Cookie", "Sec-Fetch-Site", "Range", "Origin",
                                     "Referer"};
    server.collectHeaders(kHeaders, sizeof(kHeaders) / sizeof(kHeaders[0]));
    server.on("/", HTTP_GET, handleRoot);
    server.on("/wifi", HTTP_POST, handleWifi);
    server.on("/use", HTTP_GET, handleUseProfile);
    server.on("/clear", HTTP_GET, handleClearProfile);
    server.on("/apikey", HTTP_POST, handleApiKey);
    server.on("/rotate", HTTP_GET, handleRotate);
    // Audio playback and downloads share one handler; the URI decides whether
    // the response is inline or an attachment.
    server.on("/audio", HTTP_GET, handleFile);
    server.on("/download", HTTP_GET, handleFile);
    server.on("/backup/manifest", HTTP_GET, handleBackupManifest);
    server.on("/backup/file", HTTP_GET, handleBackupFile);
    server.on("/forget", HTTP_GET, handleForget);
    server.on("/tmp/stage", HTTP_GET, handleTmpStage);
    server.on("/tmp/forget", HTTP_GET, handleTmpForget);
    server.on("/tick", HTTP_GET, handleTick);
    server.begin();
    running = true;
}

// ---------------------------------------------------------------- probing
//
// Finding a known network without spending a minute on it.
//
// The original boot path called begin() once per saved slot and waited six
// seconds each, which is five attempts to learn something one scan already
// answers. Worse, a failed attempt is expensive: the radio transmits probe
// requests and waits out an association timeout, where a scan is passive
// listening on each channel and returns in under two seconds.
//
// This matters because of a hardware limit worth stating plainly. iOS and
// Android both keep hunting for known networks at no perceptible cost by
// offloading the scan and the SSID match to the radio, waking the CPU only on a
// hit. The ESP32-S3 exposes no scheduled-scan API (esp_wifi.h has no
// sched_scan), so every scan here is blocking and costs CPU time as well as
// radio time. There is no way to run this in the background. The only lever is
// to scan rarely, which is what the backoff in main.cpp does.

// Scans once and returns the slot of a saved network that is in range, or -1.
//
// 120 ms per channel rather than the 300 ms default: a normal AP answers the
// first probe request, so the extra dwell only helps a badly congested channel.
// Across thirteen channels that is roughly 1.6 s instead of 4 s.
// Test aid: pretend none of the saved networks are in range.
//
// Toggling this makes probe results report no match while every credential stays
// untouched, which is the only way to exercise the "took the device somewhere
// else" path without wiping real settings and then having to re-enter them by
// hand. It only gates the match step: the scan still runs, so the timing and the
// sleep behaviour under test are the real ones.
//
// RTC memory, not plain RAM: the device deep-sleeps between probes, and a normal
// static would come back false after the first sleep and silently end the test.
RTC_DATA_ATTR static bool pretendOutOfRange = false;

// Optional expiry, in probe wakes. Lets a test run unaided: set the device
// "away", then leave it alone and watch it find the network again on its own
// after N wakes. Without this, ending the simulation requires a serial session,
// which is not available while the device is asleep.
RTC_DATA_ATTR static int pretendWakesLeft = 0;

void netPretendOutOfRange(bool on) {
    pretendOutOfRange = on;
    pretendWakesLeft = 0;
    Serial.printf("[wifi] pretend out of range: %s\n", on ? "on" : "off");
}

// Same, but clears itself after `wakes` probe cycles.
void netPretendOutOfRangeFor(int wakes) {
    pretendOutOfRange = true;
    pretendWakesLeft = wakes;
    Serial.printf("[wifi] pretend out of range for %d wake(s)\n", wakes);
}

// Scans once and fills `slots` with every saved network that is in range, active
// slot first. Returns how many were found, or -1 when there is nothing to try.
//
// This replaces a version that stopped at the first SSID match and returned it. That
// was wrong for the common multi-network case: with the office network in range but
// its password changed, the device retried that one slot forever and never tried the
// home network sitting right beside it. Probing has to answer "which of my networks
// are reachable", not "is my first network reachable".
static int savedProfileCount() {
    int saved = 0;
    for (int i = 0; i < kMaxWifiProfiles; i++) {
        WifiProfile tmp;
        if (wifiGetProfile(i, &tmp)) saved++;
    }
    return saved;
}

// Turns a finished scan of `n` networks into the list of saved slots in range.
// Shared by the blocking probe and the background one so both rank identically.
static int matchScan(int n, int saved, int *slots, int maxSlots) {
    // Count down the simulated outage. Done after the scan so the scan itself is
    // a real one, and before matching so the final wake of the run is the one
    // that reconnects -- which is the behaviour being tested.
    if (pretendOutOfRange && pretendWakesLeft > 0) {
        pretendWakesLeft--;
        if (pretendWakesLeft == 0) {
            pretendOutOfRange = false;
            Serial.println("[wifi] simulated outage ended");
        }
    }

    int found = 0;
    if (n > 0 && !pretendOutOfRange) {
        // Active slot first, then ascending. Order matters because the first success
        // wins: the user's current network should not lose to slot 5 just because 5
        // happens to be listed earlier.
        int active = wifiActiveProfile();
        for (int pass = 0; pass < 2 && found < maxSlots; pass++) {
            for (int slot = 0; slot < kMaxWifiProfiles && found < maxSlots; slot++) {
                if (pass == 0 && slot != active) continue;
                if (pass == 1 && slot == active) continue;
                WifiProfile p;
                if (!wifiGetProfile(slot, &p)) continue;
                for (int i = 0; i < n; i++) {
                    if (WiFi.SSID(i) == p.ssid) {
                        slots[found++] = slot;
                        break;
                    }
                }
            }
        }
    }
    Serial.printf("[wifi] probe: %d/%d profiles, %d network(s) visible, %d in range%s\n",
                  saved, kMaxWifiProfiles, n, found,
                  pretendOutOfRange ? " (pretend out of range)" : "");
    WiFi.scanDelete();
    return found;
}

int netProbeAll(int *slots, int maxSlots) {
    if (!slots || maxSlots <= 0) return -1;
    netReconnectCancel();

    int saved = savedProfileCount();
    if (saved == 0) {
        Serial.println("[wifi] probe: no saved profiles (store not open?)");
        return -1;
    }

    WiFi.scanDelete();
    int n = WiFi.scanNetworks(/*async*/ false, /*hidden*/ false,
                              /*passive*/ false, /*max_ms_per_chan*/ 120);
    return matchScan(n, saved, slots, maxSlots);
}

// Single-slot convenience wrapper, kept for the console diagnostics.
int netProbeKnown() {
    int slots[kMaxWifiProfiles];
    int n = netProbeAll(slots, kMaxWifiProfiles);
    return n > 0 ? slots[0] : -1;
}

// Probes once and tries every reachable saved network until one connects.
//
// Returns true when a connection is up. Each candidate costs at most 8 s, but a
// rejected passphrase is detected within about a second (see netConnectSlot), so the
// realistic worst case for a pool of wrong passwords is a few seconds rather than
// half a minute.
bool netConnectAny() {
    int slots[kMaxWifiProfiles];
    int n = netProbeAll(slots, kMaxWifiProfiles);
    if (n <= 0) return false;
    for (int i = 0; i < n; i++) {
        if (netConnectSlot(slots[i])) {
            Serial.printf("[wifi] connected on slot %d after %d attempt(s)\n",
                          slots[i], i + 1);
            return true;
        }
    }
    Serial.printf("[wifi] all %d reachable network(s) failed\n", n);
    return false;
}

// Starts a station connection with the driver's own retry disabled.
//
// Every connect path must go through here. WiFi.begin() reinstates the default
// auto-reconnect, and with it the driver retries a rejected passphrase continuously:
// measured 88 disconnect events within seconds, each a full 4-way handshake. That
// spends power on a connection that cannot succeed and floods the event handler at
// the expense of the main loop. The single retry path is the periodic recheck in
// loop(); letting the driver add its own on top is worse than useless.
static void beginStation() {
    WiFi.setAutoReconnect(false);
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
}

// ------------------------------------------------- background reconnect
//
// The same probe-then-try-each-slot walk as netConnectAny(), cut into steps that
// each return at once.
//
// netConnectAny() holds the caller for the whole scan and association: measured
// 5.1 s from loop() with the router in range, and about 3 s every 20 s for as long
// as no known network is around. Keys are not read during that time, so a press
// landing in it looked like a dead button. Run from loop(), this version never
// holds it for more than a few milliseconds.
enum class Bg : uint8_t { Idle, Scanning, Settling, Connecting };
static Bg bg = Bg::Idle;
static int bgSlots[kMaxWifiProfiles];
static int bgCount = 0, bgIndex = 0, bgSaved = 0;
static uint32_t bgAt = 0;

bool netReconnectBusy() { return bg != Bg::Idle; }

// Abandons a background attempt so a blocking Wi-Fi call can take the radio.
void netReconnectCancel() {
    if (bg == Bg::Idle) return;
    if (bg == Bg::Scanning) {
        // A scan cannot be started while one is running; it ends within ~2 s.
        uint32_t until = millis() + 4000;
        while (WiFi.scanComplete() == WIFI_SCAN_RUNNING && (int32_t)(until - millis()) > 0) {
            delay(20);
        }
        WiFi.scanDelete();
    }
    bg = Bg::Idle;
}

static bool bgBeginSlot() {
    while (bgIndex < bgCount) {
        WifiProfile p;
        if (wifiGetProfile(bgSlots[bgIndex], &p)) {
            savedSsid = p.ssid;
            savedPass = p.pass;
            WiFi.disconnect(false, false);
            bgAt = millis();
            bg = Bg::Settling;
            return true;
        }
        bgIndex++;
    }
    Serial.printf("[wifi] all %d reachable network(s) failed\n", bgCount);
    bg = Bg::Idle;
    return false;
}

void netReconnectStart() {
    if (bg != Bg::Idle) return;
    bgSaved = savedProfileCount();
    if (bgSaved == 0) return;
    WiFi.scanDelete();
    int r = WiFi.scanNetworks(/*async*/ true, /*hidden*/ false,
                              /*passive*/ false, /*max_ms_per_chan*/ 120);
    if (r == WIFI_SCAN_FAILED) {
        Serial.println("[wifi] background scan did not start");
        return;
    }
    bgAt = millis();
    bg = Bg::Scanning;
}

// One step. Returns 1 the moment a connection comes up, -1 when the attempt ends
// without one, 0 otherwise (idle or still working).
int netReconnectTick() {
    switch (bg) {
    case Bg::Idle:
        return 0;
    case Bg::Scanning: {
        int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) {
            if (millis() - bgAt < 10000) return 0;
            Serial.println("[wifi] background scan timed out");
            WiFi.scanDelete();
            bg = Bg::Idle;
            return -1;
        }
        bgCount = matchScan(n, bgSaved, bgSlots, kMaxWifiProfiles);
        bgIndex = 0;
        if (bgCount <= 0) {
            bg = Bg::Idle;
            return -1;
        }
        return bgBeginSlot() ? 0 : -1;
    }
    case Bg::Settling:
        // Same pause netConnectSlot() takes after the disconnect.
        if (millis() - bgAt < 120) return 0;
        // Clear the previous reason so a stale rejection cannot abort this attempt.
        lastReason = 0;
        beginStation();
        bgAt = millis();
        bg = Bg::Connecting;
        return 0;
    case Bg::Connecting:
        if (linkUp()) {
            wifiSetActive(bgSlots[bgIndex]);
            startServer();
            Serial.printf("[wifi] connected on slot %d after %d attempt(s)\n",
                          bgSlots[bgIndex], bgIndex + 1);
            bg = Bg::Idle;
            return 1;
        }
        if (lastReason == 2 || lastReason == 14 || lastReason == 15) {
            Serial.printf("[wifi] \"%s\" rejected (reason=%u), moving on\n",
                          savedSsid.c_str(), (unsigned)lastReason);
            WiFi.disconnect(false, false);
        } else if (millis() - bgAt < 8000) {
            return 0;
        }
        bgIndex++;
        return bgBeginSlot() ? 0 : -1;
    }
    return 0;
}

// ------------------------------------------------------------ MAC diagnostics
//
// Lets the station run under a different MAC without reflashing.
//
// Purpose is diagnosis, not anonymity: when an AP rejects a station the reason code
// looks identical whether the passphrase is wrong or the AP is refusing this client,
// so the only way to separate the two from the device side is to present a different
// address and see whether the behaviour changes. Stored in NVS so it survives the
// reboot that applying it requires.

static uint8_t macOverride[6] = {0};
static bool macOverrideSet = false;

// Consecutive attempts that ended in an authentication-style rejection.
//
// Reason 2/14/15 are what an AP sends both for a wrong passphrase and for a client
// it has decided to refuse, so the count alone proves nothing. It is still worth
// noticing: on a network that used to work, a run of these is the signature of the
// AP blocking this station rather than of a bad password, and that is the case the
// MAC override exists to test. Reset on any successful association.
static int authRejects = 0;
static bool authHintPrinted = false;

static void noteAuthReject(const char *ssid) {
    authRejects++;
    // Three in a row is past a transient. Only say it once per boot: repeating it on
    // every retry would bury the lines that do change.
    if (authRejects >= 3 && !authHintPrinted) {
        authHintPrinted = true;
        Serial.println("[wifi] the AP keeps rejecting the handshake, not the range");
        Serial.println("[wifi] if the passphrase is certainly right, the AP is "
                       "refusing this station; 'M auto' then 'Rb' swaps the MAC to test it");
    }
}

static void clearAuthRejects() {
    authRejects = 0;
}

static void loadMacOverride() {
    Preferences p;
    if (!p.begin("fieldnote", true)) return;
    size_t len = p.getBytesLength("macOv");
    if (len == 6) p.getBytes("macOv", macOverride, 6);
    p.end();
    macOverrideSet = (len == 6);
}

// Applies the stored override, if any, once the driver exists but before it starts.
//
// esp_wifi_set_mac() only takes effect while the interface is stopped. Arduino's
// WiFi.mode(WIFI_STA) both initialises and starts it, so the sequence has to be:
// bring the mode up (allocate the interface), stop it, set the MAC, start it again.
// Calling set_mac before the mode exists fails, and calling it without the stop in
// between is silently ignored -- which is what made the first version appear to do
// nothing at all.
static void applyMacOverride() {
    loadMacOverride();
    if (!macOverrideSet) return;

    // Legal station address: unicast (bit 0 clear) and locally administered (bit 1
    // set). The driver rejects anything else and keeps the burned-in MAC.
    uint8_t m[6];
    memcpy(m, macOverride, 6);
    m[0] = (uint8_t)((m[0] & 0xFC) | 0x02);

    WiFi.mode(WIFI_STA);
    esp_wifi_stop();
    esp_err_t err = esp_wifi_set_mac(WIFI_IF_STA, m);
    esp_wifi_start();
    delay(100);

    if (err == ESP_OK) {
        Serial.printf("[wifi] MAC override active: %02X:%02X:%02X:%02X:%02X:%02X (reports %s)\n",
                      m[0], m[1], m[2], m[3], m[4], m[5],
                      WiFi.macAddress().c_str());
    } else {
        Serial.printf("[wifi] MAC override rejected: err=0x%x\n", (int)err);
    }
}

void netSetMacOverride(const char *mac) {
    Preferences p;
    if (!mac || !mac[0] || !strcmp(mac, "off") || !strcmp(mac, "clear")) {
        p.begin("fieldnote", false);
        p.remove("macOv");
        p.end();
        macOverrideSet = false;
        Serial.println("[wifi] MAC override cleared, reboot to restore");
        return;
    }

    // "M auto" derives the address instead of asking for one.
    //
    // A typed address has to be unique on the LAN and has to be a legal local
    // address, and getting that wrong shows up much later as a duplicate-address
    // conflict. Deriving it from the burned-in address keeps it stable for this
    // device while still being a different address than the one the AP blocked:
    // the low three bytes are kept so two devices cannot collide, and the OUI is
    // replaced with the locally-administered range.
    uint8_t v[6];
    if (!strcmp(mac, "auto")) {
        uint8_t base[6] = {0};
        esp_read_mac(base, ESP_MAC_WIFI_STA);
        // Locally-administered OUI (0x02, no vendor), then the burned-in address's
        // last three bytes kept in place so two of these devices never collide, and
        // the two middle bytes taken from a hash of the full burned address. Copying
        // four bytes from base+3 would run one past the end of the array; that read
        // produced a trailing 0x00 and would differ between builds.
        uint16_t h = (uint16_t)(base[0] << 8 | base[1]) ^ (uint16_t)(base[2] << 8 | base[3]) ^
                     (uint16_t)(base[4] << 8 | base[5]);
        v[0] = 0x02;
        v[1] = (uint8_t)(h >> 8);
        v[2] = (uint8_t)h;
        v[3] = base[3];
        v[4] = base[4];
        v[5] = base[5];
    } else {
        unsigned w[6];
        if (sscanf(mac, "%x:%x:%x:%x:%x:%x", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5]) != 6) {
            Serial.println("usage: M aa:bb:cc:dd:ee:ff   (M auto derives one, M clears)");
            return;
        }
        for (int i = 0; i < 6; i++) v[i] = (uint8_t)w[i];
    }

    memcpy(macOverride, v, 6);
    macOverrideSet = true;
    p.begin("fieldnote", false);
    p.putBytes("macOv", macOverride, 6);
    p.end();
    Serial.printf("[wifi] MAC override stored: %02X:%02X:%02X:%02X:%02X:%02X\n",
                  macOverride[0], macOverride[1], macOverride[2], macOverride[3],
                  macOverride[4], macOverride[5]);
    Serial.println("       reboot to apply it ('Rb'), M clears it again");
}

const char *netMacStatus() {
    static char buf[24];
    snprintf(buf, sizeof(buf), "%s", WiFi.macAddress().c_str());
    return buf;
}

// Connects to one slot and waits for an address.
//
// Returns early on a rejected passphrase. Waiting the full 8 s for a network that has
// already said "reason=2 auth expired" wastes most of a multi-slot attempt budget:
// with three saved networks a wrong password on each would cost 24 s before giving
// up, and the caller cannot tell a slow AP from a rejected one. The reason code is
// recorded by the event handler, so a rejection is known within a second.
bool netConnectSlot(int slot) {
    netReconnectCancel();
    WifiProfile p;
    if (!wifiGetProfile(slot, &p)) return false;
    savedSsid = p.ssid;
    savedPass = p.pass;
    WiFi.disconnect(false, false);
    delay(120);
    // Clear the previous reason so a stale rejection cannot abort this attempt.
    lastReason = 0;
    beginStation();
    uint32_t until = millis() + 8000;
    while (!linkUp() && (int32_t)(until - millis()) > 0) {
        // Reason 2 (AUTH_EXPIRE), 14 (MIC_FAILURE) and 15 (4WAY_HANDSHAKE_TIMEOUT)
        // all mean the credentials were rejected. Retrying the same slot cannot
        // help, and holding the loop here for the remaining seconds blocks every
        // other candidate too.
        if (lastReason == 2 || lastReason == 14 || lastReason == 15) {
            Serial.printf("[wifi] \"%s\" rejected (reason=%u), moving on\n",
                          p.ssid, (unsigned)lastReason);
            WiFi.disconnect(false, false);
            return false;
        }
        delay(100);
    }
    if (!linkUp()) return false;
    wifiSetActive(slot);
    startServer();
    return true;
}

void netBegin() {
    prefs.begin("fieldnote", false);
    wifiStoreBegin();
    savedSsid = "";
    savedPass = "";

    // Seed the profile pool on first boot, or when the firmware carries newer
    // built-in credentials.
    //
    // The pool replaced a single ssid/pass pair. Existing devices still have the
    // old keys, so they are migrated into slot 0 rather than being dropped: a
    // user who already configured Wi-Fi should not have to do it again.
    int storedRev = prefs.getInt("wifiRev", 0);
    WifiProfile p0;
    bool haveProfile = wifiGetProfile(0, &p0);
    if (!haveProfile) {
        String legacySsid = prefs.getString("ssid", "");
        String legacyPass = prefs.getString("pass", "");
        if (legacySsid.length()) {
            wifiSetProfile(0, legacySsid.c_str(), legacyPass.c_str());
            wifiSetActive(0);
            Serial.printf("[wifi] migrated \"%s\" into profile 0\n", legacySsid.c_str());
            haveProfile = true;
        }
    }
    if (SKY_WIFI_SSID[0] && (!haveProfile || SKY_WIFI_REV > storedRev)) {
        wifiSetProfile(0, SKY_WIFI_SSID, SKY_WIFI_PASS);
        wifiSetActive(0);
        prefs.putInt("wifiRev", SKY_WIFI_REV);
        Serial.printf("[wifi] seeded built-in credentials for \"%s\" (rev %d)\n",
                      SKY_WIFI_SSID, SKY_WIFI_REV);
    }

    // No saved network at all: open the setup hotspot instead of idling offline.
    //
    // A freshly flashed device has nothing in NVS, so every other path here leads
    // nowhere: the probe finds no profile, no connection is attempted, the screen
    // shows "no wifi" and the user has to discover the Settings page and press PWR
    // before anything can be configured. Opening the AP at boot makes first-time
    // setup a single step: join FieldNote, open the page, fill in the form.
    //
    // Only when the pool is completely empty. A device that has profiles but cannot
    // reach any of them is a different situation (moved location) and should stay
    // quiet, retrying, rather than broadcasting a hotspot every time it wakes.
    {
        int saved = 0;
        for (int i = 0; i < kMaxWifiProfiles; i++) {
            WifiProfile tmp;
            if (wifiGetProfile(i, &tmp)) saved++;
        }
        if (saved == 0) {
            Serial.println("[wifi] no saved network, opening setup portal");
            netStartPortal();
            strncpy(statusLine, "Set up Wi-Fi", sizeof(statusLine));
            return;
        }
    }

    // Find a saved network with one scan instead of five blocking attempts.
    //
    // The previous version called begin() per slot and waited six seconds each,
    // so a device away from home spent up to thirty seconds failing before it
    // was even usable. A single scan answers the same question in about 1.6 s,
    // and when it finds nothing there is nothing to wait for: the caller goes
    // straight to sleep.
    // Apply a diagnostic MAC override before the interface comes up.
    //
    // Some APs refuse a station by MAC after repeated failed handshakes, and there is
    // no way to tell that apart from a wrong password by looking at the reason code --
    // both surface as AUTH_EXPIRE. Changing the MAC answers the question directly: if
    // a fresh address connects, the AP was blocking that specific station.
    //
    // Must run before WiFi.mode(), and the value has to be a locally administered
    // unicast address (first byte even, bit 1 set), which is what makes it legal on
    // the air and distinct from the burned-in MAC.
    applyMacOverride();

    WiFi.mode(WIFI_STA);
    // Register before connecting so the association result is captured.
    ensureWifiEvents();
    // The driver's own retry has to be off. It is on by default and the retry
    // loop below competes with it: the loser logs "sta is connecting, cannot
    // set config" and the attempt is silently dropped. One retry path only.
    WiFi.setAutoReconnect(false);

    // Try every saved network that is in range, not just the first match.
    //
    // The single-slot version meant a stale password on the preferred network kept
    // the device offline next to a perfectly good second network, retrying the wrong
    // one forever. netConnectAny walks the probe results in preference order and
    // stops at the first success.
    bool connected = netConnectAny();
    if (connected) {
        snprintf(statusLine, sizeof(statusLine), "%s", netAddress());
        Serial.printf("[wifi] connected to \"%s\" as %s\n", savedSsid.c_str(),
                      netAddress());
    } else {
        // Keep a target so the retry path has somewhere to point.
        int active = wifiActiveProfile();
        WifiProfile any;
        if (active >= 0 && wifiGetProfile(active, &any)) {
            savedSsid = any.ssid;
            savedPass = any.pass;
        } else if (wifiGetProfile(0, &any)) {
            savedSsid = any.ssid;
            savedPass = any.pass;
        }
        strncpy(statusLine, "Wi-Fi retrying", sizeof(statusLine));
    }
}

// Switches to a saved profile at runtime. Returns false for an empty slot.
//
// The mode is set to APSTA when the setup portal is running, not plain STA.
// Forcing WIFI_STA here would tear down the access point the browser is
// connected to, so saving a network would disconnect the very page being used
// to save it. Keeping the AP up means a wrong password can be corrected without
// power-cycling the device.
//
// The previous network is remembered so a failed switch can fall back to it.
// Without that, picking a network that is out of range leaves the device
// offline until the user presses BOOT again and hopes to land back on a working
// profile: the gesture looked broken precisely when it mattered.
bool netUseProfile(int index) {
    netReconnectCancel();
    WifiProfile p;
    if (!wifiGetProfile(index, &p)) return false;

    // Remember where we came from, unless this is already the active one.
    int previous = wifiActiveProfile();
    if (previous != index) {
        fallbackProfile = previous;
        fallbackAt = millis();
        switchPending = true;
    }

    wifiSetActive(index);
    savedSsid = p.ssid;
    savedPass = p.pass;
    Serial.printf("[wifi] switching to profile %d \"%s\"\n", index, p.ssid);

    // Drop the current station association but leave any AP running.
    WiFi.disconnect(false, false);
    delay(200);
    WiFi.mode(portal ? WIFI_AP_STA : WIFI_STA);
    ensureWifiEvents();
    // The driver's auto-retry must be off on every path that starts a connection.
    //
    // It is on by default, and this call used to exist only in netBegin(). Switching
    // profiles goes through mode() and begin() again, which reinstates the default
    // and leaves the driver hammering a bad password: measured 88 disconnect events
    // in a few seconds on a wrong passphrase, each one a full 4-way handshake
    // attempt. That both wastes power and floods the event log at the cost of the
    // main loop. One retry path only -- the periodic recheck in loop().
    WiFi.setAutoReconnect(false);
    beginStation();
    return true;
}

// Moves to the next saved profile. Bound to a device gesture so the network can
// be changed without a browser.
int netCycleProfile() {
    int idx = wifiCycleActive();
    if (idx < 0) return -1;
    netUseProfile(idx);
    return idx;
}

// Starts the setup access point.
//
// APSTA rather than plain AP so the device can keep trying to join a saved
// network while the user is configuring: it may already be sitting in a working
// network's range, and staying station-capable means it connects the moment a
// valid profile is saved. The AP stays up either way, so the page is reachable.
//
// The AP is deliberately temporary: an always-on access point costs roughly
// 100 mA, several times what a connected station draws, and it exposes every
// note on the card to anyone in range. netPortalIdleTick closes it once it has
// served its purpose.
void netStartPortal() {
    netReconnectCancel();
    if (portal) return;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP("FieldNote", "fieldnote");
    strncpy(statusLine, "192.168.4.1", sizeof(statusLine));
    portal = true;
    portalUsedAt = millis();
    // Reset the connection grace timer too. It is static and persists across
    // portal sessions; leaving a stale value from a previous session makes
    // millis() - portalConnectedAt exceed the grace immediately, so the portal
    // closes within a frame of opening and the screen never shows it as on.
    portalConnectedAt = 0;
    startServer();
    // Resume station attempts, which the previous mode change may have stopped.
    if (savedSsid.length() && !linkUp()) {
        beginStation();
    }
    Serial.println("[wifi] setup portal up, AP 'FieldNote' at 192.168.4.1");
}

// Stops broadcasting the access point and returns to plain station mode. The
// web server keeps running so a device already on the LAN can still reach it.
void netStopPortal() {
    if (!portal) return;
    portal = false;
    // Clear the session timers so the next open starts from a clean slate.
    portalUsedAt = 0;
    portalConnectedAt = 0;
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    Serial.println("[wifi] setup portal closed");
    if (linkUp()) {
        snprintf(statusLine, sizeof(statusLine), "%s", netAddress());
    } else {
        strncpy(statusLine, "Portal closed", sizeof(statusLine));
    }
}

// Called from loop(). Two independent reasons to shut the AP down:
//
//   1. It has been idle long enough that nobody is using it. This is the common
//      case: the user configures the device once and walks away.
//   2. A station connection succeeded, so the page is reachable over the LAN and
//      the hotspot is redundant.
//
// The grace period after a connection is short but non-zero: closing instantly
// would cut off a browser that is mid-request on the old address.
void netPortalIdleTick() {
    if (!portal) return;

    // Baseline: opening the portal counts as use, so the idle timer starts from
    // the moment it went up rather than from zero (which would read as ancient).
    if (portalUsedAt == 0) portalUsedAt = millis();

    // Reason 1: the station is up, so the page is also reachable over the LAN.
    // The hotspot is still useful for a few minutes though: the user opened it
    // deliberately, usually to fix something, and needs time to find the AP and
    // join it from a phone. Three minutes, not thirty seconds.
    if (linkUp()) {
        if (portalConnectedAt == 0) portalConnectedAt = millis();
        if (millis() - portalConnectedAt > 180000) {
            Serial.println("[wifi] station is up and portal grace elapsed, closing");
            netStopPortal();
            return;
        }
    } else {
        portalConnectedAt = 0;
    }

    // Reason 2: nobody has asked for a page in a while.
    if (millis() - portalUsedAt > kPortalIdleMs) {
        Serial.printf("[wifi] portal idle %lu s, closing\n",
                      (unsigned long)(kPortalIdleMs / 1000));
        netStopPortal();
    }
}

bool netPortalOpen() { return portal; }

// Connects using the low-level IDF call so the security settings can be stated
// explicitly. The Arduino WiFi.begin path negotiates PMF (802.11w) by default,
// and an AP that advertises it but mishandles negotiation answers with an
// auth timeout (reason 2) rather than a wrong-password code. Setting PMF off
// explicitly works around that.
static void connectCompat(const char *ssid, const char *pass, bool disablePmf) {
    netReconnectCancel();
    wifi_config_t cfg = {};
    strncpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password) - 1);

    if (disablePmf) {
        // Both bits clear = PMF not capable, which is what older APs expect.
        cfg.sta.pmf_cfg.capable = false;
        cfg.sta.pmf_cfg.required = false;
    }

    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_connect();
    Serial.printf("[wifi] connecting to \"%s\" (pmf %s)\n", ssid,
                  disablePmf ? "off" : "default");
}

// Connects by pinning the BSSID found in a fresh scan.
//
// Two problems this solves. First, a router config change (for example splitting
// the 5G band) restarts the AP and invalidates whatever BSSID the station had
// cached; connecting to a stale BSSID fails with an auth timeout (reason 2)
// forever. Second, advertising 802.11ax capabilities can make some APs reject
// the association, so the protocol is limited to b/g/n, which is all this device
// needs.
static bool connectPinned(bool disablePmf) {
    if (!savedSsid.length()) return false;

    // Fresh scan, ignoring anything cached.
    WiFi.scanDelete();
    netReconnectCancel();
    int n = WiFi.scanNetworks(false, false);
    if (n <= 0) {
        Serial.printf("[wifi] scan found nothing (n=%d)\n", n);
        return false;
    }

    int best = -1;
    int bestRssi = -1000;
    for (int i = 0; i < n; i++) {
        if (WiFi.SSID(i) == savedSsid && WiFi.RSSI(i) > bestRssi) {
            best = i;
            bestRssi = WiFi.RSSI(i);
        }
    }
    if (best < 0) {
        Serial.printf("[wifi] \"%s\" not in this scan (%d networks)\n", savedSsid.c_str(), n);
        WiFi.scanDelete();
        return false;
    }

    uint8_t bssid[6];
    memcpy(bssid, WiFi.BSSID(best), 6);
    int channel = WiFi.channel(best);
    Serial.printf("[wifi] pinning bssid %02X:%02X:%02X:%02X:%02X:%02X ch=%d rssi=%d\n",
                  bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5], channel, bestRssi);
    WiFi.scanDelete();

    // b/g/n only. Dropping ax avoids APs that mishandle the capability field.
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);

    wifi_config_t cfg = {};
    strncpy((char *)cfg.sta.ssid, savedSsid.c_str(), sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, savedPass.c_str(), sizeof(cfg.sta.password) - 1);
    cfg.sta.bssid_set = 1;
    memcpy(cfg.sta.bssid, bssid, 6);
    cfg.sta.channel = (uint8_t)channel;
    if (disablePmf) {
        cfg.sta.pmf_cfg.capable = false;
        cfg.sta.pmf_cfg.required = false;
    }
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_connect();
    return true;
}

// A/B test: connect with the real password, then with a deliberately wrong one,
// and compare the driver's reason codes.
//
// If both produce the same reason, the password is not the variable and the AP
// is rejecting the station before the handshake even matters (MAC filtering,
// band restrictions, or the AP simply not answering). If they differ, the
// password is wrong. This is the only way to tell those cases apart from the
// log alone, because this router reports a wrong password as AUTH_EXPIRE (2)
// rather than the usual 4-way-handshake timeout (15).
static volatile uint8_t probeReason = 0;
static volatile bool probeDone = false;

static void onProbeEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        probeReason = info.wifi_sta_disconnected.reason;
        probeDone = true;
    } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        probeReason = 0;  // success
        probeDone = true;
    }
}

// Runs one attempt and returns the reason code, or 0 on success.
//
// The probe handler is added and removed around the attempt. WiFi.onEvent
// appends with no automatic cleanup, so leaving it registered would make every
// later disconnect also run the probe callback and corrupt its state.
static uint8_t probeConnect(const char *ssid, const char *pass) {
    probeReason = 0xFF;
    probeDone = false;
    wifi_event_id_t probeId = WiFi.onEvent(onProbeEvent);
    WiFi.disconnect(true, true);
    delay(300);
    WiFi.mode(WIFI_OFF);
    delay(400);
    WiFi.mode(WIFI_STA);
    delay(300);
    WiFi.begin(ssid, pass);

    uint32_t start = millis();
    while (!probeDone && (millis() - start) < 12000) delay(50);
    WiFi.removeEvent(probeId);
    ensureWifiEvents();
    return probeReason;
}

// Puts the station back on the saved network after a probe or a test detour.
//
// Both of those hand the driver a different SSID, and nothing else restores it:
// the driver keeps retrying whatever it was last given, so the device would sit
// there failing forever while the saved profile was perfectly good.
void netRestoreProfile() {
    netReconnectCancel();
    if (!savedSsid.length()) return;
    if (linkUp() && WiFi.SSID() == savedSsid) return;
    Serial.printf("[wifi] restoring \"%s\"\n", savedSsid.c_str());
    // Same reason as in netLoop: begin() is ignored while the driver is
    // connecting, and the test detour left it connecting to something else.
    WiFi.disconnect(false, false);
    delay(120);
    beginStation();
}

// Prints the security capabilities the AP actually advertises, straight from the
// scan result. Reason 2 (AUTH_EXPIRE) with a strong signal usually means the
// station and AP do not agree on ciphers or AKM, which is invisible otherwise.
void netShowApSecurity() {
    if (!savedSsid.length()) {
        Serial.println("no ssid configured");
        return;
    }
    WiFi.scanDelete();
    netReconnectCancel();
    int n = WiFi.scanNetworks(false, false);
    if (n <= 0) {
        Serial.printf("scan failed (n=%d)\n", n);
        return;
    }
    int found = -1;
    for (int i = 0; i < n; i++) {
        if (WiFi.SSID(i) == savedSsid) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        Serial.printf("\"%s\" not in scan\n", savedSsid.c_str());
        WiFi.scanDelete();
        return;
    }

    wifi_ap_record_t rec = {};
    // The Arduino scan list does not expose group cipher or AKM details, so read
    // the raw record for this BSSID.
    uint8_t bssid[6];
    memcpy(bssid, WiFi.BSSID(found), 6);
    int ch = WiFi.channel(found);

    Serial.printf("ssid=\"%s\" bssid=%02X:%02X:%02X:%02X:%02X:%02X ch=%d rssi=%d\n",
                  savedSsid.c_str(), bssid[0], bssid[1], bssid[2], bssid[3], bssid[4],
                  bssid[5], ch, WiFi.RSSI(found));
    Serial.printf("arduino authmode=%d (0=OPEN 1=WEP 2=WPA 3=WPA2 4=WPA/WPA2 5=WPA2-ENT "
                  "6=WPA3 7=WPA2/WPA3)\n",
                  (int)WiFi.encryptionType(found));

    // Also report the station's own protocol mask for comparison.
    uint8_t protocol = 0;
    esp_wifi_get_protocol(WIFI_IF_STA, &protocol);
    Serial.printf("sta protocol mask=0x%02X\n", (unsigned)protocol);
    WiFi.scanDelete();
    Serial.println("if authmode is 6 or 7 (WPA3 involved), set the router to");
    Serial.println("plain WPA2-PSK with AES: WPA3 and SAE are not supported here.");
}

void netProbe() {
    netReconnectCancel();
    if (!savedSsid.length()) {
        Serial.println("no ssid configured");
        return;
    }
    Serial.printf("probing \"%s\"\n", savedSsid.c_str());

    uint8_t good = probeConnect(savedSsid.c_str(), savedPass.c_str());
    Serial.printf("  correct password -> reason=%u %s\n", (unsigned)good,
                  good == 0 ? "(CONNECTED)" : "");

    delay(500);
    uint8_t bad = probeConnect(savedSsid.c_str(), "definitely-wrong-password");
    Serial.printf("  wrong password   -> reason=%u %s\n", (unsigned)bad,
                  bad == 0 ? "(CONNECTED)" : "");

    if (good == bad) {
        Serial.println("VERDICT: identical reasons, so the password is NOT the");
        Serial.println("         problem. The AP is rejecting this station.");
        Serial.println("         Check MAC filtering and 2.4G band settings.");
    } else {
        Serial.println("VERDICT: reasons differ, so the password is being");
        Serial.println("         rejected. Re-enter it on the router.");
    }

    // Leave the device in a sane state.
    WiFi.disconnect(true, true);
    delay(200);
    WiFi.mode(WIFI_STA);
    beginStation();
}

// Tears the station stack down and brings it back up.
//
// The driver can wedge in a state where status() reports 254 and the MAC reads all
// zeros; from there every connect attempt silently does nothing, and no amount of
// retrying recovers it. WIFI_OFF followed by WIFI_STA is the only way out. Seen
// after deep sleep wakes, which is why this is called automatically rather than only
// from the reset command.
static void restartWifiStack() {
    netReconnectCancel();
    Serial.println("[wifi] restarting the station stack");
    WiFi.disconnect(true, true);
    delay(200);
    WiFi.mode(WIFI_OFF);
    delay(500);
    WiFi.mode(WIFI_STA);
    delay(300);
    ensureWifiEvents();
    if (savedSsid.length()) {
        if (!connectPinned(false)) {
            // Scan failed; fall back to a plain begin so at least something runs.
            beginStation();
        }
    }
    Serial.printf("[wifi] restarted, status=%d mac=%s\n", (int)WiFi.status(),
                  WiFi.macAddress().c_str());
}

// True when the driver has wedged and cannot associate until rebuilt.
//
// The reliable signal is a zeroed MAC, not status 254. 254 is WL_STOPPED, which is a
// legitimate state -- WIFI_OFF produces it deliberately before sleep and while the
// portal is being torn down -- and treating it as a fault would restart the stack
// for no reason, disconnecting anyone using the setup page.
//
// A zeroed MAC, by contrast, only happens when the station interface lost its
// identity: the driver then reports whatever status and silently refuses to
// associate. That is the state seen after some deep-sleep wakes, and WIFI_OFF then
// WIFI_STA is the only way out.
static bool wifiStackWedged() {
    uint8_t mac[6];
    WiFi.macAddress(mac);
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0) return false;
    }
    // All zeros. Only a fault if Wi-Fi is supposed to be up: right after WIFI_OFF the
    // MAC is legitimately cleared.
    if (WiFi.getMode() == WIFI_OFF) return false;
    return true;
}

// Erases the stored network and reconnects with the built-in credentials.
void netResetCredentials() {    Serial.println("clearing stored credentials");
    prefs.begin("fieldnote", false);
    prefs.remove("ssid");
    prefs.remove("pass");
    prefs.remove("wifiRev");
    prefs.end();

    savedSsid = SKY_WIFI_SSID;
    savedPass = SKY_WIFI_PASS;
    prefs.begin("fieldnote", false);
    prefs.putString("ssid", savedSsid);
    prefs.putString("pass", savedPass);
    prefs.putInt("wifiRev", SKY_WIFI_REV);
    prefs.end();

    Serial.printf("re-seeded \"%s\" passlen=%u\n", savedSsid.c_str(),
                  (unsigned)savedPass.length());

    restartWifiStack();
}

// True when a client is waiting to be served.
//
// This WebServer build exposes no hasClient(), so there is no cheap way to test for
// a pending request. netServePending() is a few microseconds when nothing is
// connected (it accepts, polls, and finds nothing), which is negligible next to the
// 1.84 s refresh it precedes.
bool netClientWaiting() { return running; }

// Serves any pending request immediately. Safe to call when nothing is waiting.
void netServePending() {
    if (running) server.handleClient();
}

void netLoop() {
    if (running) server.handleClient();

    // Recover a wedged driver automatically.
    //
    // After some deep-sleep wakes the station comes back with a zeroed MAC and never
    // associates again; from the outside the device just says "no wifi" forever and
    // looks broken. Detecting it here turns a reflash into a one-second hiccup.
    //
    // Rate-limited to once a minute: the restart takes over a second and drops anyone
    // using the setup page, so a driver that keeps failing must not loop on it.
    {
        static uint32_t lastRestart = 0;
        static bool everChecked = false;
        // Skip the very first pass: setup() has just configured the stack, and the
        // MAC is legitimately zero for a few milliseconds while it initialises.
        if (!everChecked) {
            everChecked = true;
        } else if (wifiStackWedged() && millis() - lastRestart > 60000) {
            lastRestart = millis();
            Serial.println("[wifi] driver looks wedged, recovering");
            restartWifiStack();
            startServer();
        }
    }

    // Start the web server the moment the link is usable, whatever brought it up.
    //
    // startServer() used to be called only from netBegin() and netStartPortal(), so
    // a connection established any other way -- switching profiles with the console
    // or the Settings key, a retry that finally succeeded, a returning hotspot --
    // had a working network but nothing listening on port 80. The symptom is a
    // connection refused from a device that reports link=up.
    if (!running && linkUp()) {
        Serial.println("[wifi] link up, starting web server");
        startServer();
    }
    // Retire the setup AP once it is no longer needed.
    netPortalIdleTick();
    if (restartPending) {
        restartPending = false;
        delay(300);
        ESP.restart();
    }
    // Re-associate in the background. Without this a boot that missed the AP
    // would leave the device permanently offline, and the user would only find
    // out after recording a note.
    //
    // WiFi.setAutoReconnect is deliberately NOT used: the driver's own retry
    // and this loop fight each other, and the loser logs
    // "sta is connecting, cannot set config" while the device never connects.
    // One retry path only.
    static uint32_t lastTry = 0;
    if (scanning) return;

    // Watch for the silent drop that status() does not report. On a reason-2
    // disconnect the address is released while WL_CONNECTED stays cached, so a
    // link can go from usable to useless with no event the UI acts on. Detecting
    // the address loss here raises the same flag a real disconnect would, which
    // repaints the panel and triggers an immediate retry.
    {
        static bool hadAddress = false;
        bool hasAddress = linkUp();
        if (hadAddress && !hasAddress) {
            if (WiFi.status() == WL_CONNECTED) {
                // The interesting case: the flag still claims a link but the
                // address is gone, which is what used to be drawn as 0.0.0.0.
                Serial.println("[wifi] address lost while status still says connected");
            } else {
                Serial.println("[wifi] address lost");
            }
            linkChanged = true;
        }
        hadAddress = hasAddress;
    }

    // A manual switch gets a deadline. If the chosen network does not come up,
    // go back to the previous one instead of retrying a dead profile forever:
    // that is what made the BOOT gesture look broken, since the device simply
    // went offline and stayed there.
    if (switchPending) {
        if (linkUp()) {
            switchPending = false;
            fallbackProfile = -1;
            Serial.printf("[wifi] switch succeeded on \"%s\"\n", savedSsid.c_str());
        } else if (millis() - fallbackAt > kSwitchTimeoutMs) {
            switchPending = false;
            int back = fallbackProfile;
            fallbackProfile = -1;
            if (back >= 0) {
                WifiProfile old;
                if (wifiGetProfile(back, &old)) {
                    Serial.printf("[wifi] switch timed out, back to %d \"%s\"\n", back,
                                  old.ssid);
                    netUseProfile(back);
                    switchPending = false;  // do not arm another fallback
                    fallbackProfile = -1;
                }
            }
        }
    }

    // Reconnection is deliberately NOT handled here any more.
    //
    // This loop used to re-issue begin() every three seconds whenever the link
    // was down, which is the behaviour that flattened the battery: in a place
    // with none of the saved networks in range it transmitted continuously and
    // never stopped. There is no way to make that state cheap while the CPU is
    // awake, because the ESP32-S3 has no scheduled-scan API and every attempt
    // is blocking.
    //
    // Instead main.cpp owns a backoff timer: it sleeps the board and wakes on an
    // RTC alarm, calling netProbeKnown() once per wake. Keeping that decision in
    // one place is what makes the power cost predictable. netLoop still serves
    // pages and notices a drop so the screen can be repainted.
    (void)lastTry;
    linkDropped = false;
}

// A usable station link, not just the driver's idea of one.
//
// `WiFi.status()` alone is not trustworthy here. This router drops the station
// with reason 2 (AUTH_EXPIRE), and the Arduino core leaves that branch of its
// disconnect handler empty:
//
//     } else if (reason == WIFI_REASON_AUTH_EXPIRE) {
//         // nothing
//     } else {
//       _sta_network_if->_setStatus(WL_DISCONNECTED);
//     }
//
// so the cached status keeps reporting WL_CONNECTED while the address has
// already been released. Anything keyed off status() then believes the link is
// fine: the Settings page printed the address line and drew "0.0.0.0", and the
// retry loop reset its timer instead of reconnecting. Requiring a non-zero
// address catches the window where the association is gone but the status flag
// has not caught up.
static bool linkUp() {
    if (WiFi.status() != WL_CONNECTED) return false;
    return static_cast<uint32_t>(WiFi.localIP()) != 0;
}

bool netConnected() { return linkUp() || portal; }
bool netOnline() { return linkUp(); }
const char *netStatus() { return statusLine; }

// The address to show, or an empty string when there is not one yet.
//
// Callers print this instead of WiFi.localIP() so a dropped lease can never
// reach the panel or the page as 0.0.0.0. Empty means "no address", which the
// UI renders as "not connected" rather than as a bogus one.
const char *netAddress() {
    static char buf[20] = "";
    if (!linkUp()) {
        buf[0] = 0;
        return buf;
    }
    snprintf(buf, sizeof(buf), "%s", WiFi.localIP().toString().c_str());
    return buf;
}

void netRemember(const char *text) { (void)text; }

void netDebugInfo() {
    Serial.printf("ssid=\"%s\" passlen=%u rev=%d\n", savedSsid.c_str(),
                  (unsigned)savedPass.length(), SKY_WIFI_REV);
    // status and link can disagree: reason 2 (AUTH_EXPIRE) leaves the cached
    // status at WL_CONNECTED with no address. Both are printed so the
    // inconsistency is visible instead of being reported as "connected".
    Serial.printf("status=%d link=%s ip=%s\n", (int)WiFi.status(),
                  linkUp() ? "up" : "down", WiFi.localIP().toString().c_str());
    Serial.printf("builtin ssid=\"%s\" passlen=%u\n", SKY_WIFI_SSID,
                  (unsigned)strlen(SKY_WIFI_PASS));
    int storedRev = 0;
    Preferences p;
    p.begin("fieldnote", true);
    storedRev = p.getInt("wifiRev", 0);
    p.end();
    Serial.printf("nvs rev=%d\n", storedRev);
    Serial.printf("last disconnect reason=%u (%d events)\n", (unsigned)lastReason, reasonCount);
    Serial.printf("rssi=%d mac=%s\n", WiFi.RSSI(), WiFi.macAddress().c_str());
    // Say whether that address is the chip's own. Without this line a swapped MAC
    // looks exactly like a burned-in one, and the whole point of the override is
    // that the two can be told apart.
    if (macOverrideSet) {
        Serial.printf("mac override=on (%02X:%02X:%02X:%02X:%02X:%02X stored, "
                      "burned-in differs)\n",
                      macOverride[0], macOverride[1], macOverride[2], macOverride[3],
                      macOverride[4], macOverride[5]);
    } else {
        Serial.println("mac override=off (burned-in address)");
    }
    // A run of refused handshakes is the one case the override is meant for, so
    // name it here rather than leaving the user to interpret the reason code.
    if (authRejects >= 3) {
        Serial.printf("handshake rejections since last success=%d -- if the passphrase "
                      "is right the AP is blocking this station; try 'M auto' + 'Rb'\n",
                      authRejects);
    }
    Serial.printf("bssid=%s channel=%d\n", WiFi.BSSIDstr().c_str(), WiFi.channel());
    Serial.printf("gw=%s dns=%s\n", WiFi.gatewayIP().toString().c_str(),
                  WiFi.dnsIP().toString().c_str());
    Serial.printf("hostname=%s\n", WiFi.getHostname());
}

// Scans for visible access points. Used to confirm the SSID spelling and that
// the AP is actually in range before blaming the password.
//
// Scanning and connecting cannot overlap: the driver returns -2 (SCAN_FAILED)
// if a connect is in flight. So the station is stopped for the duration and the
// saved network is rejoined afterwards.
void netScan() {
    bool wasConfigured = savedSsid.length() > 0;
    Serial.println("scanning...");
    // Keep netLoop from starting a connect while the scan runs.
    netReconnectCancel();
    scanning = true;
    WiFi.disconnect(true, false);
    delay(200);

    int n = WiFi.scanNetworks(false, false);
    if (n <= 0) {
        Serial.printf("no networks found (n=%d)\n", n);
    } else {
        Serial.printf("%d network(s):\n", n);
        for (int i = 0; i < n; i++) {
            Serial.printf("  %-24s rssi=%4d ch=%2d enc=%d%s\n", WiFi.SSID(i).c_str(),
                          WiFi.RSSI(i), WiFi.channel(i), (int)WiFi.encryptionType(i),
                          WiFi.SSID(i) == savedSsid ? "  <-- configured" : "");
        }
        WiFi.scanDelete();
    }

    scanning = false;
    if (wasConfigured) {
        Serial.printf("rejoining \"%s\"\n", savedSsid.c_str());
        beginStation();
    }
}
