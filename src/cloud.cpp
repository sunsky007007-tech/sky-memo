#include "cloud.h"
#include "audio.h"
#include "net.h"
#include "queue.h"
#include "clock.h"
#include "config.h"
#include "store.h"
#include "upload.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <NetworkClient.h>
#include <NetworkClientSecure.h>
#include <SD_MMC.h>
#include <cstring>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static char errBuf[64] = "";
static char transcriptBuf[128] = "";
static int lastSeconds = 0;

// Filing metadata from the last successful LLM turn, surfaced to the UI.
static String lastTitle;
static String lastKind;
static String lastDue;
// Aligned with lastActions (from LLM actions[{due,action},...]).
static String lastDues;
static String lastSummary;
static String lastTopics;
static String lastActions;
static String lastFacts;
static bool lastSomeday = false;

const char *cloudError() { return errBuf; }
int cloudLastAudioSeconds() { return lastSeconds; }
const char *cloudLastTranscript() { return transcriptBuf; }
const char *cloudLastTitle() { return lastTitle.c_str(); }
const char *cloudLastKind() { return lastKind.c_str(); }
const char *cloudLastDue() { return lastDue.c_str(); }
const char *cloudLastDues() { return lastDues.c_str(); }
const char *cloudLastSummary() { return lastSummary.c_str(); }
const char *cloudLastTopics() { return lastTopics.c_str(); }
const char *cloudLastActions() { return lastActions.c_str(); }
const char *cloudLastFacts() { return lastFacts.c_str(); }
bool cloudLastSomeday() { return lastSomeday; }

// Wall-clock time of the recording, carried through to meta.json.
static String createdAt;
void cloudSetCreatedAt(const char *iso) { createdAt = iso ? iso : ""; }
const char *cloudCreatedAt() { return createdAt.c_str(); }

// A placeholder key fails at the API with a 401, which looks like a network
// problem on a 200x200 screen. Fail locally with a message that says what to
// actually fix. The effective key may come from NVS, not just the build.
bool keyConfigured() { return apiKeyLooksValid(); }

static void setErr(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(errBuf, sizeof(errBuf), fmt, ap);
    va_end(ap);
    Serial.printf("[cloud] %s\n", errBuf);
}

static void appendUtf8(String &out, uint32_t cp) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}


// JSON string body escaping for text we splice into the prompt.
static void escapeJson(const String &in, String &out) {
    out = "";
    out.reserve(in.length() + 32);
    for (size_t i = 0; i < in.length(); i++) {
        char c = in[i];
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if ((uint8_t)c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", (uint8_t)c);
                out += buf;
            } else {
                out += c;
            }
        }
    }
}

static bool httpStart(HTTPClient &http, NetworkClientSecure &client, const String &url) {
    if (!keyConfigured()) {
        setErr("no api key");
        return false;
    }
    client.useBuiltinCACertBundle();
    client.setHandshakeTimeout(20);
    if (!http.begin(client, url)) {
        setErr("bad url");
        return false;
    }
    http.setConnectTimeout(15000);
    // Measured: ASR round trip tracks audio length about 1:1, so this has to
    // clear kMaxNoteSeconds plus upload and TLS overhead.
    http.setTimeout(kCloudTimeoutMs);
    http.addHeader("Authorization", String("Bearer ") + apiKeyCurrent());
    http.addHeader("Content-Type", "application/json");
    return true;
}

// ---------------------------------------------------------------- ASR stage

// Unescapes the JSON string whose opening quote sits immediately before `at`.
// Returns false if it runs off the end without a closing quote.
static bool unescapeAt(const String &body, int at, String &out) {
    int n = (int)body.length();
    out = "";
    out.reserve(64);
    while (at < n) {
        char c = body[at++];
        if (c == '"') return true;
        if (c != '\\') {
            out += c;
            continue;
        }
        if (at >= n) break;
        char e = body[at++];
        switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            if (at + 4 > n) return false;
            int h0 = hexVal(body[at]), h1 = hexVal(body[at + 1]);
            int h2 = hexVal(body[at + 2]), h3 = hexVal(body[at + 3]);
            if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return false;
            uint32_t cp = (h0 << 12) | (h1 << 8) | (h2 << 4) | h3;
            at += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && at + 6 <= n && body[at] == '\\' && body[at + 1] == 'u') {
                int g0 = hexVal(body[at + 2]), g1 = hexVal(body[at + 3]);
                int g2 = hexVal(body[at + 4]), g3 = hexVal(body[at + 5]);
                if (g0 >= 0 && g1 >= 0 && g2 >= 0 && g3 >= 0) {
                    uint32_t lo = (g0 << 12) | (g1 << 8) | (g2 << 4) | g3;
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        at += 6;
                    }
                }
            }
            appendUtf8(out, cp);
            break;
        }
        default: out += e; break;
        }
    }
    return false;
}

// Pulls the first "content" string out of an OpenAI-style completion body and
// unescapes it. Used for the LLM reply.
static bool extractContent(const String &body, String &out) {
    // Anchor on "message" first: the completion also carries annotations with
    // their own keys, and a bare search for "content" could land elsewhere.
    int at = body.indexOf("\"message\"");
    if (at < 0) return false;
    at = body.indexOf("\"content\"", at);
    if (at < 0) return false;
    at = body.indexOf(':', at);
    if (at < 0) return false;
    at++;
    while (at < (int)body.length() && (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t')) at++;
    if (at >= (int)body.length() || body[at] != '"') return false;
    return unescapeAt(body, at + 1, out);
}

// Pulls output.text out of a DashScope-native ASR reply.
//
// That reply nests a sentence object inside output, and sentence.text comes
// before output.text. A naive search for "text" would return the last sentence
// instead of the full transcript, so this walks the braces and only accepts a
// "text" key sitting directly inside the output object.
static bool extractNativeText(const String &body, String &out) {
    int at = body.indexOf("\"output\"");
    if (at < 0) return false;
    at = body.indexOf('{', at);
    if (at < 0) return false;

    int baseDepth = 1;
    at++;
    int n = (int)body.length();
    bool inStr = false;
    bool esc = false;

    for (int i = at; i < n; i++) {
        char c = body[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            // Only a key at baseDepth is a direct field of output.
            if (baseDepth == 1 && body.startsWith("\"text\"", i)) {
                int colon = body.indexOf(':', i + 6);
                if (colon < 0) return false;
                int q = colon + 1;
                while (q < n && (body[q] == ' ' || body[q] == '\n' || body[q] == '\r' || body[q] == '\t')) q++;
                if (q >= n || body[q] != '"') return false;
                return unescapeAt(body, q + 1, out);
            }
            inStr = true;
            continue;
        }
        if (c == '{' || c == '[') baseDepth++;
        else if (c == '}' || c == ']') {
            baseDepth--;
            if (baseDepth <= 0) return false;
        }
    }
    return false;
}

bool cloudParseAsr(const String &body, String &out) { return extractNativeText(body, out); }

static int runAsr(const String &wavPath, const String &asrJsonPath, String &transcript, CloudStageFn stage) {
    // client MUST outlive http. HTTPClient's destructor calls _client->stop()
    // on the pointer it borrowed, and C++ destroys in reverse declaration
    // order: declaring http first meant client died first, so ~HTTPClient hit
    // a destroyed vtable and jumped to 0x00000000 (Guru Meditation,
    // InstrFetchProhibited). Declaring the client first fixes the order.
    NetworkClientSecure client;
    HTTPClient http;
    if (!httpStart(http, client, String(kAsrUrl))) return -1;

    // DashScope-native envelope. The audio sits in input.messages[].content[]
    // and the format hints go in parameters, not asr_options.
    String prefix = "{\"model\":\"";
    prefix += kAsrModel;
    prefix += "\",\"input\":{\"messages\":[{\"role\":\"user\",\"content\":["
              "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"data:audio/wav;base64,";

    String suffix = "\"}}]}]},\"parameters\":{\"format\":\"wav\",\"sample_rate\":\"16000\"";
    if (kNoteLang[0]) {
        suffix += ",\"language_hints\":[\"";
        suffix += kNoteLang;
        suffix += "\"]";
    }
    suffix += "}}";

    Base64WavBody body;
    if (!body.begin(wavPath, prefix, suffix)) {
        setErr("cannot read wav");
        http.end();
        return -1;
    }
    Serial.printf("[asr] body %u bytes\n", (unsigned)body.length());
    if (stage) stage("TRANSCRIBING", 2);

    int code = http.sendRequest("POST", &body, body.length());
    body.close();
    if (code <= 0) {
        setErr("asr net %d", code);
        http.end();
        return code < 0 ? code : -1;
    }

    if (code != 200) {
        String detail = http.getString();
        Serial.printf("[asr] %d %s\n", code, detail.c_str());
        setErr("asr http %d", code);
        http.end();
        return code;
    }

    String payload = http.getString();
    http.end();

    File raw = SD_MMC.open(asrJsonPath.c_str(), FILE_WRITE);
    if (raw) {
        raw.print(payload);
        raw.close();
    }

    if (!extractNativeText(payload, transcript)) {
        Serial.printf("[asr] unparsable %s\n", payload.c_str());
        setErr("asr reply?");
        return -1;
    }
    transcript.trim();
    // Native replies report billed length as usage.duration, in seconds.
    int durAt = payload.lastIndexOf("\"duration\"");
    if (durAt > 0) {
        durAt = payload.indexOf(':', durAt);
        if (durAt > 0) lastSeconds = payload.substring(durAt + 1, durAt + 10).toInt();
    }
    // Keep a short prefix for the memo list; the full text is already on card.
    strncpy(transcriptBuf, transcript.c_str(), sizeof(transcriptBuf) - 1);
    transcriptBuf[sizeof(transcriptBuf) - 1] = 0;
    Serial.printf("[asr] %u chars, %d s\n", (unsigned)transcript.length(), lastSeconds);
    return 200;
}

// ------------------------------------------------------------ filing fields

// Pulls one string field out of a flat JSON object. `obj` is the unescaped
// content string, so keys sit at the top level.
static bool jsonField(const String &obj, const char *key, String &out) {
    String needle = "\"";
    needle += key;
    needle += "\"";
    int at = obj.indexOf(needle);
    if (at < 0) return false;
    at = obj.indexOf(':', at + needle.length());
    if (at < 0) return false;
    at++;
    while (at < (int)obj.length() && (obj[at] == ' ' || obj[at] == '\n' || obj[at] == '\r' || obj[at] == '\t')) at++;
    if (at >= (int)obj.length()) return false;

    if (obj.startsWith("null", at)) {
        out = "";
        return true;
    }
    if (obj[at] == '"') {
        return unescapeAt(obj, at + 1, out);
    }
    // Bare token (number, true, false).
    int end = at;
    while (end < (int)obj.length() && obj[end] != ',' && obj[end] != '}' && obj[end] != ' ') end++;
    out = obj.substring(at, end);
    return true;
}

// Reads a JSON array of strings, e.g. "topics":["a","b"], and joins the items
// with `sep`. The separator has to be something that cannot appear inside an
// item, or splitting it back apart corrupts entries that contain the separator
// themselves: actions and facts therefore use a newline, not a comma.
static bool jsonArrayJoined(const String &obj, const char *key, String &out,
                            const char *sep = ", ") {
    out = "";
    String needle = "\"";
    needle += key;
    needle += "\"";
    int at = obj.indexOf(needle);
    if (at < 0) return false;
    at = obj.indexOf('[', at);
    if (at < 0) return false;
    int end = obj.indexOf(']', at);
    if (end < 0) return false;

    const char *p = obj.c_str() + at + 1;
    const char *stop = obj.c_str() + end;
    bool first = true;
    while (p < stop) {
        while (p < stop && *p != '"') p++;
        if (p >= stop) break;
        p++;
        String item;
        while (p < stop && *p != '"') {
            if (*p == '\\' && p + 1 < stop) p++;
            item += *p++;
        }
        if (p < stop) p++;
        item.trim();
        if (item.length()) {
            if (!first) out += sep;
            out += item;
            first = false;
        }
    }
    return true;
}

// Parses actions:[{due,action},...] into newline-joined lastDues / lastActions
// (aligned 1:1). Returns false if the array is missing or not object-shaped.
static bool jsonActionObjects(const String &obj, String &actionsOut, String &duesOut) {
    actionsOut = "";
    duesOut = "";
    int at = obj.indexOf("\"actions\"");
    if (at < 0) return false;
    at = obj.indexOf('[', at);
    if (at < 0) return false;
    at++;
    while (at < (int)obj.length() &&
           (obj[at] == ' ' || obj[at] == '\n' || obj[at] == '\r' || obj[at] == '\t'))
        at++;
    if (at >= (int)obj.length() || obj[at] != '{') return false;

    bool first = true;
    int depth = 0;
    int objStart = -1;
    for (int i = at; i < (int)obj.length(); i++) {
        char c = obj[i];
        if (c == '{') {
            if (depth == 0) objStart = i;
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0 && objStart >= 0) {
                String one = obj.substring(objStart, i + 1);
                String due, act;
                if (!jsonField(one, "action", act)) act = "";
                if (!jsonField(one, "due", due)) due = "";
                act.trim();
                due.trim();
                if (act.length()) {
                    if (!first) {
                        actionsOut += '\n';
                        duesOut += '\n';
                    }
                    actionsOut += act;
                    duesOut += due;  // may be empty when due was null
                    first = false;
                }
                objStart = -1;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return actionsOut.length() > 0;
}

// Fills the shared note record the UI reads from. Called after a successful
// LLM turn so the counters and the list have real values.
static void parseFiling(const String &contentJson) {
    if (!jsonField(contentJson, "title", lastTitle)) lastTitle = "";
    if (!jsonField(contentJson, "kind", lastKind)) lastKind = "";
    if (!jsonField(contentJson, "due", lastDue)) lastDue = "";
    if (!jsonField(contentJson, "summary", lastSummary)) lastSummary = "";
    if (!jsonArrayJoined(contentJson, "topics", lastTopics)) lastTopics = "";
    // Prefer object actions [{due,action}]; fall back to legacy string[].
    if (!jsonActionObjects(contentJson, lastActions, lastDues)) {
        if (!jsonArrayJoined(contentJson, "actions", lastActions, "\n")) lastActions = "";
        if (!jsonArrayJoined(contentJson, "dues", lastDues, "\n")) lastDues = "";
    }
    // LLM schema historically used "facts"; some replies use "remember".
    if (!jsonArrayJoined(contentJson, "facts", lastFacts, "\n") &&
        !jsonArrayJoined(contentJson, "remember", lastFacts, "\n")) {
        lastFacts = "";
    }
    String sm;
    if (jsonField(contentJson, "someday", sm)) lastSomeday = (sm == "true");
    else lastSomeday = false;
    lastTitle.trim();
    lastKind.trim();
    lastDue.trim();
    lastDues.trim();
    lastSummary.trim();
    lastTopics.trim();
    lastActions.trim();
    lastFacts.trim();
    // If the model left top-level due empty, use the earliest action due.
    if (!lastDue.length() && lastDues.length()) {
        int cut = lastDues.indexOf('\n');
        lastDue = cut < 0 ? lastDues : lastDues.substring(0, cut);
        lastDue.trim();
        // Skip leading empty dues lines (null dues on early todo rows).
        while (!lastDue.length() && cut >= 0 && cut + 1 < (int)lastDues.length()) {
            int next = lastDues.indexOf('\n', cut + 1);
            lastDue = next < 0 ? lastDues.substring(cut + 1) : lastDues.substring(cut + 1, next);
            lastDue.trim();
            cut = next;
        }
    }
}

// ---------------------------------------------------------------- LLM stage

// Concrete relative-date anchors for one YYYY-MM-DD (Mon–Sun weeks).
// Avoids the model re-deriving 下周 from a conflicting wall-clock.
static bool filingDateAnchors(const char *iso10, char *wdName, size_t wdN, char *tom,
                              char *weekMon, char *weekSun, char *nextMon, char *nextSun,
                              char *nextFri) {
    if (!iso10 || strlen(iso10) < 10 || !tom || !weekMon || !weekSun || !nextMon ||
        !nextSun || !nextFri)
        return false;
    int y = 0, mo = 0, d = 0;
    if (sscanf(iso10, "%d-%d-%d", &y, &mo, &d) != 3) return false;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    time_t t0 = mktime(&tm);
    if (t0 == (time_t)-1) return false;
    struct tm local = *localtime(&t0);
    static const char *names[] = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                  "Thursday", "Friday", "Saturday"};
    if (wdName && wdN)
        snprintf(wdName, wdN, "%s", names[local.tm_wday % 7]);

    auto fmt = [](time_t t, char *out) {
        struct tm x = *localtime(&t);
        snprintf(out, 11, "%04d-%02d-%02d", x.tm_year + 1900, x.tm_mon + 1, x.tm_mday);
    };
    fmt(t0 + 24 * 3600, tom);
    // Monday-start week: days since Monday = (wday+6)%7 (Sun->6, Mon->0, ...)
    int sinceMon = (local.tm_wday + 6) % 7;
    time_t thisMon = t0 - (time_t)sinceMon * 24 * 3600;
    fmt(thisMon, weekMon);
    fmt(thisMon + 6 * 24 * 3600, weekSun);
    fmt(thisMon + 7 * 24 * 3600, nextMon);
    fmt(thisMon + 13 * 24 * 3600, nextSun);
    fmt(thisMon + 11 * 24 * 3600, nextFri);  // next week's Friday
    return true;
}

static int runLlm(const String &transcript, const String &outPath, CloudStageFn stage) {
    // Same destruction-order rule as runAsr: the client must outlive HTTPClient.
    NetworkClientSecure client;
    HTTPClient http;
    if (!httpStart(http, client, String(kApiBase) + "/chat/completions")) return -1;

    String q;
    escapeJson(transcript, q);

    // Prefer the recording day for relative dates (reprocess / backlog). Using the
    // device's "now" turns "下周" into the wrong week when a note is refiled later.
    char today[16] = "";
    char nowIso[24] = "";
    clockDateIso(today, sizeof(today));
    bool haveNow = clockNowIso(nowIso, sizeof(nowIso));
    bool fromRecording = createdAt.length() >= 10;

    char anchorDay[11] = "";
    char wdName[16] = "";
    char tom[11] = "", weekMon[11] = "", weekSun[11] = "";
    char nextMon[11] = "", nextSun[11] = "", nextFri[11] = "";
    bool haveAnchor = false;
    if (fromRecording) {
        memcpy(anchorDay, createdAt.c_str(), 10);
        anchorDay[10] = 0;
        haveAnchor = filingDateAnchors(anchorDay, wdName, sizeof(wdName), tom, weekMon,
                                       weekSun, nextMon, nextSun, nextFri);
    } else if (today[0]) {
        memcpy(anchorDay, today, 10);
        anchorDay[10] = 0;
        haveAnchor = filingDateAnchors(anchorDay, wdName, sizeof(wdName), tom, weekMon,
                                       weekSun, nextMon, nextSun, nextFri);
    }

    String body;
    body.reserve(q.length() + 3200);
    body += "{\"model\":\"";
    body += kLlmModel;
    body += "\",\"messages\":[";
    // Prompt: actions are [{due,action},...] — one object per occurrence.
    body += "{\"role\":\"system\",\"content\":\"";
    if (fromRecording) {
        body += "The note was recorded on ";
        body += createdAt.substring(0, 10);
        if (createdAt.length() >= 16) {
            body += " at ";
            body += createdAt.substring(11, 16);
        }
        body += ". That recording calendar day IS \\\"today\\\" for this filing. "
                "Resolve \\u4eca\\u5929/\\u660e\\u5929/\\u672c\\u5468/\\u4e0b\\u5468 "
                "and every other relative date ONLY against that day. "
                "Do NOT use the device's wall-clock day, even if mentioned elsewhere.\\n";
    } else if (today[0]) {
        body += "Today is ";
        body += today;
        body += " (";
        body += clockWeekday();
        body += "). Resolve every relative date against today.\\n";
    }
    if (haveAnchor) {
        body += "FIXED anchors for this note (use these exact dates):\\n";
        body += "  today=";
        body += anchorDay;
        body += " (";
        body += wdName;
        body += ")\\n  \\u660e\\u5929=";
        body += tom;
        body += "\\n  \\u672c\\u5468=";
        body += weekMon;
        body += " .. ";
        body += weekSun;
        body += "\\n  \\u4e0b\\u5468=";
        body += nextMon;
        body += " .. ";
        body += nextSun;
        body += "\\n  \\u4e0b\\u5468\\u4e00\\u5230\\u5468\\u4e94=";
        body += nextMon;
        body += " .. ";
        body += nextFri;
        body += "\\n";
    }
    body += "Chinese weeks run Monday to Sunday (\\u5468\\u4e00\\u5230\\u5468\\u65e5). "
            "Sunday still belongs to \\u672c\\u5468 -- the week is not over until Sunday night.\\n";
    body += "  - \\u672c\\u5468 / this week = Mon-Sun containing today.\\n";
    body += "  - \\u4e0b\\u5468 / next week = the FOLLOWING Mon-Sun "
            "(the Monday after this week's Sunday).\\n";
    body += "  - On Sunday, \\u4e0b\\u5468\\u4e00 is TOMORROW (the next calendar Monday), "
            "never a week later. Example: recorded Sunday 2026-11-15 -> "
            "\\u4e0b\\u5468\\u4e00\\u5230\\u5468\\u4e94 = 2026-11-16 .. 2026-11-20.\\n";
    body += "  - \\u672c\\u5468\\u65e5 = Sunday of this week. \\u4e0b\\u5468\\u65e5 = Sunday of next week.\\n";
    body += "  - \\u4e0b\\u5468\\u56db = Thursday of next week (the day after \\u4e0b\\u5468\\u4e09).\\n";
    body += "  - \\u672c\\u5468\\u56db / \\u8fd9\\u5468\\u56db = Thursday of THIS Mon-Sun week, "
            "even when today is Sunday and that Thursday is already past.\\n";
    body += "  - \\u4e0b\\u5468\\u5468\\u4e00\\u5230\\u5468\\u4e94 = Mon-Fri of next week.\\n";
    body += "File a short spoken note with this decision tree.\\n";
    body += "1. Does it require me to DO something, or be somewhere / online at a time?\\n";
    body += "   - yes, and it names a day, a date range, a weekday, or a clock time "
            "-> kind calendar. Put EVERY occurrence in actions[{due,action}]; "
            "set top-level due to the earliest action.due.\\n";
    body += "   - yes, but names no day and no time at all -> kind todo, due null, "
            "actions with due:null.\\n";
    body += "   - no, it is information worth keeping -> kind note, due null, actions [].\\n";
    body += "An appointment, trip, train/flight, meeting, or recurring punch-in/check-in "
            "counts as calendar even when phrased as a habit.\\n";
    body += "2. someday=true only for a want-for-later, not for dated work.\\n";
    body += "actions shape (required):\\n";
    body += "- actions is an array of objects {\\\"due\\\": string|null, \\\"action\\\": string}.\\n";
    body += "- One object per tickable occurrence. Same calendar day may appear multiple times.\\n";
    body += "- Example punch-in Mon-Fri 07:30+17:30 -> ten objects, each with its own due "
            "and action text (\\u8fdc\\u7a0b\\u6253\\u5361).\\n";
    body += "- Example two meetings one day + swim next day -> four objects with those dues.\\n";
    body += "- \\\"\\u4e0b\\u5468\\u6bcf\\u5929\\\" punch-in without weekend: Mon-Fri only, not Sat/Sun.\\n";
    body += "due / action.due ISO shapes:\\n";
    body += "  - day named, no clock time: YYYY-MM-DD\\n";
    body += "  - explicit clock (17:40 / \\u516b\\u70b9\\u534a): YYYY-MM-DDTHH:MM\\n";
    body += "Never invent a clock time. \\u4e0a\\u5348/\\u4e0b\\u5348/\\u4eca\\u665a/\\u65e9\\u4e0a without a "
            "number stay date-only -- do not default to 08:00.\\n";
    body += "\\\"\\u4eca\\u665a/\\u4eca\\u5929\\u665a\\u4e0a/\\u73b0\\u5728\\u9a6c\\u4e0a\\\" names today -> "
            "calendar with today's date. \\\"\\u660e\\u5929\\\" lunch/prep is calendar for tomorrow.\\n";
    body += "Vague undated habits with no week/day anchor are kind todo, due null.\\n";
    body += "Device-lab / UI-test notes (\\u5f55\\u97f3, pending, Sync/Call\\u5217\\u8868, "
            "\\u8fdb\\u5ea6\\u6761, \\u5d29\\u6e83, \\u79bb\\u7ebf\\u961f\\u5217, \\u8868\\u793a\\u60c5\\u51b5) "
            "are kind note even if they say tonight/now/need to test.\\n";
    body += "title is a short headline in the note's language. summary is one sentence. "
            "topics is 2 to 5 short tags.\\n";
    body += "actions vs facts:\\n";
    body += "- actions[].action = concrete tickable DO text.\\n";
    body += "- facts = non-tickable background only (place, password, constraint).\\n";
    body += "- Recurring punch-in / \\u6253\\u5361 / \\u8fdc\\u7a0b\\u6253\\u5361 MUST be actions "
            "objects, never only facts.\\n";
    body += "- kind=calendar that needs doing with empty actions is wrong.\\n";
    body += "Dates live on each actions[].due (and top-level due = earliest).\\n";
    // Only for live capture (no recording day): wall-clock helps 今晚/现在.
    // On reprocess, injecting device-now made 下周 resolve a week late
    // (e.g. recorded Sun 11-15 -> wrong Mon 11-23 instead of 11-16..11-20).
    if (haveNow && !fromRecording) {
        body += " The current local time is ";
        body += nowIso;
        body += ".";
    }
    body += "\"},";
    body += "{\"role\":\"user\",\"content\":\"";
    body += q;
    body += "\"}],";

    body += "\"response_format\":{\"type\":\"json_schema\",\"json_schema\":{"
            "\"name\":\"note_filing\",\"strict\":true,\"schema\":{"
            "\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\"},"
            "\"kind\":{\"type\":\"string\",\"enum\":[\"calendar\",\"todo\",\"note\"]},"
            "\"due\":{\"type\":[\"string\",\"null\"]},"
            "\"someday\":{\"type\":\"boolean\"},"
            "\"summary\":{\"type\":\"string\"},"
            "\"topics\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
            "\"actions\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
            "\"due\":{\"type\":[\"string\",\"null\"]},"
            "\"action\":{\"type\":\"string\"}},"
            "\"required\":[\"due\",\"action\"],\"additionalProperties\":false}},"
            "\"facts\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}},"
            "\"required\":[\"title\",\"kind\",\"due\",\"someday\",\"summary\",\"topics\","
            "\"actions\",\"facts\"],"
            "\"additionalProperties\":false}}},";
    // qwen3.7-plus is a hybrid model with thinking ON by default. With thinking
    // enabled it emits a long reasoning_content preamble (measured: over 60% of
    // output tokens) and the JSON arrives many seconds later. For this fixed
    // extraction task the reasoning adds nothing, so turn it off: measured
    // 14.4 s -> 4.3 s on the same note.
    body += "\"enable_thinking\":false,";
    body += "\"temperature\":0.2,\"stream\":false}";

    if (stage) stage("ORGANIZING", 3);

    int code = http.POST((uint8_t *)body.c_str(), body.length());
    if (code <= 0) {
        setErr("llm net %d", code);
        http.end();
        return code < 0 ? code : -1;
    }

    // Both success and error bodies are worth keeping next to the audio:
    // nothing downstream parses this file yet, so honesty beats tidiness.
    File out = SD_MMC.open(outPath.c_str(), FILE_WRITE);
    if (!out) {
        setErr("card write");
        http.end();
        return -1;
    }
    int written = http.writeToStream(&out);
    out.close();
    http.end();

    if (code != 200) {
        setErr("llm http %d", code);
        return code;
    }
    if (written <= 0) {
        setErr("llm empty");
        return -1;
    }

    // Re-read the reply so the filing fields can be extracted. The body was
    // streamed to the card to avoid holding it in RAM, so this costs one more
    // small read from the card rather than a second copy in memory.
    File back = SD_MMC.open(outPath.c_str(), FILE_READ);
    if (back) {
        String payload;
        payload.reserve((size_t)back.size() + 1);
        while (back.available()) payload += (char)back.read();
        back.close();

        String content;
        if (extractContent(payload, content)) parseFiling(content);

        // A clean, small record next to the raw response: title, kind, due.
        // The raw file stays for debugging; this one is what the UI reads.
        char metaPath[64];
        snprintf(metaPath, sizeof(metaPath), "%s", outPath.c_str());
        // outPath ends with ".json"; write ".meta.json" beside it.
        size_t len = strlen(metaPath);
        if (len > 5) {
            metaPath[len - 5] = 0;
            strncat(metaPath, ".meta.json", sizeof(metaPath) - strlen(metaPath) - 1);
            File meta = SD_MMC.open(metaPath, FILE_WRITE);
            if (meta) {
                String m = "{\"title\":\"";
                String esc;
                escapeJson(lastTitle, esc);
                m += esc;
                m += "\",\"kind\":\"";
                m += lastKind;
                m += "\",\"due\":";
                if (lastDue.length()) {
                    m += "\"";
                    m += lastDue;
                    m += "\"";
                } else {
                    m += "null";
                }
                m += ",\"someday\":";
                m += lastSomeday ? "true" : "false";
                // Summary and topics are what make the web card useful; they
                // were previously dropped here even though the model returned
                // them and the raw .json still holds them.
                m += ",\"summary\":\"";
                escapeJson(lastSummary, esc);
                m += esc;
                m += "\",\"topics\":\"";
                escapeJson(lastTopics, esc);
                m += esc;
                // actions:[{due,action},...] — primary schedule + tick labels.
                m += "\",\"actions\":[";
                {
                    bool first = true;
                    int aStart = 0, dStart = 0;
                    while (aStart <= (int)lastActions.length()) {
                        int aCut = lastActions.indexOf('\n', aStart);
                        String act = aCut < 0 ? lastActions.substring(aStart)
                                              : lastActions.substring(aStart, aCut);
                        act.trim();
                        String dueOne;
                        if (dStart <= (int)lastDues.length()) {
                            int dCut = lastDues.indexOf('\n', dStart);
                            dueOne = dCut < 0 ? lastDues.substring(dStart)
                                              : lastDues.substring(dStart, dCut);
                            dueOne.trim();
                            dStart = dCut < 0 ? (int)lastDues.length() + 1 : dCut + 1;
                        }
                        if (act.length()) {
                            if (!first) m += ",";
                            m += "{\"due\":";
                            if (dueOne.length()) {
                                m += "\"";
                                m += dueOne;
                                m += "\"";
                            } else {
                                m += "null";
                            }
                            m += ",\"action\":\"";
                            escapeJson(act, esc);
                            m += esc;
                            m += "\"}";
                            first = false;
                        }
                        if (aCut < 0) break;
                        aStart = aCut + 1;
                    }
                }
                m += "],\"facts\":\"";
                escapeJson(lastFacts, esc);
                m += esc;
                // Derived dues[] keeps calendar / memoActiveOnDate working.
                m += "\",\"dues\":[";
                if (lastDues.length()) {
                    bool first = true;
                    int start = 0;
                    while (start <= (int)lastDues.length()) {
                        int cut = lastDues.indexOf('\n', start);
                        String one = cut < 0 ? lastDues.substring(start)
                                             : lastDues.substring(start, cut);
                        one.trim();
                        if (one.length()) {
                            if (!first) m += ",";
                            m += "\"";
                            m += one;
                            m += "\"";
                            first = false;
                        }
                        if (cut < 0) break;
                        start = cut + 1;
                    }
                }
                m += "],\"created\":\"";
                m += createdAt;
                m += "\"}";
                meta.print(m);
                meta.close();
            }
        }
    }

    int nAct = 0;
    if (lastActions.length()) {
        nAct = 1;
        for (int i = 0; i < (int)lastActions.length(); i++)
            if (lastActions[i] == '\n') nAct++;
    }
    Serial.printf("[llm] %d bytes, kind=%s due=%s actions=%d someday=%d title=%s\n", written,
                  lastKind.c_str(), lastDue.length() ? lastDue.c_str() : "-", nAct,
                  (int)lastSomeday, lastTitle.c_str());
    return 200;
}

// No longer clones sibling calendar files.
//
// Multi-day schedules stay on one note as actions[{due,action},...] (also
// mirrored into dues[] for matching). No sibling clones.
int cloudExpandExtraDues(Kind kind, const char *title) {
    (void)kind;
    (void)title;
    if (lastActions.length()) {
        int n = 1;
        for (int i = 0; i < (int)lastActions.length(); i++)
            if (lastActions[i] == '\n') n++;
        Serial.printf("[file] keeping 1 note with %d actions (no clones)\n", n);
    }
    return 0;
}

// ---------------------------------------------------------------- pipeline

// Reprocesses a note already on the card and renames it to <kind><NNN> once the
// LLM has decided its box. Used by the console `r` command.
int cloudReprocessToKind(const char *baseName) {
    int rc = cloudReprocess(baseName);
    if (rc != 0) return rc;
    Kind target = kindFromKey(cloudLastKind());
    char filedBase[24] = "";
    char wavInBox[80];
    snprintf(wavInBox, sizeof(wavInBox), "/fieldnote/%s/%s.wav", kindFolder(target),
             baseName);
    const char *prefix = kindKey(target);
    bool stay = SD_MMC.exists(wavInBox) && prefix && prefix[0] &&
                !strncmp(baseName, prefix, strlen(prefix));
    if (stay) {
        snprintf(filedBase, sizeof(filedBase), "%s", baseName);
        Serial.printf("[reprocess] %s stays in %s/\n", baseName, kindFolder(target));
    } else {
        int serial = fileNoteAs(baseName, target, filedBase, sizeof(filedBase));
        if (serial <= 0) return rc;
        Serial.printf("[reprocess] %s -> %s/%s\n", baseName, kindFolder(target), filedBase);
    }
    addMemo(filedBase, cloudLastTitle()[0] ? cloudLastTitle() : filedBase, target,
            cloudLastDue(), cloudLastSomeday(), cloudLastSummary(), cloudLastTopics(),
            cloudLastActions(), cloudLastFacts(), cloudCreatedAt(), cloudLastDues());
    cloudExpandExtraDues(target, cloudLastTitle());
    return rc;
}

struct TranscribeJob {
    const char *wavPath;
    char *out;
    size_t outLen;
    volatile bool done;
    int rc;
};

static void transcribeTask(void *arg) {
    TranscribeJob *job = (TranscribeJob *)arg;
    job->rc = -1;
    if (!job->wavPath || !job->out || job->outLen < 2) {
        job->done = true;
        vTaskDelete(nullptr);
        return;
    }
    job->out[0] = 0;
    String transcript;
    String asrPath = job->wavPath;
    int dot = asrPath.lastIndexOf('.');
    if (dot > 0) asrPath = asrPath.substring(0, dot) + ".asr.json";
    else asrPath += ".asr.json";
    int http = runAsr(String(job->wavPath), asrPath, transcript, nullptr);
    if (http != 200) {
        job->rc = http < 0 ? http : -http;
        job->done = true;
        vTaskDelete(nullptr);
        return;
    }
    transcript.trim();
    if (!transcript.length()) {
        setErr("silent note");
        job->rc = -1;
        job->done = true;
        vTaskDelete(nullptr);
        return;
    }
    size_t n = transcript.length();
    if (n >= job->outLen) n = job->outLen - 1;
    memcpy(job->out, transcript.c_str(), n);
    job->out[n] = 0;
    job->rc = 0;
    job->done = true;
    vTaskDelete(nullptr);
}

int cloudTranscribeOnTask(const char *wavPath, char *out, size_t outLen) {
    static TranscribeJob job;
    job.wavPath = wavPath;
    job.out = out;
    job.outLen = outLen;
    job.rc = -1;
    job.done = false;
    BaseType_t ok = xTaskCreate(transcribeTask, "asr", 28 * 1024, &job, 5, nullptr);
    if (ok != pdPASS) return -1;
    while (!job.done) {
        netServePending();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return job.rc;
}

int cloudReprocess(const char *baseName) {
    if (!baseName || !baseName[0]) return -1;
    // Drop any previous recording's createdAt so runLlm anchors relative dates
    // to this WAV's mtime, not the last live capture.
    cloudSetCreatedAt("");
    // The note may live in any of the three folders; find it first.
    char wav[64] = "";
    const char *folders[] = {"calendar", "todos", "notes"};
    for (const char *f : folders) {
        snprintf(wav, sizeof(wav), "/fieldnote/%s/%s.wav", f, baseName);
        if (SD_MMC.exists(wav)) break;
        wav[0] = 0;
    }
    if (!wav[0]) {
        // Legacy flat layout.
        snprintf(wav, sizeof(wav), "/fieldnote/%s.wav", baseName);
        if (!SD_MMC.exists(wav)) {
            setErr("no such wav");
            return -1;
        }
    }
    return cloudProcessNoteOnTask(wav, baseName, nullptr, true);
}

// The Arduino loop task has an 8 KB stack (CONFIG_ARDUINO_LOOP_STACK_SIZE).
// An HTTPS request holding HTTPClient + NetworkClientSecure plus the response
// String does not fit: measured Guru Meditation (InstrFetchProhibited, PC 0)
// right after a successful ASR parse, which lost the transcript even though
// the API had answered. Run the pipeline on its own task with a real stack.
struct PipelineJob {
    const char *wavPath;
    const char *baseName;
    CloudStageFn stage;
    bool skipAsr;
    int rc;
};

static void pipelineTask(void *arg) {
    PipelineJob *job = (PipelineJob *)arg;
    job->rc = cloudProcessNote(job->wavPath, job->baseName, job->stage, job->skipAsr);
    vTaskDelete(nullptr);
}

int cloudProcessNoteOnTask(const char *wavPath, const char *baseName, CloudStageFn stage,
                           bool skipAsr) {
    static PipelineJob job;
    job.wavPath = wavPath;
    job.baseName = baseName;
    job.stage = stage;
    job.skipAsr = skipAsr;
    job.rc = -1;
    // 28 KB is comfortably above the ~12 KB peak this path needs once TLS
    // buffers and the two response Strings are live at the same time.
    BaseType_t ok = xTaskCreate(pipelineTask, "cloud", 28 * 1024, &job, 5, nullptr);
    if (ok != pdPASS) return -1;
    // Wait for the pipeline, keeping the web server and the panel alive.
    //
    // A note takes roughly 20 s to process (upload, ASR, LLM). Blocking here with
    // nothing else running meant the browser got no response for that whole time and
    // the device showed whatever screen it had before -- the user could not tell
    // whether a backlog was being worked through or the device had hung. Pumping both
    // the web server and a progress repaint on this tick fixes both.
    uint32_t lastPaint = 0;
    while (job.rc == -1) {
        netServePending();
        if (job.stage && queueBusy()) {
            uint32_t now = millis();
            if (now - lastPaint > 1200) {
                lastPaint = now;
                // A stage callback was supplied, which means this run is the
                // background queue rather than a foreground recording. Only then is
                // there a progress screen to draw: a foreground recording already
                // owns the panel with its own stage display.
                showQueueProgress();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return job.rc;
}

static bool readWholeFile(const String &path, String &out) {
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f) return false;
    out = "";
    out.reserve((size_t)f.size() + 1);
    while (f.available()) out += (char)f.read();
    f.close();
    return true;
}

int cloudProcessNote(const char *wavPath, const char *baseName, CloudStageFn stage,
                     bool skipAsr) {
    errBuf[0] = 0;
    transcriptBuf[0] = 0;
    lastSeconds = 0;
    lastDues = "";
    lastDue = "";
    lastKind = "";
    lastTitle = "";
    if (!wavPath || !baseName) return -1;

    // Sidecars sit beside the WAV, wherever it currently lives. Deriving the
    // directory from the WAV path keeps the pipeline usable while the note is
    // still in the staging folder, before it is filed into a kind folder.
    String base = wavPath;
    int slash = base.lastIndexOf('/');
    if (slash > 0) base = base.substring(0, slash + 1);
    else base = "/fieldnote/";
    base += baseName;

    // Prefer existing meta `created` (true speaking day) over WAV mtime, which
    // can drift after copy/sync. Then fall back to WAV lastWrite.
    if (createdAt.length() < 10) {
        String metaBody;
        if (readWholeFile(base + ".meta.json", metaBody)) {
            String c;
            if (jsonField(metaBody, "created", c) && c.length() >= 10) {
                createdAt = c;
                Serial.printf("[pipe] created from meta %s\n", createdAt.c_str());
            }
        }
    }
    if (createdAt.length() < 10) {
        File wf = SD_MMC.open(wavPath, FILE_READ);
        if (wf) {
            time_t stamped = wf.getLastWrite();
            wf.close();
            if (stamped > 100000) {
                struct tm tm;
                if (localtime_r(&stamped, &tm)) {
                    char buf[20];
                    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d",
                             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                             tm.tm_min);
                    createdAt = buf;
                    Serial.printf("[pipe] created from wav mtime %s\n", createdAt.c_str());
                }
            }
        }
    }

    String transcript;
    int rc = 200;
    String txtPath = base + ".txt";
    if (skipAsr) {
        // Re-file only: keep the spoken words, refresh meta via LLM.
        if (readWholeFile(txtPath, transcript)) {
            transcript.trim();
            Serial.printf("[pipe] skip asr, txt %u chars\n", (unsigned)transcript.length());
        }
        if (!transcript.length()) {
            String asrBody;
            if (readWholeFile(base + ".asr.json", asrBody) &&
                cloudParseAsr(asrBody, transcript)) {
                transcript.trim();
                Serial.printf("[pipe] skip asr, asr.json %u chars\n",
                              (unsigned)transcript.length());
            }
        }
        if (!transcript.length()) {
            // Sidecars wiped (console `s`) or never filed: fall back to ASR so
            // `r all` can rebuild meta from the WAV instead of failing empty.
            Serial.printf("[pipe] skip asr: no transcript, falling back to ASR\n");
            skipAsr = false;
        } else {
            strncpy(transcriptBuf, transcript.c_str(), sizeof(transcriptBuf) - 1);
            transcriptBuf[sizeof(transcriptBuf) - 1] = 0;
            if (stage) stage("ORGANIZING", 3);
        }
    }
    if (!skipAsr) {
        rc = runAsr(String(wavPath), base + ".asr.json", transcript, stage);
        Serial.printf("[pipe] asr rc=%d transcript=%u chars\n", rc,
                      (unsigned)transcript.length());
        if (rc != 200) return rc;

        if (!transcript.length()) {
            setErr("silent note");
            return -1;
        }

        Serial.printf("[pipe] writing %s\n", txtPath.c_str());
        File txt = SD_MMC.open(txtPath.c_str(), FILE_WRITE);
        if (!txt) {
            Serial.printf("[pipe] open failed for %s\n", txtPath.c_str());
            setErr("card write");
            return -1;
        }
        size_t wrote = txt.print(transcript);
        txt.close();
        Serial.printf("[pipe] wrote %u bytes, exists=%d\n", (unsigned)wrote,
                      (int)SD_MMC.exists(txtPath.c_str()));
    }

    rc = runLlm(transcript, base + ".json", stage);
    Serial.printf("[pipe] llm rc=%d\n", rc);
    if (rc != 200) return rc;

    // The LLM reply is on the card; what remains is the caller renaming the files
    // into their box. Announcing that here rather than in the queue keeps the stage
    // sequence in one place, and gives the progress screen a final state to show
    // instead of stopping at ORGANIZING while the rename happens off-screen.
    if (stage) stage("SAVING", 4);
    return 0;
}

// ---------------------------------------------------------------- ask memory
//
// Answers a question from what is already stored.
//
// The whole design goal is that the reply comes from the card, not from the
// model. A general assistant asked "what should I do today" invents plausible
// commitments; this one is given only the filed notes and told to say so when
// they do not contain the answer. That is the difference between the device
// feeling like a memory and feeling like a chatbot with no context.

// Packs the note index into the prompt.
//
// Title, summary, due, open actions, and facts. Facts are the durable details
// (phone numbers, model numbers, "cash only") that questions ask about; leaving
// them out made the model say "no number" for a note whose only job was to hold
// one. Full transcripts stay off the prompt — too large for no extra signal once
// filing fields are present.
//
// The in-RAM list stops at 48. Ask reads the card instead, and keeps the notes
// that best match the question (newer ones win a tie) up to this many. The
// prompt still stops at kAskMaxBody so a long card cannot blow the request.
static const int kMaxAskNotes = 128;
static const int kAskMaxBody = 24000;

// Only the sort key stays in RAM. The prompt text is loaded from the card again
// for the notes that make the cut, so this table stays a few kilobytes.
struct AskPick {
    char file[24];
    char created[18];
    Kind kind;
    int score;
};

static AskPick askPick[kMaxAskNotes];

static bool askPickWins(const AskPick &cur, const AskPick &prev) {
    return cur.score > prev.score ||
           (cur.score == prev.score && strcmp(prev.created, cur.created) < 0);
}

// Best match at index 0. Once full, a weaker note is dropped.
static void askInsert(int &n, AskPick cur) {
    if (n >= kMaxAskNotes && !askPickWins(cur, askPick[n - 1])) return;
    int limit = n < kMaxAskNotes ? n : kMaxAskNotes - 1;
    int j = limit;
    while (j > 0 && askPickWins(cur, askPick[j - 1])) {
        askPick[j] = askPick[j - 1];
        j--;
    }
    askPick[j] = cur;
    if (n < kMaxAskNotes) n++;
}

// Bytes in one UTF-8 code point starting at `c`. Used to slide 2-glyph windows
// over Chinese text when scoring note↔question overlap.
static int utf8Len(uint8_t c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

// How strongly a note matches the question.
//
// Newest-first alone fails once the card fills past kMaxAskNotes: a week-old
// shopping note loses to twenty newer recordings even when the question names it
// ("M4螺丝"). Score by 2-glyph / 2-byte windows from the note fields that also
// appear in the question; ties still break by `created`.
static int askOverlapScore(const MemoItem *m, const char *q) {
    if (!m || !q || !q[0]) return 0;
    const char *fields[] = {m->title, m->summary, m->topics, m->actions, m->facts, m->due};
    int score = 0;
    for (const char *field : fields) {
        if (!field || !field[0]) continue;
        const char *p = field;
        while (*p) {
            int a = utf8Len((uint8_t)*p);
            if (!p[a]) break;
            int b = utf8Len((uint8_t)p[a]);
            // Skip pure whitespace windows.
            if (!((a == 1 && (p[0] == ' ' || p[0] == '\n' || p[0] == '\r' || p[0] == ',')) ||
                  (a == 1 && b == 1 && (p[1] == ' ' || p[1] == '\n' || p[1] == '\r')))) {
                char win[16];
                int n = a + b;
                if (n < (int)sizeof(win)) {
                    memcpy(win, p, n);
                    win[n] = 0;
                    if (strstr(q, win)) score += (a >= 3 ? 3 : 2);  // CJK window weighs more
                }
            }
            p += a;
        }
        // Whole title hit is decisive ("买M4螺丝及支付提示" inside a longer ask).
        if (field == m->title && field[0] && strstr(q, field)) score += 50;
    }
    return score;
}

// Drops bytes that are not part of a valid UTF-8 sequence.
//
// The prompt is assembled from fields that are read back from meta.json on the
// card, and a truncated field leaves a lead byte with no continuations. That makes
// the whole request body invalid JSON and the API answers "Required body invalid"
// with no hint about which field broke -- which is exactly how this was found.
//
// Fixing the truncation at the source (store.cpp copyUtf8/fieldStr) is the real
// repair; this is the guard that keeps one bad byte in one old file from taking
// down every question. Invalid bytes become '?' rather than being silently dropped,
// so a reader can still tell where the text was cut.
static void sanitizeUtf8(String &s) {
    String out;
    out.reserve(s.length());
    size_t i = 0;
    while (i < s.length()) {
        uint8_t c = (uint8_t)s[i];
        int need = 0;
        if (c < 0x80) need = 0;
        else if ((c & 0xE0) == 0xC0) need = 1;
        else if ((c & 0xF0) == 0xE0) need = 2;
        else if ((c & 0xF8) == 0xF0) need = 3;
        else {
            // A continuation byte or an invalid lead: not recoverable.
            out += '?';
            i++;
            continue;
        }
        if (i + need >= s.length()) {
            out += '?';
            i++;
            continue;
        }
        bool ok = true;
        for (int k = 1; k <= need; k++) {
            if (((uint8_t)s[i + k] & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            out += '?';
            i++;
            continue;
        }
        for (int k = 0; k <= need; k++) out += s[i + k];
        i += need + 1;
    }
    if (out != s) Serial.println("[ask] sanitized invalid UTF-8 in the prompt");
    s = out;
}

// Date-scope filters for ask prompts.
//
// Rule text alone was not enough: "what should I do today" still pulled in
// next Monday's 远程打卡 because that note sat in the index with a future due.
// Dropping out-of-range calendar rows here keeps the model from seeing them.
static bool askQuestionAboutToday(const char *q) {
    if (!q || !q[0]) return false;
    // The fixed today question and common voice phrasings.
    if (strstr(q, "今天之后")) return false;
    return strstr(q, "今天") != nullptr || strstr(q, "今日") != nullptr;
}

static bool askQuestionAfterToday(const char *q) {
    return q && strstr(q, "今天之后");
}

// True when `due` is a clock time earlier today. Date-only dues are not past;
// the model was skipping a 15:30 meeting once the clock had moved on.
static bool isoHasClock(const char *iso) {
    return iso && strlen(iso) >= 16 && iso[10] == 'T' && iso[13] == ':';
}

// Puts clock times and 上午/下午/晚上 where the model cannot miss them.
// Filing often shortens "今天晚上浇花" to "浇花", so the spoken line is read
// only when the saved fields themselves have no part-of-day word.
static void noteTimeCues(String &out, const MemoItem *m, bool scopeToday, const char *today,
                         const char *nowIso) {
    char clocks[4][6];
    int nClocks = 0;
    const char *sources[2] = {m->dues[0] ? m->dues : nullptr, m->due[0] ? m->due : nullptr};
    for (int s = 0; s < 2 && nClocks < 4; s++) {
        const char *p = sources[s];
        if (!p) continue;
        while (*p && nClocks < 4) {
            while (*p == '\n' || *p == '\r') p++;
            if (!*p) break;
            if (isoHasClock(p)) {
                bool onToday = !scopeToday || (today && today[0] && !strncmp(p, today, 10));
                if (onToday) {
                    char hhmm[6] = {p[11], p[12], ':', p[14], p[15], 0};
                    bool dup = false;
                    for (int i = 0; i < nClocks; i++) {
                        if (!strcmp(clocks[i], hhmm)) dup = true;
                    }
                    if (!dup) {
                        memcpy(clocks[nClocks], hhmm, 6);
                        nClocks++;
                    }
                }
            }
            const char *nl = strchr(p, '\n');
            if (!nl) break;
            p = nl + 1;
        }
    }
    if (nClocks) {
        out += " [time";
        for (int i = 0; i < nClocks; i++) {
            out += " ";
            out += clocks[i];
        }
        out += "]";
    }

    static const char *words[] = {
        "凌晨", "早上", "上午", "中午", "下午", "傍晚", "晚上", "今晚"
    };
    String bag;
    bag.reserve(200);
    bag += m->title;
    bag += "\n";
    bag += m->summary;
    bag += "\n";
    bag += m->actions;
    bool inFields = false;
    for (const char *w : words) {
        if (bag.indexOf(w) >= 0) inFields = true;
    }
    if (!inFields) {
        char path[80];
        notePath(path, sizeof(path), m->kind, m->file, ".txt");
        File f = SD_MMC.open(path, FILE_READ);
        if (f) {
            char buf[180];
            size_t n = f.read((uint8_t *)buf, sizeof(buf) - 1);
            f.close();
            buf[n] = 0;
            bag = buf;
        }
    }
    bool started = false;
    for (const char *w : words) {
        if (bag.indexOf(w) < 0) continue;
        if (!started) {
            out += " [when:";
            started = true;
        }
        out += " ";
        out += w;
    }
    if (started) out += "]";

    // Today's ask separates what is already over from what has not reached its time.
    // A clock wins. With only 下午/晚上, the part of day ends at a fixed hour.
    // No clock and no part of day means the day itself is not over.
    if (scopeToday && nowIso && strlen(nowIso) >= 16) {
        int nowMin = ((nowIso[11] - '0') * 10 + (nowIso[12] - '0')) * 60 +
                     ((nowIso[14] - '0') * 10 + (nowIso[15] - '0'));
        bool anyPast = false;
        bool anyAhead = false;
        for (int i = 0; i < nClocks; i++) {
            int mins = ((clocks[i][0] - '0') * 10 + (clocks[i][1] - '0')) * 60 +
                       ((clocks[i][3] - '0') * 10 + (clocks[i][4] - '0'));
            if (mins < nowMin) anyPast = true;
            else anyAhead = true;
        }
        if (!nClocks) {
            int endMin = -1;
            struct Part {
                const char *word;
                int end;
            };
            static const Part parts[] = {
                {"凌晨", 6 * 60}, {"早上", 12 * 60}, {"上午", 12 * 60}, {"中午", 14 * 60},
                {"下午", 18 * 60}, {"傍晚", 19 * 60}, {"晚上", 24 * 60}, {"今晚", 24 * 60},
            };
            for (const Part &part : parts) {
                if (bag.indexOf(part.word) < 0) continue;
                if (part.end > endMin) endMin = part.end;
            }
            if (endMin < 0) anyAhead = true;
            else if (nowMin >= endMin) anyPast = true;
            else anyAhead = true;
        }
        if (anyPast) out += " [passed]";
        if (anyAhead) out += " [still ahead]";
    }
}

// True when `due` is a clock time earlier today. Date-only dues are not past;
// the model was skipping a 15:30 meeting once the clock had moved on.
static bool dueEarlierToday(const char *due, const char *nowIso) {
    if (!due || !nowIso || strlen(due) < 16 || strlen(nowIso) < 16) return false;
    if (strncmp(due, nowIso, 10) != 0 || due[10] != 'T') return false;
    return strncmp(due + 11, nowIso + 11, 5) < 0;
}

static String buildMemoryIndex(const char *question) {
    String out;
    out.reserve(kAskMaxBody);

    char today[16] = "";
    char nowIso[24] = "";
    clockDateIso(today, sizeof(today));
    clockNowIso(nowIso, sizeof(nowIso));
    const bool scopeToday = askQuestionAboutToday(question);
    const bool scopeAfter = askQuestionAfterToday(question);

    // Each box is read from the card. The in-RAM list stops at 48, so a later
    // recording such as note027 never reached this prompt. Score against the
    // question, then break ties by `created` (ISO 8601, newer first).
    static char stems[160][24];
    int scanned = 0;
    int n = 0;
    for (Kind k : {Kind::Calendar, Kind::Todo, Kind::Note}) {
        int found = listKindAudio(k, stems, 160);
        scanned += found;
        for (int i = 0; i < found; i++) {
            MemoItem note;
            if (!loadNoteMeta(k, stems[i], &note)) continue;
            // Undated todos have no day to compare. The home TODOS row still lists
            // them; today's ask does not. A todo is included only when due today.
            if (scopeToday && note.kind == Kind::Todo) {
                if (note.someday || !memoActiveOnDate(&note, today)) continue;
            }
            // Calendar rows: match on due or any dues[] day so a Mon–Fri punch-in
            // (earliest due = Monday) still answers "今天" on Wednesday, and stays
            // out of Sunday's today-ask.
            if (note.kind == Kind::Calendar && today[0] && (note.due[0] || note.dues[0])) {
                if (scopeToday && !memoActiveOnDate(&note, today)) continue;
                if (scopeAfter && memoActiveOnDate(&note, today)) {
                    // Still include if any dues day is strictly after today.
                    bool later = false;
                    const char *p = note.dues[0] ? note.dues : note.due;
                    while (p && *p) {
                        while (*p == '\n' || *p == '\r') p++;
                        if (!*p) break;
                        if (strncmp(p, today, 10) > 0) {
                            later = true;
                            break;
                        }
                        const char *nl = strchr(p, '\n');
                        if (!nl) {
                            if (!note.dues[0] && note.due[0] && strncmp(note.due, today, 10) > 0)
                                later = true;
                            break;
                        }
                        p = nl + 1;
                    }
                    if (!later && note.due[0] && strncmp(note.due, today, 10) > 0) later = true;
                    if (!later) continue;
                }
            }
            AskPick cur = {};
            strncpy(cur.file, note.file, sizeof(cur.file) - 1);
            strncpy(cur.created, note.created, sizeof(cur.created) - 1);
            cur.kind = note.kind;
            cur.score = askOverlapScore(&note, question);
            askInsert(n, cur);
        }
    }
    Serial.printf("[ask] card %d note(s), kept %d\n", scanned, n);

    int counted = 0;
    int hit = 0;
    for (int i = 0; i < n && counted < kMaxAskNotes; i++) {
        MemoItem loaded;
        if (!loadNoteMeta(askPick[i].kind, askPick[i].file, &loaded)) continue;
        const MemoItem *m = &loaded;

        // Budget guard: stop adding rather than building a body the API rejects.
        if (out.length() > kAskMaxBody - 400) break;

        if (askPick[i].score > 0) hit++;

        out += "- ";
        out += kindKey(m->kind);
        if (m->created[0]) {
            out += " ";
            out += m->created;
        }
        out += ": ";
        out += m->title;
        if (m->due[0]) {
            out += " (due ";
            out += m->due;
            if (scopeToday && dueEarlierToday(m->due, nowIso))
                out += ", earlier today, must mention";
            out += ")";
        }
        if (m->dues[0] && strchr(m->dues, '\n')) {
            out += " [dues: ";
            String d = m->dues;
            d.replace("\n", ", ");
            out += d;
            out += "]";
            if (scopeToday) {
                const char *p = m->dues;
                bool earlier = false;
                while (p && *p) {
                    while (*p == '\n' || *p == '\r') p++;
                    if (!*p) break;
                    if (dueEarlierToday(p, nowIso)) {
                        earlier = true;
                        break;
                    }
                    const char *nl = strchr(p, '\n');
                    if (!nl) break;
                    p = nl + 1;
                }
                if (earlier) out += " [earlier today, must mention]";
            }
        }
        if (scopeToday) {
            if (memoActiveOnDate(m, today)) noteTimeCues(out, m, true, today, nowIso);
        } else if (m->due[0] || m->dues[0]) {
            noteTimeCues(out, m, false, today, nowIso);
        }
        if (m->summary[0]) {
            out += ". ";
            out += m->summary;
        }
        // Facts are reference-only fields (numbers, names, "cash only"). They are
        // why the user asks from memory; summary alone often only says that a
        // fact was recorded, not what it was.
        if (m->facts[0]) {
            String facts = m->facts;
            int start = 0;
            while (start < (int)facts.length()) {
                int nl = facts.indexOf('\n', start);
                String one = (nl < 0) ? facts.substring(start) : facts.substring(start, nl);
                one.trim();
                if (one.length()) {
                    out += " [fact: ";
                    out += one;
                    out += "]";
                }
                if (nl < 0) break;
                start = nl + 1;
            }
        }
        // Every action goes into the ask index for now.
        //
        // Open/Done lives in <base>.done for the web/phone UI only. Until we
        // decide Ask should hide finished work, ignore doneMask here so ticking
        // a circle on the site does not change BOOT double-tap answers.
        if (m->actions[0]) {
            int nOcc = memoOccurrenceCount(m);
            for (int ai = 0; ai < nOcc && ai < 16; ai++) {
                char dueOne[24] = "";
                char actOne[160] = "";
                memoNthOccurrence(m, ai, dueOne, sizeof(dueOne), actOne, sizeof(actOne));
                if (!actOne[0]) continue;
                out += " [todo: ";
                if (dueOne[0]) {
                    out += dueOne;
                    out += " ";
                }
                out += actOne;
                out += "]";
            }
        }
        out += "\n";
        counted++;
    }
    Serial.printf("[ask] index %u chars from %d note(s) (%d question hits)\n",
                  (unsigned)out.length(), counted, hit);
    return out;
}

int cloudLoadAnswer(const char *path, char *out, size_t n) {
    if (!path || !out || n == 0) return -1;
    out[0] = 0;
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return -1;
    size_t want = n - 1;
    size_t got = f.read((uint8_t *)out, want);
    f.close();
    out[got] = 0;
    // Strip a trailing newline: it would otherwise become a blank last page.
    while (got > 0 && (out[got - 1] == '\n' || out[got - 1] == '\r')) out[--got] = 0;
    // If the read filled the buffer, the cut may have landed inside a multi-byte
    // character. A Chinese answer is 3 bytes per glyph, so a 2400-byte buffer cuts
    // mid-character two times in three -- and that orphan byte renders as a blank
    // cell at the end of the last page.
    if (got + 1 >= n) {
        size_t cut = got;
        while (cut > 0 && ((uint8_t)out[cut] & 0xC0) == 0x80) cut--;
        out[cut] = 0;
        got = cut;
        Serial.println("[ask] reply truncated at a character boundary");
    }
    return (int)got;
}

int cloudAskMemory(const char *question, const char *outPath, CloudStageFn stage) {
    errBuf[0] = 0;
    if (!question || !question[0] || !outPath) return -1;
    if (!keyConfigured()) {
        setErr("no api key");
        return -1;
    }

    String index = buildMemoryIndex(question);
    if (!index.length()) {
        setErr("nothing stored yet");
        return -1;
    }

    // Last line of defence. The fields inside `index` come from meta.json on the
    // card, and an old file written before the truncation fix can still hold a
    // partial character. Cleaning here means one bad byte cannot cost the whole
    // question -- and the line it prints says whether the source fix is holding.
    sanitizeUtf8(index);

    NetworkClientSecure client;
    HTTPClient http;
    if (!httpStart(http, client, String(kApiBase) + "/chat/completions")) return -1;

    String q;
    escapeJson(question, q);
    String ctx;
    escapeJson(index, ctx);

    char today[16] = "";
    char nowIso[24] = "";
    clockDateIso(today, sizeof(today));
    bool haveNow = clockNowIso(nowIso, sizeof(nowIso));

    String body;
    body.reserve(ctx.length() + q.length() + 1400);
    body += "{\"model\":\"";
    body += kLlmModel;
    body += "\",\"messages\":[{\"role\":\"system\",\"content\":\"";
    if (today[0]) {
        body += "Today is ";
        body += today;
        body += " (";
        body += clockWeekday();
        body += "). Resolve relative dates against today.\\n";
    }
    if (haveNow) {
        body += "The current local time is ";
        body += nowIso;
        body += ".\\n";
    }
    // The three rules that keep this from becoming a generic chatbot. Stated
    // plainly and in order, because a vague instruction here is what produces
    // invented commitments in the answer.
    body += "Answer the user's question using ONLY the notes listed below. These are "
            "recordings the user made on this device.\\n";
    body += "Rules:\\n";
    body += "1. Only state a commitment if it appears in the notes. Never invent one.\\n";
    body += "2. If the notes do not contain the answer, say so briefly instead of "
            "guessing.\\n";
    // Language is pinned rather than "match the question".
    //
    // The notes are Chinese; "answer in the question's language" still produced
    // English answers whenever the question happened to read as English, and the
    // result was a translation of the user's own life. Naming the language removes
    // the guess.
    body += "3. Always answer in Simplified Chinese (\\u7b80\\u4f53\\u4e2d\\u6587).\\n";
    // Length and character-set limits are about the panel, not style. The font is
    // GB2312 level-1 only (3755 hanzi), and a rare character outside it renders as
    // a blank cell -- so the model is asked to stay in everyday vocabulary.
    body += "4. Be brief: at most four short sentences, under 160 Chinese "
            "characters in total. Keep every clock time and every part of day "
            "(\\u4e0a\\u5348/\\u4e0b\\u5348/\\u665a\\u4e0a and the like); shorten "
            "other wording instead of dropping a time. The reply is shown on a "
            "200x200 e-paper screen, which fits about 40 characters per page. "
            "No markdown, no lists, no headings.\\n";
    body += "5. Use only common everyday characters. Do not use rare or archaic "
            "characters, which cannot be displayed.\\n";
    // Dates need an explicit comparison rule.
    //
    // The question may ask about a range ("after today", "this week"), and the notes
    // carry due dates as ISO strings in the same format as the date above. Without
    // saying so, the model treated "after today" as "everything on the card" and
    // answered with today's items -- which made the two ask gestures look identical.
    if (today[0]) {
        body += "6. Each calendar note may carry a due date. Compare against today (";
        body += today;
        body += "). If the question is about today / \\u4eca\\u5929 / \\u4eca\\u65e5, "
                "ONLY mention notes whose due date is today -- never a future due "
                "(e.g. next Monday's punch-in). A note due today whose clock time is "
                "already earlier than now is still part of today. Split the answer into "
                "two parts and do not merge them: first every item tagged [passed], "
                "introduced as \\u5df2\\u7ecf\\u8fc7\\u53bb; then every item tagged "
                "[still ahead], introduced as \\u8fd8\\u6ca1\\u5230\\u65f6\\u95f4. "
                "A [passed] item is one whose clock or part of day is already over. "
                "A [still ahead] item has not reached its time, or has no clock. "
                "Say the time whenever the note has one: a [time HH:MM] tag, or a "
                "clock in the due field, must be spoken (15:30, 17:40, 3\\u70b9\\u534a). "
                "A [when] tag or the words \\u51cc\\u6668/\\u65e9\\u4e0a/\\u4e0a\\u5348/"
                "\\u4e2d\\u5348/\\u4e0b\\u5348/\\u508d\\u665a/\\u665a\\u4e0a/\\u4eca\\u665a "
                "must be spoken too. Do not invent a time that is not in the note. "
                "Omit every undated todo, including open ones like \\u4e70\\u725b\\u5976; "
                "having no date does not make it due today. If nothing is due today, "
                "say so. If the question asks what comes after today, omit anything "
                "due today.\\n";
    }
    body += "Notes, newest first:\\n";
    body += ctx;
    body += "\"},";
    body += "{\"role\":\"user\",\"content\":\"";
    body += q;
    body += "\"}],";
    // Thinking off for the same reason as the filing call: it triples the time to
    // first token and the answer here is a summary of facts already in the prompt.
    body += "\"enable_thinking\":false,\"temperature\":0.3,\"stream\":false}";

    if (stage) stage("THINKING", 2);

    // Dump the body on the way out so a 400 can be diagnosed from the log.
    //
    // "Required body invalid" says nothing about which field is wrong, and the body
    // is assembled by string concatenation, so a malformed quote anywhere shows up
    // only here. Written to the card as well as the log: at ~4 KB it is too long to
    // read comfortably over serial, but it is exactly what needs comparing against
    // the schema.
    Serial.printf("[ask] body %u bytes -> /fieldnote/ask.req.json\n",
                  (unsigned)body.length());
    {
        File dump = SD_MMC.open("/fieldnote/ask.req.json", FILE_WRITE);
        if (dump) {
            dump.print(body);
            dump.close();
        }
    }

    int code = http.POST((uint8_t *)body.c_str(), body.length());
    if (code <= 0) {
        setErr("ask net %d", code);
        http.end();
        return code < 0 ? code : -1;
    }
    if (code != 200) {
        String detail = http.getString();
        Serial.printf("[ask] %d %s\n", code, detail.c_str());
        setErr("ask http %d", code);
        http.end();
        return code;
    }

    String payload = http.getString();
    http.end();

    String answer;
    if (!extractContent(payload, answer)) {
        Serial.printf("[ask] unparsable %s\n", payload.c_str());
        setErr("ask reply?");
        return -1;
    }
    answer.trim();
    if (!answer.length()) {
        setErr("empty answer");
        return -1;
    }

    // Plain text on the card, not JSON. The reply is prose to be paged, and
    // keeping it readable also makes it inspectable from the serial console.
    File out = SD_MMC.open(outPath, FILE_WRITE);
    if (!out) {
        setErr("card write");
        return -1;
    }
    out.print(answer);
    out.close();

    Serial.printf("[ask] %u chars answered\n", (unsigned)answer.length());
    return 0;
}

struct AskJob {
    const char *question;
    const char *outPath;
    CloudStageFn stage;
    int rc;
};

static void askTask(void *arg) {
    AskJob *job = (AskJob *)arg;
    job->rc = cloudAskMemory(job->question, job->outPath, job->stage);
    vTaskDelete(nullptr);
}

int cloudAskMemoryOnTask(const char *question, const char *outPath, CloudStageFn stage) {
    // static, like the pipeline job: only one ask runs at a time, and the ask is
    // driven from the key handler so a second one cannot start until this returns.
    static AskJob job;
    job.question = question;
    job.outPath = outPath;
    job.stage = stage;
    job.rc = -1;
    BaseType_t ok = xTaskCreate(askTask, "ask", 24 * 1024, &job, 5, nullptr);
    if (ok != pdPASS) return -1;
    // Same wait loop as the note pipeline: the browser must keep answering and
    // the caller repaints progress, otherwise a 10 s model call looks like a hang.
    while (job.rc == -1) {
        netServePending();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return job.rc;
}

// ---------------------------------------------------------------- speech
//
// Speech synthesis for an answer.
//
// The reply to a synthesis request carries a URL, not audio, so this is two calls.
// The second one goes to OSS rather than to DashScope, which matters for TLS: the
// device trusts the built-in CA bundle, and that covers the OSS hostnames, but the
// URL must not be sent with the DashScope Authorization header -- OSS treats a
// signed request differently from a plain GET, and a stray bearer token makes some
// buckets reject the download.

// Pulls output.audio.url out of the synthesis reply.
static bool extractAudioUrl(const String &body, String &out) {
    int at = body.indexOf("\"audio\"");
    if (at < 0) return false;
    at = body.indexOf("\"url\"", at);
    if (at < 0) return false;
    at = body.indexOf(':', at);
    if (at < 0) return false;
    at++;
    while (at < (int)body.length() && body[at] == ' ') at++;
    if (at >= (int)body.length() || body[at] != '"') return false;
    return unescapeAt(body, at + 1, out);
}

// Requests synthesis and returns the OSS URL for the audio.
//
// Split out so the streaming path can reuse it: both paths need the same request,
// and only differ in what they do with the resulting URL.
static int ttsRequestUrl(const char *text, String &url, CloudStageFn stage) {
    // The synthesis endpoint caps input at 600 characters. An answer is asked to
    // stay under 100, so this only guards against a runaway reply.
    //
    // Cut on a character boundary: the answer is Chinese, so 590 bytes lands inside
    // a glyph two times in three, and an invalid sequence makes the whole request
    // fail with a message that says nothing about which field broke.
    size_t textLen = strlen(text);
    if (textLen > 590) {
        textLen = 590;
        while (textLen > 0 && ((uint8_t)text[textLen] & 0xC0) == 0x80) textLen--;
        Serial.printf("[tts] text truncated to %u bytes at a character boundary\n",
                      (unsigned)textLen);
    }

    String spoken(text, textLen);
    String esc;
    escapeJson(spoken, esc);

    String body;
    body.reserve(esc.length() + 300);
    body += "{\"model\":\"";
    body += kTtsModel;
    body += "\",\"input\":{\"text\":\"";
    body += esc;
    body += "\",\"voice\":\"";
    body += kTtsVoice;
    // Naming the language measurably improves quality over Auto, and the answer is
    // always Chinese by construction.
    body += "\",\"language_type\":\"Chinese\"}}";

    NetworkClientSecure client;
    HTTPClient http;
    if (!httpStart(http, client, String(kAsrUrl))) return -1;
    if (stage) stage("SPEAKING", 2);
    int code = http.POST((uint8_t *)body.c_str(), body.length());
    if (code <= 0) {
        setErr("tts net %d", code);
        http.end();
        return code < 0 ? code : -1;
    }
    String payload = http.getString();
    http.end();
    if (code != 200) {
        Serial.printf("[tts] %d %s\n", code, payload.c_str());
        setErr("tts http %d", code);
        return code;
    }
    if (!extractAudioUrl(payload, url) || !url.length()) {
        Serial.printf("[tts] no url in %s\n", payload.c_str());
        setErr("tts reply?");
        return -1;
    }
    Serial.printf("[tts] url %.60s...\n", url.c_str());
    return 0;
}

int cloudSpeakText(const char *text, const char *outPath, CloudStageFn stage) {
    errBuf[0] = 0;
    if (!text || !text[0] || !outPath) return -1;
    if (!keyConfigured()) {
        setErr("no api key");
        return -1;
    }

    String url;
    int rc = ttsRequestUrl(text, url, stage);
    if (rc != 0) return rc;

    // ---- fetch the audio ----
    {
        // The URL may be plain http or https. OSS hands back http for the Beijing
        // result bucket, and NetworkClientSecure cannot speak plain HTTP -- it tries
        // a TLS handshake against port 80 and the connection fails with -1, which is
        // what made the first attempt look like a network error rather than a
        // protocol mismatch. So the client is chosen from the URL scheme.
        bool tls = url.startsWith("https://");
        NetworkClientSecure secureClient;
        NetworkClient plainClient;
        HTTPClient http;
        if (tls) {
            secureClient.useBuiltinCACertBundle();
            secureClient.setHandshakeTimeout(20);
            if (!http.begin(secureClient, url)) {
                setErr("tts bad url");
                return -1;
            }
        } else {
            if (!http.begin(plainClient, url)) {
                setErr("tts bad url");
                return -1;
            }
        }
        Serial.printf("[tts] fetching over %s\n", tls ? "https" : "http");
        http.setConnectTimeout(15000);
        http.setTimeout(30000);
        int code = http.GET();
        if (code != 200) {
            Serial.printf("[tts] download %d (%s)\n", code,
                          http.errorToString(code).c_str());
            setErr("tts get %d", code);
            http.end();
            return code <= 0 ? -1 : code;
        }
        // Streamed straight to the card: a 40-second WAV is about 2 MB, well past
        // what the loop task's stack can hold as a String.
        File out = SD_MMC.open(outPath, FILE_WRITE);
        if (!out) {
            setErr("card write");
            http.end();
            return -1;
        }
        int written = http.writeToStream(&out);
        out.close();
        http.end();
        if (written <= 0) {
            setErr("tts save");
            return -1;
        }
        Serial.printf("[tts] saved %d bytes to %s\n", written, outPath);
    }
    return 0;
}

int cloudSpeakTextStreaming(const char *text) {
    errBuf[0] = 0;
    if (!text || !text[0]) return -1;
    if (!keyConfigured()) {
        setErr("no api key");
        return -1;
    }

    String url;
    int rc = ttsRequestUrl(text, url, nullptr);
    if (rc != 0) return rc;

    // The pull callback reads straight from the HTTP response as the player asks for
    // bytes. That coupling is the whole point: the first block is played as soon as
    // it arrives, so start-up waits for a few kilobytes instead of the whole file.
    struct StreamCtx {
        HTTPClient *http;
    };
    bool tls = url.startsWith("https://");
    NetworkClientSecure secureClient;
    NetworkClient plainClient;
    HTTPClient http;
    if (tls) {
        secureClient.useBuiltinCACertBundle();
        secureClient.setHandshakeTimeout(20);
        if (!http.begin(secureClient, url)) {
            setErr("tts bad url");
            return -1;
        }
    } else {
        if (!http.begin(plainClient, url)) {
            setErr("tts bad url");
            return -1;
        }
    }
    http.setConnectTimeout(15000);
    // Long: the connection stays open for the whole of playback, which for a long
    // answer is well past any per-request timeout used elsewhere.
    http.setTimeout(60000);
    int code = http.GET();
    if (code != 200) {
        Serial.printf("[tts] stream get %d (%s)\n", code,
                      http.errorToString(code).c_str());
        setErr("tts get %d", code);
        http.end();
        return code <= 0 ? -1 : code;
    }

    StreamCtx ctx{&http};
    auto pull = [](uint8_t *out, size_t max, void *c) -> size_t {
        HTTPClient *h = ((StreamCtx *)c)->http;
        auto *s = h->getStreamPtr();
        if (!s) return 0;
        // readBytes would block until `max` bytes or the timeout, adding latency at
        // the end of the stream when fewer bytes remain. Reading what is already
        // available keeps the player fed as soon as data shows up.
        int avail = s->available();
        if (avail <= 0) {
            uint32_t t0 = millis();
            while (s->available() <= 0 && millis() - t0 < 2000) {
                delay(5);
            }
            avail = s->available();
            if (avail <= 0) return 0;
        }
        size_t want = (size_t)avail < max ? (size_t)avail : max;
        int got = s->read(out, want);
        return got > 0 ? (size_t)got : 0;
    };

    int prc = audioPlayWavStream(pull, &ctx);
    http.end();
    Serial.printf("[tts] streaming playback rc=%d\n", prc);
    if (prc == 0) {
        setErr("audio format");
        return -1;
    }
    return 0;
}

struct TtsJob {
    const char *text;
    const char *outPath;
    CloudStageFn stage;
    volatile int rc;
    volatile bool running;
};

// Streaming job, separate from TtsJob: this one plays audio rather than saving it,
// and its lifetime is the whole of playback.
struct SpeakJob {
    const char *text;
    volatile int rc;
    volatile bool running;
};
static SpeakJob speakJob;

static void speakTask(void *arg) {
    SpeakJob *job = (SpeakJob *)arg;
    job->rc = cloudSpeakTextStreaming(job->text);
    job->running = false;
    vTaskDelete(nullptr);
}

int cloudSpeakTextStreamingStart(const char *text) {
    if (speakJob.running) return -2;
    speakJob.text = text;
    speakJob.rc = -1;
    speakJob.running = true;
    // 24 KB: two TLS handshakes in sequence (DashScope, then OSS), the URL, and the
    // player's fixed buffers. The audio itself streams through 4 KB, so the stack
    // does not scale with the answer.
    BaseType_t ok = xTaskCreate(speakTask, "speak", 24 * 1024, &speakJob, 5, nullptr);
    if (ok != pdPASS) {
        speakJob.running = false;
        return -1;
    }
    return 0;
}

int cloudSpeakTextStreamingWait() {
    if (!speakJob.running && speakJob.rc == -1) return -1;
    while (speakJob.running) {
        netServePending();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return speakJob.rc;
}

static TtsJob ttsJob;

static void ttsTask(void *arg) {
    TtsJob *job = (TtsJob *)arg;
    job->rc = cloudSpeakText(job->text, job->outPath, job->stage);
    job->running = false;
    vTaskDelete(nullptr);
}

// Shared launcher. `running` is set before the task exists so a caller that starts
// and then immediately waits cannot observe "not running" and give up.
static int ttsStart(const char *text, const char *outPath, CloudStageFn stage) {
    if (ttsJob.running) {
        // One synthesis at a time: the caller is expected to wait, and two tasks
        // writing the same file would interleave into a corrupt WAV.
        return -2;
    }
    ttsJob.text = text;
    ttsJob.outPath = outPath;
    ttsJob.stage = stage;
    ttsJob.rc = -1;
    ttsJob.running = true;
    // 20 KB: two TLS sessions in sequence plus the two URLs, but never the audio,
    // which is streamed to the card.
    BaseType_t ok = xTaskCreate(ttsTask, "tts", 20 * 1024, &ttsJob, 5, nullptr);
    if (ok != pdPASS) {
        ttsJob.running = false;
        return -1;
    }
    return 0;
}

int cloudSpeakTextStart(const char *text, const char *outPath) {
    return ttsStart(text, outPath, nullptr);
}

int cloudSpeakTextWait() {
    if (!ttsJob.running && ttsJob.rc == -1) return -1;
    while (ttsJob.running) {
        netServePending();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return ttsJob.rc;
}

int cloudSpeakTextOnTask(const char *text, const char *outPath, CloudStageFn stage) {
    int rc = ttsStart(text, outPath, stage);
    if (rc != 0) return rc;
    while (ttsJob.running) {
        netServePending();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return ttsJob.rc;
}
