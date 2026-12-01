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
#include <WiFi.h>
#include <cstring>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/platform.h>

// The prebuilt mbedTLS uses 16 KB in/out buffers and allocates them from
// internal RAM. After the note index is up, the largest internal block is
// ~31 KB, so the second buffer fails with "SSL - Memory allocation failed".
// Large blocks go to PSRAM; small ones stay internal for the AES hardware.
extern "C" void *skyTlsCalloc(size_t n, size_t size) {
    size_t bytes = n * size;
    if (bytes >= 4096)
        return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p;
}
extern "C" void skyTlsFree(void *p) { heap_caps_free(p); }

static char errBuf[64] = "";
static char transcriptBuf[128] = "";
static int lastSeconds = 0;
// 1-based index of the chunk in flight and total slices for a long note.
// Read by the UI on the other task; cleared when ASR finishes or is idle.
static volatile int gAsrChunk = 0;
static volatile int gAsrChunks = 0;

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
// Optional recurrence written into meta.repeat (expanded on read).
static String lastRepeatFreq;
static String lastRepeatFrom;
static String lastRepeatUntil;
static String lastRepeatTimes;      // newline-joined HH:MM
static String lastRepeatByDay;      // comma-joined MO..SU
static String lastRepeatMonthdays;  // comma-joined 1..31
static String lastRepeatDates;      // comma-joined MM-DD
static String lastRepeatAction;
static int lastRepeatMonthday = 0;
static int lastRepeatMonth = 0;
// Raw tasks array from the filing JSON, including the surrounding brackets.
static String lastTasks;

const char *cloudError() { return errBuf; }
int cloudLastAudioSeconds() { return lastSeconds; }
int cloudAsrChunk() { return gAsrChunk; }
int cloudAsrChunks() { return gAsrChunks; }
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
    static bool tlsHooked = false;
    if (!tlsHooked && mbedtls_platform_set_calloc_free(skyTlsCalloc, skyTlsFree) == 0)
        tlsHooked = true;
    // Full CA bundle + mbedTLS handshake needs a large *contiguous* internal
    // SRAM block. With 48 MemoItems resident, free heap often sits ~55 KB but
    // fragmented — connect then fails as HTTPC_ERROR_CONNECTION_REFUSED while
    // lastError says "SSL - Memory allocation failed". Skip verify when the
    // largest internal block cannot hold a normal handshake; PSRAM is plentiful
    // but mbedTLS still allocates SSL state from internal RAM.
    const size_t largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t freeHeap = ESP.getFreeHeap();
    if (largest < 40 * 1024) {
        Serial.printf("[cloud] TLS setInsecure (largest internal block %u, heap %u)\n",
                      (unsigned)largest, (unsigned)freeHeap);
        client.setInsecure();
    } else {
        client.useBuiltinCACertBundle();
    }
    client.setHandshakeTimeout(20);
    if (!http.begin(client, url)) {
        setErr("bad url");
        return false;
    }
    http.setConnectTimeout(15000);
    // Measured: ASR round trip tracks audio length about 1:1. Each call covers
    // at most one kAsrChunkSeconds slice plus upload/TLS (see runAsr).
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

// Device WAVs are always 16 kHz mono 16-bit PCM with a fixed 44-byte header
// (see audioRecordWhile). Chunking relies on that layout.
static const size_t kWavHdrBytes = 44;
static const size_t kPcmBytesPerSec = 16000 * 2;

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static size_t wavPcmBytes(const String &wavPath) {
    File f = SD_MMC.open(wavPath.c_str(), FILE_READ);
    if (!f) return 0;
    size_t n = f.size();
    f.close();
    return n > kWavHdrBytes ? n - kWavHdrBytes : 0;
}

// Copies [pcmOff, pcmOff+pcmLen) from src into a standalone WAV at dstPath.
static bool writeWavSlice(const String &srcPath, const char *dstPath, size_t pcmOff,
                          size_t pcmLen) {
    pcmLen &= ~1u;  // 16-bit samples
    if (!pcmLen) return false;
    File in = SD_MMC.open(srcPath.c_str(), FILE_READ);
    if (!in || in.size() < kWavHdrBytes + pcmOff + pcmLen) {
        if (in) in.close();
        return false;
    }
    if (!in.seek(kWavHdrBytes + pcmOff)) {
        in.close();
        return false;
    }
    SD_MMC.remove(dstPath);
    File out = SD_MMC.open(dstPath, FILE_WRITE);
    if (!out) {
        in.close();
        return false;
    }
    uint8_t hdr[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
        16,0,0,0, 1,0, 1,0, 0x80,0x3E,0,0, 0x00,0x7D,0,0, 2,0, 16,0,
        'd','a','t','a', 0,0,0,0
    };
    put32le(hdr + 4, 36 + (uint32_t)pcmLen);
    put32le(hdr + 40, (uint32_t)pcmLen);
    if (out.write(hdr, 44) != 44) {
        out.close();
        in.close();
        SD_MMC.remove(dstPath);
        return false;
    }
    uint8_t buf[1024];
    size_t left = pcmLen;
    while (left) {
        size_t n = left > sizeof(buf) ? sizeof(buf) : left;
        size_t got = in.read(buf, n);
        if (!got || out.write(buf, got) != got) {
            out.close();
            in.close();
            SD_MMC.remove(dstPath);
            return false;
        }
        left -= got;
    }
    out.close();
    in.close();
    return true;
}

static void appendTranscriptPart(String &all, const String &part) {
    String t = part;
    t.trim();
    if (!t.length()) return;
    if (!all.length()) {
        all = t;
        return;
    }
    // Latin words need a space at the join; CJK runs concatenate directly.
    char a = all[all.length() - 1];
    char b = t[0];
    auto latin = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (latin(a) && latin(b)) all += ' ';
    all += t;
}

static void rememberTranscript(const String &transcript) {
    strncpy(transcriptBuf, transcript.c_str(), sizeof(transcriptBuf) - 1);
    transcriptBuf[sizeof(transcriptBuf) - 1] = 0;
}

// Checkpoint beside the note: <base>.asr.parts. Survives a mid-note failure so
// the next retry only re-runs unfinished slices instead of re-paying for every
// chunk. Format is line-oriented with length-prefixed UTF-8 payloads:
//   SKY1
//   <chunks>
//   <done>
//   <billedSeconds>
//   then for each completed part: <byteLen>\n<bytes>
static String asrPartsPath(const String &asrJsonPath) {
    if (asrJsonPath.endsWith(".asr.json")) {
        return asrJsonPath.substring(0, asrJsonPath.length() - 9) + ".asr.parts";
    }
    return asrJsonPath + ".asr.parts";
}

static bool loadAsrParts(const String &path, int expectChunks, String *parts, int &done,
                         int &billed) {
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f) return false;
    String magic = f.readStringUntil('\n');
    magic.trim();
    if (magic != "SKY1") {
        f.close();
        return false;
    }
    int chunks = f.readStringUntil('\n').toInt();
    done = f.readStringUntil('\n').toInt();
    billed = f.readStringUntil('\n').toInt();
    if (chunks != expectChunks || done < 0 || done > chunks || billed < 0) {
        f.close();
        return false;
    }
    for (int i = 0; i < done; i++) {
        int len = f.readStringUntil('\n').toInt();
        if (len < 0 || len > 16000) {
            f.close();
            return false;
        }
        parts[i] = "";
        if (len > 0) parts[i].reserve((size_t)len);
        for (int j = 0; j < len; j++) {
            int c = f.read();
            if (c < 0) {
                f.close();
                return false;
            }
            parts[i] += (char)c;
        }
    }
    f.close();
    return true;
}

static bool saveAsrParts(const String &path, int chunks, int done, int billed,
                         const String *parts) {
    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) return false;
    f.printf("SKY1\n%d\n%d\n%d\n", chunks, done, billed);
    for (int i = 0; i < done; i++) {
        f.printf("%u\n", (unsigned)parts[i].length());
        f.print(parts[i]);
    }
    f.close();
    return true;
}

static bool waitForWifi(uint32_t ms) {
    const uint32_t t0 = millis();
    while ((uint32_t)(millis() - t0) < ms) {
        if (netOnline()) return true;
        delay(50);
    }
    return netOnline();
}

// One synchronous ASR POST for a single WAV that already fits the timeout
// budget. Notes longer than kAsrChunkSeconds go through runAsr() instead.
static int runAsrOnce(const String &wavPath, String &payloadOut, String &transcript,
                      CloudStageFn stage) {
    // Paint TRANSCRIBING before opening TLS. stageCb refreshes the e-paper for
    // ~1 s; doing that after http.begin() left the socket idle and produced
    // spurious connection failures. After the refresh, wait for Wi-Fi again:
    // the long SPI bit-bang can drop the association briefly (reason 8), and a
    // connect that starts too soon returns HTTPC_ERROR_CONNECTION_REFUSED.
    if (stage) stage("TRANSCRIBING", 2);
    if (!waitForWifi(8000)) {
        setErr("wifi down");
        return -2;
    }
    delay(200);
    // mbedtls + the CA bundle need tens of KB. Below this, connect() fails
    // immediately as HTTPC_ERROR_CONNECTION_REFUSED and looks like a network bug.
    if (ESP.getFreeHeap() < 36000) {
        Serial.printf("[asr] low heap %u before TLS\n", (unsigned)ESP.getFreeHeap());
        setErr("low ram %u", (unsigned)ESP.getFreeHeap());
        return -2;
    }

    // OpenAI-compatible envelope on the same base URL as Ask/LLM (proven up).
    // Native multimodal-generation was connection-refused on this device.
    String prefix = "{\"model\":\"";
    prefix += kAsrModel;
    prefix += "\",\"messages\":[{\"role\":\"user\",\"content\":["
              "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"data:audio/wav;base64,";

    String suffix = "\"}}]}]";
    if (kNoteLang[0]) {
        suffix += ",\"asr_options\":{\"language\":\"";
        suffix += kNoteLang;
        suffix += "\"}";
    }
    suffix += "}";

    int lastCode = -2;
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (!waitForWifi(5000)) {
            setErr("wifi down");
            return -2;
        }
        IPAddress ip;
        if (WiFi.hostByName("dashscope.aliyuncs.com", ip)) {
            Serial.printf("[asr] dns %s (try %d, heap %u)\n", ip.toString().c_str(), attempt,
                          (unsigned)ESP.getFreeHeap());
        } else {
            Serial.printf("[asr] dns fail (try %d, heap %u)\n", attempt,
                          (unsigned)ESP.getFreeHeap());
        }

        // client MUST outlive http. HTTPClient's destructor calls _client->stop()
        // on the pointer it borrowed, and C++ destroys in reverse declaration
        // order: declaring http first meant client died first, so ~HTTPClient hit
        // a destroyed vtable and jumped to 0x00000000 (Guru Meditation,
        // InstrFetchProhibited). Declaring the client first fixes the order.
        // Build the JSON+base64 body in PSRAM first, then POST a contiguous
        // buffer — same pattern as Ask/LLM. Stream upload via sendRequest was
        // failing TLS connect with HTTPC_ERROR_CONNECTION_REFUSED even though
        // the identical compatible-mode host accepted small buffered POSTs.
        Base64WavBody body;
        if (!body.begin(wavPath, prefix, suffix)) {
            setErr("cannot read wav");
            return -2;
        }
        const size_t bodyLen = body.length();
        uint8_t *buf =
            (uint8_t *)heap_caps_malloc(bodyLen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) {
            body.close();
            setErr("asr oom %u", (unsigned)bodyLen);
            return -2;
        }
        size_t got = body.readBytes((char *)buf, bodyLen);
        body.close();
        if (got != bodyLen) {
            heap_caps_free(buf);
            setErr("asr read %u/%u", (unsigned)got, (unsigned)bodyLen);
            return -2;
        }
        Serial.printf("[asr] body %u bytes (compat, psram) heap=%u psram_free=%u\n",
                      (unsigned)bodyLen, (unsigned)ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

        NetworkClientSecure client;
        HTTPClient http;
        if (!httpStart(http, client, String(kApiBase) + "/chat/completions")) {
            heap_caps_free(buf);
            return -2;
        }

        Serial.printf("[asr] POST begin heap %u\n", (unsigned)ESP.getFreeHeap());
        int code = http.POST(buf, bodyLen);
        heap_caps_free(buf);
        if (code <= 0) {
            lastCode = (code == 0) ? -2 : code;
            Serial.printf("[asr] send failed %d (%s) try %d heap=%u\n", code,
                          HTTPClient::errorToString(code).c_str(), attempt,
                          (unsigned)ESP.getFreeHeap());
            http.end();
            // Immediate refuse is usually a radio blip; wait and retry. Other
            // transport errors still get one or two more chances.
            if (attempt < 3) {
                delay(500 * attempt);
                continue;
            }
            setErr("asr net %d", lastCode);
            return -2;
        }

        if (code != 200) {
            String detail = http.getString();
            Serial.printf("[asr] %d %s\n", code, detail.c_str());
            setErr("asr http %d", code);
            http.end();
            return code;
        }

        payloadOut = http.getString();
        http.end();

        // Compatible-mode returns choices[].message.content like the LLM.
        if (!extractContent(payloadOut, transcript) &&
            !extractNativeText(payloadOut, transcript)) {
            Serial.printf("[asr] unparsable %s\n", payloadOut.c_str());
            setErr("asr reply?");
            return -2;
        }
        transcript.trim();
        return 200;
    }
    setErr("asr net %d", lastCode);
    return -2;
}

static int parseAsrDuration(const String &payload) {
    // Native replies report billed length as usage.duration, in seconds.
    int durAt = payload.lastIndexOf("\"duration\"");
    if (durAt < 0) return 0;
    durAt = payload.indexOf(':', durAt);
    if (durAt < 0) return 0;
    return payload.substring(durAt + 1, durAt + 10).toInt();
}

static int runAsr(const String &wavPath, const String &asrJsonPath, String &transcript,
                  CloudStageFn stage) {
    const size_t pcmTotal = wavPcmBytes(wavPath);
    if (!pcmTotal) {
        setErr("cannot read wav");
        return -2;
    }
    const size_t chunkBytes = (size_t)kAsrChunkSeconds * kPcmBytesPerSec;
    gAsrChunk = 0;
    gAsrChunks = 0;

    // Short notes: identical to the pre-chunking path — one POST, raw reply
    // saved as .asr.json, billed duration taken from that reply.
    if (pcmTotal <= chunkBytes) {
        String payload;
        int code = runAsrOnce(wavPath, payload, transcript, stage);
        if (code != 200) return code;
        File raw = SD_MMC.open(asrJsonPath.c_str(), FILE_WRITE);
        if (raw) {
            raw.print(payload);
            raw.close();
        }
        // Stale checkpoint from a previous longer attempt of the same stem.
        SD_MMC.remove(asrPartsPath(asrJsonPath).c_str());
        lastSeconds = parseAsrDuration(payload);
        rememberTranscript(transcript);
        Serial.printf("[asr] %u chars, %d s\n", (unsigned)transcript.length(), lastSeconds);
        return 200;
    }

    // Long notes: slice on the card and call the same sync endpoint per chunk.
    // Completed slices land in .asr.parts so a later retry skips them.
    const int chunks = (int)((pcmTotal + chunkBytes - 1) / chunkBytes);
    Serial.printf("[asr] %u pcm bytes -> %d chunk(s) of <=%d s\n", (unsigned)pcmTotal, chunks,
                  kAsrChunkSeconds);
    static const char *kChunkPath = "/fieldnote/.asr_chunk.wav";
    // Cap matches kMaxNoteSeconds / kAsrChunkSeconds (120 / 30); keep a little
    // headroom if the constants ever drift.
    static const int kMaxParts = 8;
    if (chunks > kMaxParts) {
        setErr("too many chunks");
        return -2;
    }
    String parts[kMaxParts];
    String partsPath = asrPartsPath(asrJsonPath);
    transcript = "";
    lastSeconds = 0;
    int billed = 0;
    int done = 0;
    gAsrChunks = chunks;

    if (loadAsrParts(partsPath, chunks, parts, done, billed)) {
        Serial.printf("[asr] resume %d/%d from %s\n", done, chunks, partsPath.c_str());
        for (int i = 0; i < done; i++) appendTranscriptPart(transcript, parts[i]);
    } else {
        done = 0;
        billed = 0;
        transcript = "";
    }

    for (int i = done; i < chunks; i++) {
        gAsrChunk = i + 1;
        size_t off = (size_t)i * chunkBytes;
        size_t len = pcmTotal - off;
        if (len > chunkBytes) len = chunkBytes;
        if (!writeWavSlice(wavPath, kChunkPath, off, len)) {
            SD_MMC.remove(kChunkPath);
            gAsrChunk = 0;
            gAsrChunks = 0;
            setErr("chunk write");
            return -2;
        }
        Serial.printf("[asr] chunk %d/%d (%u bytes)\n", i + 1, chunks, (unsigned)len);
        String payload;
        String part;
        int code = runAsrOnce(String(kChunkPath), payload, part, stage);
        SD_MMC.remove(kChunkPath);
        if (code != 200) {
            gAsrChunk = 0;
            gAsrChunks = 0;
            return code;
        }
        parts[i] = part;
        appendTranscriptPart(transcript, part);
        int d = parseAsrDuration(payload);
        billed += d > 0 ? d : (int)((len + kPcmBytesPerSec - 1) / kPcmBytesPerSec);
        done = i + 1;
        if (!saveAsrParts(partsPath, chunks, done, billed, parts)) {
            Serial.printf("[asr] parts checkpoint write failed at %d/%d\n", done, chunks);
        }
    }

    gAsrChunk = 0;
    gAsrChunks = 0;
    lastSeconds = billed;
    rememberTranscript(transcript);
    SD_MMC.remove(partsPath.c_str());

    // Keep .asr.json re-parseable by cloudParseAsr / skip-ASR fallbacks: one
    // synthetic native envelope holding the joined text.
    File raw = SD_MMC.open(asrJsonPath.c_str(), FILE_WRITE);
    if (raw) {
        raw.print("{\"output\":{\"text\":\"");
        for (size_t i = 0; i < transcript.length(); i++) {
            char c = transcript[i];
            if (c == '\\' || c == '"') raw.print('\\');
            if (c == '\n') {
                raw.print("\\n");
                continue;
            }
            if (c == '\r') continue;
            raw.print(c);
        }
        raw.printf("\"},\"sky_chunks\":%d}", chunks);
        raw.close();
    }
    Serial.printf("[asr] joined %u chars from %d chunk(s), %d s\n",
                  (unsigned)transcript.length(), chunks, lastSeconds);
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

static void clearLastRepeat() {
    lastRepeatFreq = "";
    lastRepeatFrom = "";
    lastRepeatUntil = "";
    lastRepeatTimes = "";
    lastRepeatByDay = "";
    lastRepeatMonthdays = "";
    lastRepeatDates = "";
    lastRepeatAction = "";
    lastRepeatMonthday = 0;
    lastRepeatMonth = 0;
}

// Parse "monthdays": [1, 15] (whitespace-tolerant) → "1,15"
static bool jsonIntArrayJoined(const String &obj, const char *key, String &out) {
    out = "";
    String needle = "\"";
    needle += key;
    needle += "\"";
    int at = obj.indexOf(needle);
    if (at < 0) return false;
    at = obj.indexOf('[', at);
    if (at < 0) return false;
    at++;
    bool any = false;
    while (at < (int)obj.length()) {
        char c = obj[at];
        if (c == ']') break;
        if (c >= '0' && c <= '9') {
            int v = atoi(obj.c_str() + at);
            if (v >= 1 && v <= 31) {
                if (any) out += ",";
                out += String(v);
                any = true;
            }
            while (at < (int)obj.length() && obj[at] >= '0' && obj[at] <= '9') at++;
            continue;
        }
        at++;
    }
    return any;
}

static bool repeatByDayHasCodes(const String &codes) {
    auto has = [&](const char *code) -> bool {
        int at = 0;
        while (at < (int)codes.length()) {
            while (at < (int)codes.length() &&
                   (codes[at] == ',' || codes[at] == ' ' || codes[at] == '\n'))
                at++;
            if (at + 1 >= (int)codes.length()) break;
            if (codes[at] == code[0] && codes[at + 1] == code[1]) return true;
            while (at < (int)codes.length() && codes[at] != ',' && codes[at] != ' ' &&
                   codes[at] != '\n')
                at++;
        }
        return false;
    };
    return has("MO") || has("TU") || has("WE") || has("TH") || has("FR") || has("SA") ||
           has("SU");
}

// Optional "repeat":{freq,times,from,until,action[,byDay][,monthday][,month]}.
static void parseRepeatObject(const String &contentJson) {
    clearLastRepeat();
    int at = contentJson.indexOf("\"repeat\"");
    if (at < 0) return;
    at = contentJson.indexOf('{', at);
    if (at < 0) return;
    int depth = 0, end = -1;
    for (int i = at; i < (int)contentJson.length(); i++) {
        if (contentJson[i] == '{') depth++;
        else if (contentJson[i] == '}') {
            depth--;
            if (depth == 0) {
                end = i;
                break;
            }
        }
    }
    if (end < 0) return;
    String obj = contentJson.substring(at, end + 1);
    if (!jsonField(obj, "freq", lastRepeatFreq)) lastRepeatFreq = "";
    if (!jsonField(obj, "from", lastRepeatFrom)) lastRepeatFrom = "";
    if (!jsonField(obj, "until", lastRepeatUntil)) lastRepeatUntil = "";
    if (!jsonField(obj, "action", lastRepeatAction)) lastRepeatAction = "";
    if (!jsonArrayJoined(obj, "times", lastRepeatTimes, "\n")) lastRepeatTimes = "";
    if (!jsonArrayJoined(obj, "byDay", lastRepeatByDay, ",")) lastRepeatByDay = "";
    if (!jsonIntArrayJoined(obj, "monthdays", lastRepeatMonthdays)) lastRepeatMonthdays = "";
    if (!jsonArrayJoined(obj, "dates", lastRepeatDates, ",")) lastRepeatDates = "";
    lastRepeatMonthday = 0;
    lastRepeatMonth = 0;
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
    lastRepeatMonthday = parseIntField("monthday", 1, 31);
    lastRepeatMonth = parseIntField("month", 1, 12);
    // Legacy single → seed multi fields.
    if (!lastRepeatMonthdays.length() && lastRepeatMonthday >= 1)
        lastRepeatMonthdays = String(lastRepeatMonthday);
    if (!lastRepeatDates.length() && lastRepeatMonth >= 1 && lastRepeatMonthday >= 1) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%02d-%02d", lastRepeatMonth, lastRepeatMonthday);
        lastRepeatDates = buf;
    }
    // Prefer first monthdays entry as legacy monthday for due anchor.
    if (lastRepeatMonthdays.length() && lastRepeatMonthday < 1) {
        lastRepeatMonthday = lastRepeatMonthdays.toInt();
        if (lastRepeatMonthday < 1 || lastRepeatMonthday > 31) lastRepeatMonthday = 0;
    }
    // Prefer first dates entry as legacy month/monthday.
    if (lastRepeatDates.length() >= 5 &&
        (lastRepeatMonth < 1 || lastRepeatMonthday < 1)) {
        int mo = lastRepeatDates.substring(0, 2).toInt();
        int dy = lastRepeatDates.substring(3, 5).toInt();
        if (mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31) {
            lastRepeatMonth = mo;
            lastRepeatMonthday = dy;
        }
    }
    lastRepeatFreq.trim();
    lastRepeatFrom.trim();
    lastRepeatUntil.trim();
    lastRepeatAction.trim();
    lastRepeatTimes.trim();
    lastRepeatByDay.trim();
    lastRepeatMonthdays.trim();
    lastRepeatDates.trim();
    bool ok = lastRepeatFrom.length() && lastRepeatUntil.length();
    if (lastRepeatFreq == "daily") ok = ok && lastRepeatTimes.length();
    else if (lastRepeatFreq == "weekly")
        ok = ok && lastRepeatTimes.length() && repeatByDayHasCodes(lastRepeatByDay);
    else if (lastRepeatFreq == "monthly")
        ok = ok && lastRepeatMonthdays.length();
    else if (lastRepeatFreq == "yearly")
        ok = ok && lastRepeatDates.length() >= 5;
    else
        ok = false;
    if (!ok) clearLastRepeat();
}

// Fills the shared note record the UI reads from. Called after a successful
// LLM turn so the counters and the list have real values.
// Writes a joined list back as a JSON string array, matching the schema.
static void appendJsonStringArray(String &m, const String &joined, char sep) {
    m += "[";
    bool first = true;
    int start = 0;
    while (start <= (int)joined.length()) {
        int cut = joined.indexOf(sep, start);
        String one = cut < 0 ? joined.substring(start) : joined.substring(start, cut);
        one.trim();
        if (one.length()) {
            if (!first) m += ",";
            m += "\"";
            String esc;
            escapeJson(one, esc);
            m += esc;
            m += "\"";
            first = false;
        }
        if (cut < 0) break;
        start = cut + 1;
    }
    m += "]";
}

static void appendJsonString(String &body, const char *s) {
    if (!s) return;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '\n') body += "\\n";
        else if (*p == '\r') continue;
        else if (*p == '"') body += "\\\"";
        else if (*p == '\\') body += "\\\\";
        else body += (char)*p;
    }
}

// Copies the JSON array value of `key`, including the brackets.
static bool extractJsonArray(const String &json, const char *key, String &out) {
    String needle = "\"";
    needle += key;
    needle += "\"";
    int at = json.indexOf(needle);
    if (at < 0) return false;
    at = json.indexOf(':', at);
    if (at < 0) return false;
    at++;
    while (at < (int)json.length() &&
           (json[at] == ' ' || json[at] == '\n' || json[at] == '\r' || json[at] == '\t'))
        at++;
    if (at >= (int)json.length() || json[at] != '[') return false;
    int start = at;
    int depth = 0;
    bool inStr = false;
    for (int i = at; i < (int)json.length(); i++) {
        char c = json[i];
        if (inStr) {
            if (c == '\\' && i + 1 < (int)json.length()) {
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
        if (c == '[') depth++;
        else if (c == ']') {
            depth--;
            if (depth == 0) {
                out = json.substring(start, i + 1);
                return out.length() > 0;
            }
        }
    }
    return false;
}

static void parseFiling(const String &contentJson) {
    lastTasks = "";
    lastDue = "";
    lastDues = "";
    lastActions = "";
    clearLastRepeat();
    if (!jsonField(contentJson, "title", lastTitle)) lastTitle = "";
    if (!jsonField(contentJson, "kind", lastKind)) lastKind = "";
    if (!jsonField(contentJson, "summary", lastSummary)) lastSummary = "";
    if (!jsonArrayJoined(contentJson, "topics", lastTopics)) lastTopics = "";
    if (!jsonArrayJoined(contentJson, "facts", lastFacts, "\n")) lastFacts = "";
    String sm;
    if (jsonField(contentJson, "someday", sm)) lastSomeday = (sm == "true");
    else lastSomeday = false;
    lastTitle.trim();
    lastKind.trim();
    lastSummary.trim();
    lastTopics.trim();
    lastFacts.trim();
    // Schedule lives only on tasks[]. The strings below are the expanded
    // occurrences the screen already paints; they are not stored on the card.
    String tasksArr;
    if (extractJsonArray(contentJson, "tasks", tasksArr)) {
        lastTasks = tasksArr;
        char dueB[20];
        static char duesB[kDuesLen];
        static char actsB[kActionsLen];
        dueB[0] = 0;
        duesB[0] = 0;
        actsB[0] = 0;
        if (projectTasksBody(contentJson, dueB, sizeof(dueB), duesB, sizeof(duesB), actsB,
                             sizeof(actsB))) {
            lastDue = dueB;
            lastDues = duesB;
            lastActions = actsB;
            clearLastRepeat();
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

// "label: 周一=YYYY-MM-DD 周二=... 周日=..." for the Mon-Sun week starting at monIso.
// A weekday-to-date table spares the model from counting days, which is where
// 下周三 and 每周三 first dates went wrong by a day.
static void appendWeekTable(String &body, const char *monIso, const char *label) {
    int y = 0, mo = 0, d = 0;
    if (!monIso || sscanf(monIso, "%d-%d-%d", &y, &mo, &d) != 3) return;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    time_t t0 = mktime(&tm);
    if (t0 == (time_t)-1) return;
    static const char *names[] = {"周一", "周二", "周三", "周四", "周五", "周六", "周日"};
    body += "  ";
    body += label;
    body += ": ";
    for (int i = 0; i < 7; i++) {
        time_t t = t0 + (time_t)i * 24 * 3600;
        struct tm x = *localtime(&t);
        char buf[40];
        snprintf(buf, sizeof(buf), "%s=%04d-%02d-%02d%s", names[i], x.tm_year + 1900,
                 x.tm_mon + 1, x.tm_mday, i < 6 ? " " : "");
        body += buf;
    }
    body += "\\n";
}

// "label: 2026-11-26=周四 2026-11-27=周五 ..." for `days` days from startIso on.
// Repeat rules start at the first matching day on or after the recording day;
// listing those days removes the counting (and the picking of days already past).
static void appendForwardDays(String &body, const char *startIso, int days, const char *label) {
    int y = 0, mo = 0, d = 0;
    if (!startIso || sscanf(startIso, "%d-%d-%d", &y, &mo, &d) != 3) return;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    time_t t0 = mktime(&tm);
    if (t0 == (time_t)-1) return;
    static const char *names[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    body += "  ";
    body += label;
    body += ": ";
    for (int i = 0; i < days; i++) {
        time_t t = t0 + (time_t)i * 24 * 3600;
        struct tm x = *localtime(&t);
        char buf[40];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d=%s%s", x.tm_year + 1900, x.tm_mon + 1,
                 x.tm_mday, names[x.tm_wday % 7], i + 1 < days ? " " : "");
        body += buf;
    }
    body += "\\n";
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
    body.reserve(q.length() + 9000);
    body += "{\"model\":\"";
    body += kLlmModel;
    body += "\",\"messages\":[";
    // Prompt: calendar schedule lives on tasks[] (rrule_set + time_meta).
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
        appendWeekTable(body, weekMon, "\u672c\u5468\u5404\u5929");
        appendWeekTable(body, nextMon, "\u4e0b\u5468\u5404\u5929");
        appendForwardDays(body, anchorDay, 14, "\u4ece\u5f55\u97f3\u5f53\u5929\u8d77\u768414\u5929");
    }
    body += "Chinese weeks run Monday to Sunday (\\u5468\\u4e00\\u5230\\u5468\\u65e5). "
            "Sunday still belongs to \\u672c\\u5468 -- the week is not over until Sunday night.\\n";
    body += "  - \\u672c\\u5468 / this week = Mon-Sun containing today.\\n";
    body += "  - \\u4e0b\\u5468 / next week = the FOLLOWING Mon-Sun "
            "(the Monday after this week's Sunday).\\n";
    body += "  - On Sunday, \\u4e0b\\u5468\\u4e00 is TOMORROW (the next calendar Monday), "
            "never a week later. Use the FIXED anchors above; do not recompute the week.\\n";
    body += "  - \\u672c\\u5468\\u65e5 = Sunday of this week. \\u4e0b\\u5468\\u65e5 = Sunday of next week.\\n";
    body += "  - \\u4e0b\\u5468\\u56db = Thursday of next week (the day after \\u4e0b\\u5468\\u4e09).\\n";
    body += "  - \\u672c\\u5468\\u56db / \\u8fd9\\u5468\\u56db = Thursday of THIS Mon-Sun week, "
            "even when today is Sunday and that Thursday is already past.\\n";
    body += "  - \\u4e0b\\u5468\\u5468\\u4e00\\u5230\\u5468\\u4e94 = Mon-Fri of next week.\\n";
    appendJsonString(body, R"FILING(
把这句口语归档成一条笔记。kind 只能是 calendar、todo、note。
- 点到了日期、星期、日期范围或钟点，并且要做事或到场 -> calendar。日程只写在 tasks。
- 只要句子里出现具体日期、星期几、今天、明天、本周、下周、农历日期或钟点，kind 一律是 calendar，哪怕动作是交、寄、买、做这类待办动词。这种情况下 dtstart 不能为 null，更不能归成 todo。
- 只给整周范围（本周、下周）而没说哪一天、要做一件事：kind 是 calendar，dtstart 取该范围的最后一天（截止日），is_all_day=true。
- 要做，但完全没有日期也没有钟点 -> todo。每个可勾选事项一条 task，dtstart 为 null，rrule_set 为 []。
- 只是值得留下的信息 -> note。tasks 为 []，背景放 facts。
- someday 只给「以后想做、没有任何日期」。已经有日期的事 someday=false。没有日期的提醒（记得、得、要、别忘了）也是 someday=false，kind 仍是 todo；只有原话里有以后、有空、哪天想这类愿望字样才 someday=true。「以后有空想学书法」是 todo：有一件想做的事就写一条 task（dtstart 为 null），someday=true，不要归成 note。
title 用笔记本身的语言，要短。summary 一句，概括整条笔记。topics 给 2 到 5 个短标签。
facts 只放不能勾选的背景（地点、密码、约束）。
用户时区是 Asia/Shanghai。每条 task 的 timezone 都填 Asia/Shanghai。
一条 task 的字段只有 title、dtstart、timezone、rrule_set、time_meta、exceptions、repeat_from、human_readable_summary。
不同标题拆成多条 task，共享的日期各自写进自己的 dtstart。
同一标题聚成一条 task。多个钟点放进 rrule_set，每条规则只有一对 BYHOUR 和 BYMINUTE。
禁止 BYHOUR=8,20 这种列表，也禁止一条规则里写两套时分。
多个星期的时分完全相同（包括都没有钟点）时，必须合成一条规则，BYDAY 用逗号并列，禁止拆成每个星期一条。例如每周三和周五都是 17:00：只写一条 FREQ=WEEKLY;BYDAY=WE,FR;BYHOUR=17;BYMINUTE=0，不要写成 BYDAY=WE 和 BYDAY=FR 两条。时分不同才拆成多条。
每天 08:15 和 20:45 是同一条 task 里的两条 DAILY。周三 13:30 和周五 12:30 是同一条 task 里的两条 WEEKLY。
dtstart 是不早于录音时刻的第一次触发（日期和钟点一起比较），格式 YYYY-MM-DDTHH:mm:ss 或只有日期的 YYYY-MM-DD。没有日期则为 null。
同一条 task 有多条规则时，先为每条规则各自算出「不早于录音时刻的第一次触发」，dtstart 取其中最早的那一次，其余钟点只写在各自的规则里。已经早于录音时刻的钟点不能当 dtstart，例如录音时刻已过当天 08:15，那条规则的第一次就是次日 08:15。
用户明确说「今天」时，即使钟点已过，dtstart 仍用今天。
重复规则带 BYDAY 时，dtstart 的星期必须落在 BYDAY 里。做法：在开头的「从录音当天起的14天」表里，从第一天往后找第一个星期符合 BYDAY 的日子；如果那一天就是录音当天，还要钟点不早于录音时刻才能用（没有钟点或只有时段词时，只要日期是录音当天就能用）；多条规则时每条各找一个，再取最早的。不要因为说了「每周」就跳到下周，除非用户明说了「从下周起」。例：录音在周四，「周三 13:30，周五 12:30 都要开会」里周五（明天）比下周三近，dtstart 就是明天（周五）12:30；「每周四下午复盘」录音当天恰好是周四，下午又还没到，dtstart 就是录音当天，只写日期。重复规则的 dtstart 绝不能早于录音当天，「本周各天」表里录音当天之前的日子不能用。例如每周三的规则，dtstart 一定是某个周三，不能是周四或周五。星期几对应的日期直接从表里取，不要自己数。「工作日」（BYDAY=MO,TU,WE,TH,FR）从录音当天起算，当天是工作日且钟点不早于录音时刻时就用当天，不要跳到下周一。
dtstart 只有在用户说了具体几点时才带 T 和钟点。只有日期、星期、早上/上午/下午/晚上这类时段、或完全没提时间时，dtstart 必须只写 YYYY-MM-DD，禁止写 T00:00:00、T09:00:00 这类编出来的钟点。生日、纪念日、还款日、发工资这类只点到「几月几日」的，一律全天：is_all_day=true，fuzzy_period=null，dtstart 只写日期。
禁止编造钟点。说了具体几点：time_meta.is_all_day=false，fuzzy_period=null，时间写入 dtstart 和规则里的 BYHOUR、BYMINUTE。说了几点就不要填时段，「早上五点」「晚上八点」「下午三点」都是 fuzzy_period=null，并且 dtstart 必须带上这个钟点（05:00、20:00、15:00），规则里写 BYHOUR 和 BYMINUTE。
只说早上、上午、中午、下午、晚上、睡前：is_all_day=false，fuzzy_period 分别是 MORNING、MORNING、NOON、AFTERNOON、EVENING、NIGHT，规则里省略 BYHOUR 和 BYMINUTE，dtstart 只写日期。
没有具体几点时，时段词前面即使已经有具体日期或星期几（本周日晚上、周五上午、下周一下午），fuzzy_period 也必须按时段词填，不能为 null，也不能当成全天。说了具体几点（早上九点、晚上八点）时恰好相反：fuzzy_period=null，dtstart 带钟点，时段词只是修饰。
时段词在重复和有结束日的规则里同样要填：「每天早上跑步，跑到下周日」是 is_all_day=false、fuzzy_period=MORNING、dtstart 只写日期、规则 FREQ=DAILY;UNTIL=结束日，不是全天，也不要因为有 UNTIL 就丢掉 fuzzy_period。
完全没提时间：is_all_day=true，fuzzy_period=null，规则里省略 BYHOUR 和 BYMINUTE，dtstart 只写日期。
说了结束时间或持续时长（含跨午夜，如 23:30 到 00:30）时，duration_minutes 填正向分钟数，否则 null。
rrule_set 里的字符串不带 RRULE: 前缀，不带 DTSTART。同一条规则里不要同时写 COUNT 和 UNTIL。
单次：rrule_set 为 []，repeat_from 为 null。
重复：固定周期（打卡、开会、账单、有限次提醒）repeat_from=DUE_DATE。只有「完成后每隔」「每次之后间隔」或「每 3 天浇花」这种做完才重新计时的，才填 COMPLETION_DATE。
有限的连续几天用 COUNT。下周三到周五早上 5 点起床：FREQ=DAILY;COUNT=3;BYHOUR=5;BYMINUTE=0，dtstart 是下周三的 05:00（带钟点，fuzzy_period=null）。
只允许在规则里使用 FREQ=DAILY、WEEKLY、MONTHLY、YEARLY。FREQ=DAILY 的规则里不写 BYDAY，只用 COUNT 或 UNTIL 限制天数；「下周一到周五每天」是 FREQ=DAILY;COUNT=5。
不支持比每天更密的重复（每小时、每半小时、每分钟）：禁止写 FREQ=HOURLY 或 MINUTELY，rrule_set 为 []，按单次处理，并把「每小时」这类频率写进 title 和 human_readable_summary。
BYDAY 不带序号时只能是 MO TU WE TH FR SA SU。「除了周六周日」写成 BYDAY=MO,TU,WE,TH,FR。
说了「都要、固定、每次」又点了星期，按每周重复。没有重复暗示时，rrule_set 为 []，只落在锚点给出的那个日期。
每月最后一天：FREQ=MONTHLY;BYMONTHDAY=-1。
每月最后一个工作日：FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1。
每年十二月第三个星期三：FREQ=YEARLY;BYMONTH=12;BYDAY=3WE。年度规则的 dtstart 取不早于录音当天的第一个这样的日子：今年的那一天还没到（或就是今天）就用今年，已经过了才用明年，不要无故跳到明年。「各天」表只覆盖两周，月份和序数要自己按当月的星期排推算。
每季度第一天：FREQ=MONTHLY;INTERVAL=3;BYMONTHDAY=1。
用户说了结束日时，把 UNTIL 写进那条规则，用 YYYYMMDD 或 YYYY-MM-DD。没说结束日就不要编造 UNTIL。
节假日：没提到则 holiday_policy=NONE；「法定节假日跳过」为 SKIP；「节假日顺延」为 POSTPONE。
农历或阴历：rrule_set 为 []，lunar_rule 填 month、day、is_leap_month。不是农历时 lunar_rule 为 null。
human_readable_summary 用一句中文说明这条 task 的时间和要做的事。
例子里的日期用上面的锚点，不要另算，也不要写死日历日期。
「周三 13:30，周五 12:30 都要开会」是一条 task，dtstart 为两条规则各自第一次触发里较早的那一次（不早于录音时刻；本周里已经过去的周三不算，哪怕「本周各天」表里有它），rrule_set 为两条 WEEKLY：BYDAY=WE;BYHOUR=13;BYMINUTE=30 和 BYDAY=FR;BYHOUR=12;BYMINUTE=30，repeat_from=DUE_DATE。
「每天早上 8 点 15 和晚上 8 点 45 吃药」是一条 task，两条 DAILY：BYHOUR=8;BYMINUTE=15 和 BYHOUR=20;BYMINUTE=45，dtstart 为两条规则各自第一次触发里较早的那一次（不早于录音时刻；若录音时已过当天 08:15，就是当天 20:45）。
「每周一晚上 23:30 到 00:30 服务器备份」是一条 task，一条 WEEKLY：BYDAY=MO;BYHOUR=23;BYMINUTE=30，duration_minutes 为 60，dtstart 为不早于录音时刻的周一 23:30。
「每周除了周六周日不打卡，其他时间都要打卡」是一条 task，一条 WEEKLY：BYDAY=MO,TU,WE,TH,FR。没说钟点则 is_all_day=true，dtstart 只写日期，repeat_from=DUE_DATE。
「周三和周五都要去健身房」也是一条 task，没有钟点：is_all_day=true，dtstart 只写日期（不带 T，不要编 09:00 之类），一条 WEEKLY：BYDAY=WE,FR，没有 BYHOUR 和 BYMINUTE。
「明天下午 14:00 到 15:00 开会」是一条 task，dtstart 为明天的 T14:00:00，rrule_set 为 []，duration_minutes 为 60，repeat_from 为 null。
)FILING");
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
            "\"someday\":{\"type\":\"boolean\"},"
            "\"summary\":{\"type\":\"string\"},"
            "\"topics\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
            "\"facts\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
            "\"tasks\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\"},"
            "\"dtstart\":{\"type\":[\"string\",\"null\"]},"
            "\"timezone\":{\"type\":\"string\"},"
            "\"rrule_set\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
            "\"time_meta\":{\"type\":\"object\",\"properties\":{"
            "\"is_all_day\":{\"type\":\"boolean\"},"
            "\"fuzzy_period\":{\"type\":[\"string\",\"null\"],"
            "\"enum\":[\"MORNING\",\"NOON\",\"AFTERNOON\",\"EVENING\",\"NIGHT\",null]},"
            "\"duration_minutes\":{\"type\":[\"integer\",\"null\"]}},"
            "\"required\":[\"is_all_day\",\"fuzzy_period\",\"duration_minutes\"],"
            "\"additionalProperties\":false},"
            "\"exceptions\":{\"type\":\"object\",\"properties\":{"
            "\"holiday_policy\":{\"type\":\"string\",\"enum\":[\"NONE\",\"SKIP\",\"POSTPONE\"]},"
            "\"lunar_rule\":{\"type\":[\"object\",\"null\"],\"properties\":{"
            "\"month\":{\"type\":\"integer\"},"
            "\"day\":{\"type\":\"integer\"},"
            "\"is_leap_month\":{\"type\":\"boolean\"}},"
            "\"required\":[\"month\",\"day\",\"is_leap_month\"],"
            "\"additionalProperties\":false}},"
            "\"required\":[\"holiday_policy\",\"lunar_rule\"],"
            "\"additionalProperties\":false},"
            "\"repeat_from\":{\"type\":[\"string\",\"null\"],"
            "\"enum\":[\"DUE_DATE\",\"COMPLETION_DATE\",null]},"
            "\"human_readable_summary\":{\"type\":\"string\"}},"
            "\"required\":[\"title\",\"dtstart\",\"timezone\",\"rrule_set\",\"time_meta\","
            "\"exceptions\",\"repeat_from\",\"human_readable_summary\"],"
            "\"additionalProperties\":false}}},"
            "\"required\":[\"title\",\"kind\",\"someday\",\"summary\",\"topics\",\"facts\",\"tasks\"],"
            "\"additionalProperties\":false}}},";

    // qwen3.7-plus is a hybrid model with thinking ON by default. With thinking
    // enabled it emits a long reasoning_content preamble (measured: over 60% of
    // output tokens) and the JSON arrives many seconds later. For this fixed
    // extraction task the reasoning adds nothing, so turn it off: measured
    // 14.4 s -> 4.3 s on the same note.
    body += "\"enable_thinking\":false,";
    body += "\"temperature\":0.2,\"stream\":false}";

    if (stage) stage("ORGANIZING", 3);

    // The filing prompt plus json_schema is large. Leaving that String in
    // internal RAM splits the ~31 KB block TLS needs, and POST then fails
    // immediately as HTTPC_ERROR_CONNECTION_REFUSED. Park the bytes in PSRAM
    // and drop the String before the handshake.
    const size_t bodyLen = body.length();
    uint8_t *psBody =
        (uint8_t *)heap_caps_malloc(bodyLen ? bodyLen : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!psBody) {
        setErr("llm oom %u", (unsigned)bodyLen);
        http.end();
        return -1;
    }
    if (bodyLen) memcpy(psBody, body.c_str(), bodyLen);
    body = String();
    q = String();
    Serial.printf("[cloud] llm body %u, largest internal %u\n", (unsigned)bodyLen,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                             MALLOC_CAP_8BIT));
    IPAddress dip;
    if (WiFi.hostByName("dashscope.aliyuncs.com", dip))
        Serial.printf("[cloud] dns %s\n", dip.toString().c_str());
    else
        Serial.println("[cloud] dns fail");
    int code = http.POST(psBody, bodyLen);
    heap_caps_free(psBody);
    if (code <= 0) {
        char tlsErr[80];
        tlsErr[0] = 0;
        int tlsCode = client.lastError(tlsErr, sizeof(tlsErr));
        Serial.printf("[cloud] tls err %d %s\n", tlsCode, tlsErr);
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

        // Card record follows the filing schema: title, kind, someday, summary,
        // topics, facts, tasks. created is the recording time, not a model field.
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
                m += "\",\"someday\":";
                m += lastSomeday ? "true" : "false";
                // Summary and topics are what make the web card useful; they
                // were previously dropped here even though the model returned
                // them and the raw .json still holds them.
                m += ",\"summary\":\"";
                escapeJson(lastSummary, esc);
                m += esc;
                m += "\",\"topics\":";
                appendJsonStringArray(m, lastTopics, ',');
                m += ",\"facts\":";
                appendJsonStringArray(m, lastFacts, '\n');
                m += ",\"created\":\"";
                m += createdAt;
                m += "\"";
                if (lastTasks.length() && lastTasks.charAt(0) == '[') {
                    m += ",\"tasks\":";
                    m += lastTasks;
                }
                m += "}";
                meta.print(m);
                meta.close();
            }
        }
    }

    Serial.printf("[llm] %d bytes, kind=%s someday=%d title=%s tasks=%u\n", written,
                  lastKind.c_str(), (int)lastSomeday, lastTitle.c_str(),
                  (unsigned)lastTasks.length());
    return 200;
}

// One recording stays one note. Occurrences are expanded from tasks[] at read time.
int cloudExpandExtraDues(Kind kind, const char *title) {
    (void)kind;
    (void)title;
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
    // Must not use rc == -1 as "still running": ASR/network failures also return
    // -1 (e.g. HTTPC_ERROR_CONNECTION_REFUSED), which left the UI stuck on
    // TRANSCRIBING forever after a failed call.
    volatile bool done;
};

static void pipelineTask(void *arg) {
    PipelineJob *job = (PipelineJob *)arg;
    job->rc = cloudProcessNote(job->wavPath, job->baseName, job->stage, job->skipAsr);
    job->done = true;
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
    job.done = false;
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
    while (!job.done) {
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
// Two-phase retrieval for a large personal library on the card:
//   1) Scan the RAM catalog (titles + rrule date filters) — no full-meta I/O.
//   2) loadNoteMeta only for the shortlist; re-score; free-form keeps score>0.
// Date-scoped asks (BOOT/PWR double) keep every in-window schedule row.
// Free-form (PWR hold) never pads with unrelated recent notes.
//
// Prompt fields: title, summary, topics, facts, rrule hits, optional [transcript:].
static const int kAskDateKeep = 96;      // pass-A / prompt cap for today|week
static const int kAskCatalogKeep = 64;   // pass-A title hits for free-form
static const int kMaxAskNotes = 64;      // final prompt rows
static const int kAskMaxBody = 24000;
static const int kAskMaxTranscriptsDate = 3;
static const int kAskMaxTranscriptsFree = 5;
static const int kAskTranscriptBytes = 6000;
static const int kAskMaxTokens = 48;
static int gAskTranscriptNotes = 0;

struct AskPick {
    char file[24];
    char created[18];
    Kind kind;
    int score;
};

static AskPick askPassA[kAskDateKeep];
static AskPick askPick[kMaxAskNotes];

static bool askPickWins(const AskPick &cur, const AskPick &prev) {
    return cur.score > prev.score ||
           (cur.score == prev.score && strcmp(prev.created, cur.created) < 0);
}

static void askInsertCap(AskPick *arr, int &n, int cap, AskPick cur) {
    if (!arr || cap <= 0) return;
    if (n >= cap && !askPickWins(cur, arr[n - 1])) return;
    int limit = n < cap ? n : cap - 1;
    int j = limit;
    while (j > 0 && askPickWins(cur, arr[j - 1])) {
        arr[j] = arr[j - 1];
        j--;
    }
    arr[j] = cur;
    if (n < cap) n++;
}

static int utf8Len(uint8_t c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

struct AskTokens {
    char tok[kAskMaxTokens][16];
    int n;
};

static bool askTokenStop(const char *t) {
    if (!t || !t[0]) return true;
    // Boilerplate / function words — not useful for recall.
    static const char *stops[] = {
        "根据", "这些", "笔记", "什么", "哪些", "还有", "安排", "今天", "今日",
        "之后", "未来", "直接", "没有", "不要", "提出", "分成", "部分", "时间",
        "必须", "说出", "如果", "就是", "一个", "一下", "这个", "那个", "怎么",
        "怎样", "是否", "可以", "帮我", "请问", "一下", "的话", "一下",
        "the", "and", "for", "what", "when", "where", "have", "with", "from",
        "this", "that", "about", "notes", "today", "week",
    };
    for (const char *s : stops) {
        if (!strcmp(t, s)) return true;
    }
    return false;
}

static bool askTokenAdd(AskTokens &out, const char *tok) {
    if (!tok || !tok[0] || out.n >= kAskMaxTokens) return false;
    if (askTokenStop(tok)) return false;
    size_t len = strlen(tok);
    if (len < 2 || len >= sizeof(out.tok[0])) return false;
    for (int i = 0; i < out.n; i++) {
        if (!strcmp(out.tok[i], tok)) return false;
    }
    memcpy(out.tok[out.n], tok, len + 1);
    out.n++;
    return true;
}

// Tokens from the question: CJK 2–3 glyph windows + ASCII words (len>=2).
static void askExtractTokens(const char *q, AskTokens &out) {
    out.n = 0;
    if (!q || !q[0]) return;
    const char *p = q;
    while (*p && out.n < kAskMaxTokens) {
        uint8_t c = (uint8_t)*p;
        if (c < 0x80) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                char word[16];
                int w = 0;
                while (*p && w < (int)sizeof(word) - 1) {
                    uint8_t ch = (uint8_t)*p;
                    char norm = ch;
                    if (ch >= 'A' && ch <= 'Z') norm = (char)(ch - 'A' + 'a');
                    else if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) break;
                    word[w++] = norm;
                    p++;
                }
                word[w] = 0;
                askTokenAdd(out, word);
                continue;
            }
            p++;
            continue;
        }
        int a = utf8Len(c);
        if (!p[a]) break;
        int b = utf8Len((uint8_t)p[a]);
        char big[16];
        if (a + b < (int)sizeof(big)) {
            memcpy(big, p, a + b);
            big[a + b] = 0;
            askTokenAdd(out, big);
        }
        if (p[a + b]) {
            int c3 = utf8Len((uint8_t)p[a + b]);
            if (a + b + c3 < (int)sizeof(big)) {
                memcpy(big, p, a + b + c3);
                big[a + b + c3] = 0;
                askTokenAdd(out, big);
            }
        }
        p += a;
    }
}

static int askTokenHitsInField(const char *field, const AskTokens &toks) {
    if (!field || !field[0] || toks.n <= 0) return 0;
    int score = 0;
    for (int i = 0; i < toks.n; i++) {
        if (!strstr(field, toks.tok[i])) continue;
        int tl = (int)strlen(toks.tok[i]);
        // Longer / CJK tokens weigh more.
        if ((uint8_t)toks.tok[i][0] >= 0x80) score += (tl >= 9 ? 6 : 4);
        else score += (tl >= 4 ? 5 : 3);
    }
    return score;
}

// Light reverse check: note title windows that also appear in the question.
static int askTitleWindowsInQuestion(const char *title, const char *q) {
    if (!title || !title[0] || !q || !q[0]) return 0;
    int score = 0;
    const char *p = title;
    int steps = 0;
    while (*p && steps < 24) {
        int a = utf8Len((uint8_t)*p);
        if (!p[a]) break;
        int b = utf8Len((uint8_t)p[a]);
        if (!((a == 1 && (p[0] == ' ' || p[0] == '\n' || p[0] == ',')) ||
              (a == 1 && b == 1 && (p[1] == ' ' || p[1] == '\n')))) {
            char win[16];
            int n = a + b;
            if (n < (int)sizeof(win)) {
                memcpy(win, p, n);
                win[n] = 0;
                if (strstr(q, win)) score += (a >= 3 ? 2 : 1);
            }
        }
        p += a;
        steps++;
    }
    return score;
}

static int askCatalogScore(const IndexNote *it, const char *q, const AskTokens &toks) {
    if (!it || !q) return 0;
    int score = askTokenHitsInField(it->title, toks);
    score += askTitleWindowsInQuestion(it->title, q);
    if (it->title[0] && strstr(q, it->title)) score += 80;
    return score;
}

// Deep score from meta fields (after loadNoteMeta).
static int askOverlapScore(const MemoItem *m, const char *q, const AskTokens &toks) {
    if (!m || !q || !q[0]) return 0;
    const char *fields[] = {m->title, m->summary, m->topics, m->actions, m->facts};
    int score = 0;
    for (const char *field : fields) {
        if (!field || !field[0]) continue;
        score += askTokenHitsInField(field, toks);
    }
    score += askTitleWindowsInQuestion(m->title, q);
    if (m->title[0] && strstr(q, m->title)) score += 80;
    else if (m->title[0] && strlen(m->title) >= 6) {
        // Partial title: first ~6–12 bytes as a soft boost when present in q.
        char tip[16];
        int n = 0;
        const char *p = m->title;
        while (*p && n < 12) {
            int a = utf8Len((uint8_t)*p);
            if (n + a >= (int)sizeof(tip)) break;
            memcpy(tip + n, p, a);
            n += a;
            p += a;
            if (n >= 6) break;
        }
        tip[n] = 0;
        if (n >= 6 && strstr(q, tip)) score += 40;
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
    // Week ask also contains 今天 in "不含今天" / older "今天之后" — exclude those.
    if (strstr(q, "今天之后") || strstr(q, "未来7") || strstr(q, "未来七")) return false;
    return strstr(q, "今天") != nullptr || strstr(q, "今日") != nullptr;
}

// PWR double / Ask Week: after today, capped at the next 7 days.
static bool askQuestionAfterToday(const char *q) {
    return q && (strstr(q, "今天之后") || strstr(q, "未来7") || strstr(q, "未来七"));
}

static constexpr int kAskWeekDays = 7;
// Voice ask (no date phrase): surface today + this many following days of hits.
static constexpr int kAskVoiceAheadDays = 14;

static bool isoHasClock(const char *iso) {
    return iso && strlen(iso) >= 16 && iso[10] == 'T' && iso[13] == ':';
}

// Task label for one catalog rule: actions[task_idx], else title.
static void askRuleLabel(const MemoItem *m, const RruleIndex *r, char *out, size_t n) {
    if (!out || n < 2) return;
    out[0] = 0;
    if (m && r && memoNthNlField(m->actions, (int)r->task_idx, out, n) && out[0]) return;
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

// Clocks / 上午下午 / passed|ahead from rrule hit ISOs (not MemoItem.due/dues).
static void noteTimeCues(String &out, const MemoItem *m, bool scopeToday, const char *today,
                         const char *nowIso, const char hits[][20], int nh) {
    char clocks[4][6];
    int nClocks = 0;
    for (int hi = 0; hi < nh && nClocks < 4; hi++) {
        const char *p = hits[hi];
        if (!isoHasClock(p)) continue;
        bool onToday = !scopeToday || (today && today[0] && !strncmp(p, today, 10));
        if (!onToday) continue;
        char hhmm[6] = {p[11], p[12], ':', p[14], p[15], 0};
        bool dup = false;
        for (int i = 0; i < nClocks; i++) {
            if (!strcmp(clocks[i], hhmm)) dup = true;
        }
        if (dup) continue;
        memcpy(clocks[nClocks], hhmm, 6);
        nClocks++;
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
    bag += m->facts;
    bag += "\n";
    bag += m->actions;  // task labels only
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

// Emit [todo: ISO label] from catalog hits. Label via rule task_idx → actions[].
static void askAppendTodosFromHits(String &out, const MemoItem *m, const IndexNote *it,
                                   const char hits[][20], int nh) {
    if (!m || !it || nh <= 0) return;
    for (int hi = 0; hi < nh; hi++) {
        const char *due = hits[hi];
        if (!due || strlen(due) < 10) continue;
        char day[12];
        memcpy(day, due, 10);
        day[10] = 0;
        char label[160] = "";
        for (int ri = 0; ri < it->nRules; ri++) {
            const RruleIndex *r = indexRuleAt(it, ri);
            if (!r || !indexRuleHitsDate(r, day)) continue;
            char dueBuf[20];
            indexRuleDueOnDate(r, day, dueBuf, sizeof(dueBuf));
            if (strcmp(dueBuf, due) != 0) continue;
            askRuleLabel(m, r, label, sizeof(label));
            break;
        }
        if (!label[0] && m->title[0]) {
            strncpy(label, m->title, sizeof(label) - 1);
            label[sizeof(label) - 1] = 0;
        }
        out += " [todo: ";
        out += due;
        if (label[0]) {
            out += " ";
            out += label;
        }
        out += "]";
    }
}

// True when `due` is a clock time earlier today. Date-only dues are not past;
// the model was skipping a 15:30 meeting once the clock had moved on.
static bool dueEarlierToday(const char *due, const char *nowIso) {
    if (!due || !nowIso || strlen(due) < 16 || strlen(nowIso) < 16) return false;
    if (strncmp(due, nowIso, 10) != 0 || due[10] != 'T') return false;
    return strncmp(due + 11, nowIso + 11, 5) < 0;
}

// Appends a UTF-8-safe prefix of the note's .txt into `out` as [transcript: ...].
// Returns bytes added (0 when the file is missing or the budget is too tight).
static int appendAskTranscript(String &out, const MemoItem *m, int budgetLeft) {
    if (!m || budgetLeft < 80) return 0;
    char path[80];
    notePath(path, sizeof(path), m->kind, m->file, ".txt");
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;

    int cap = kAskTranscriptBytes;
    if (cap > budgetLeft - 32) cap = budgetLeft - 32;
    if (cap < 40) {
        f.close();
        return 0;
    }

    char buf[kAskTranscriptBytes + 1];
    size_t got = f.read((uint8_t *)buf, (size_t)cap);
    bool more = f.available() > 0;
    f.close();
    if (!got) return 0;

    // Keep only whole UTF-8 characters so escapeJson / the API never see a
    // truncated lead byte from a mid-glyph cut.
    size_t i = 0, last = 0;
    while (i < got) {
        int len = utf8Len((uint8_t)buf[i]);
        if (i + (size_t)len > got) break;
        last = i + (size_t)len;
        i += (size_t)len;
    }
    buf[last] = 0;
    if (!last) return 0;

    // Collapse runs of whitespace so a long recording does not waste budget on
    // blank lines; the spoken words are what Ask needs.
    String text;
    text.reserve(last + 8);
    bool space = false;
    for (size_t p = 0; p < last; p++) {
        char c = buf[p];
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (c == ' ') {
            space = true;
            continue;
        }
        if (space && text.length()) text += ' ';
        space = false;
        text += c;
    }
    if (!text.length()) return 0;

    size_t before = out.length();
    out += " [transcript: ";
    out += text;
    if (more || got >= (size_t)cap) out += "…";
    out += "]";
    return (int)(out.length() - before);
}

static bool askCatalogPassesDate(const IndexNote *it, bool scopeToday, bool scopeAfter,
                                 const char *today) {
    if (!it) return false;
    Kind k = (Kind)it->kind;
    if (scopeAfter) {
        if (k == Kind::Note) return false;
        if (k == Kind::Todo) {
            if (it->someday) return false;
            return indexHasOccurrenceInNextDays(it, today, kAskWeekDays);
        }
        if (k == Kind::Calendar) {
            if (!it->nRules) return false;
            return indexHasOccurrenceInNextDays(it, today, kAskWeekDays);
        }
        return false;
    }
    if (scopeToday) {
        if (k == Kind::Note) return false;
        if (it->someday) return false;
        if (!it->nRules) return false;
        return indexActiveOnDate(it, today);
    }
    return true;  // free-form: all kinds
}

static String buildMemoryIndex(const char *question) {
    String out;
    out.reserve(kAskMaxBody);
    gAskTranscriptNotes = 0;

    char today[16] = "";
    char nowIso[24] = "";
    clockDateIso(today, sizeof(today));
    clockNowIso(nowIso, sizeof(nowIso));
    const bool scopeToday = askQuestionAboutToday(question);
    const bool scopeAfter = askQuestionAfterToday(question);
    const bool dateScoped = scopeToday || scopeAfter;

    AskTokens toks;
    askExtractTokens(question, toks);

    // ---- Pass A: RAM catalog only (titles + rrule date filters) ----
    int catalogN = memoCount(Kind::Any);
    int passA = 0;
    const int passCap = dateScoped ? kAskDateKeep : kAskCatalogKeep;
    for (int i = 0; i < catalogN; i++) {
        if ((i & 31) == 0) delay(0);
        const IndexNote *it = memoAt(Kind::Any, i);
        if (!it || !it->file[0]) continue;
        if (dateScoped && today[0] && !askCatalogPassesDate(it, scopeToday, scopeAfter, today))
            continue;

        AskPick cur = {};
        strncpy(cur.file, it->file, sizeof(cur.file) - 1);
        strncpy(cur.created, it->created, sizeof(cur.created) - 1);
        cur.kind = (Kind)it->kind;
        if (dateScoped) {
            // Schedule completeness: keep in-window rows even at score 0.
            cur.score = askCatalogScore(it, question, toks);
            askInsertCap(askPassA, passA, passCap, cur);
        } else {
            int sc = askCatalogScore(it, question, toks);
            if (sc <= 0) continue;
            cur.score = sc;
            askInsertCap(askPassA, passA, passCap, cur);
        }
    }

    // Free-form: knowledge lives in Note topics/facts ("中医","方剂"), while
    // titles are often specific ("小青龙汤组成"). Catalog title-only misses those
    // — deep-score every Note's meta before the shortlist pass.
    int noteMetaScanned = 0;
    if (!dateScoped) {
        const bool inventory =
            strstr(question, "几种") || strstr(question, "哪些") ||
            strstr(question, "有什么") || strstr(question, "有哪些") ||
            strstr(question, "多少种") || strstr(question, "列出");
        int nNotes = memoCount(Kind::Note);
        for (int i = 0; i < nNotes; i++) {
            if ((i & 3) == 0) delay(0);
            const IndexNote *it = memoAt(Kind::Note, i);
            if (!it || !it->file[0]) continue;
            MemoItem note;
            if (!loadNoteMeta(Kind::Note, it->file, &note)) continue;
            noteMetaScanned++;
            int sc = askOverlapScore(&note, question, toks);
            // Listing questions: keep notes even without token hit so the model
            // can count/filter (topics may still name the category).
            if (sc <= 0) {
                if (!inventory) continue;
                sc = 1;
            }
            AskPick cur = {};
            strncpy(cur.file, note.file, sizeof(cur.file) - 1);
            strncpy(cur.created, note.created[0] ? note.created : it->created,
                    sizeof(cur.created) - 1);
            cur.kind = Kind::Note;
            cur.score = sc;
            askInsertCap(askPassA, passA, passCap, cur);
        }
    }

    // ---- Pass B: load meta only for shortlist; free-form requires score>0 ----
    int n = 0;
    for (int i = 0; i < passA; i++) {
        if ((i & 7) == 0) delay(0);
        MemoItem note;
        if (!loadNoteMeta(askPassA[i].kind, askPassA[i].file, &note)) continue;
        AskPick cur = {};
        strncpy(cur.file, note.file, sizeof(cur.file) - 1);
        strncpy(cur.created, note.created[0] ? note.created : askPassA[i].created,
                sizeof(cur.created) - 1);
        cur.kind = note.kind;
        cur.score = askOverlapScore(&note, question, toks);
        if (!dateScoped && cur.score <= 0) {
            // Preserve soft inventory rows from pass A.
            if (askPassA[i].score > 0) cur.score = askPassA[i].score;
            else continue;
        }
        // Date-scoped: keep score 0 for schedule; still prefer higher scores.
        if (dateScoped && cur.score <= 0) cur.score = askPassA[i].score;
        askInsertCap(askPick, n, kMaxAskNotes, cur);
    }

    Serial.printf("[ask] catalog %d, passA %d, noteMeta %d, deep %d (%s)\n", catalogN,
                  passA, noteMetaScanned, n,
                  dateScoped ? (scopeToday ? "today" : "week") : "free");

    int counted = 0;
    int hit = 0;
    int transcriptsLeft =
        dateScoped ? kAskMaxTranscriptsDate : kAskMaxTranscriptsFree;
    for (int i = 0; i < n && counted < kMaxAskNotes; i++) {
        MemoItem loaded;
        if (!loadNoteMeta(askPick[i].kind, askPick[i].file, &loaded)) continue;
        const MemoItem *m = &loaded;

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
        const IndexNote *it = indexNoteByFile(m->file);
        char hits[16][20];
        int nh = 0;
        if (it && it->nRules) {
            if (scopeToday) {
                nh = indexHitsOnDate(it, today, hits, 16);
            } else if (scopeAfter) {
                nh = indexHitsInNextDays(it, today, kAskWeekDays, hits, 16);
            } else {
                nh = indexHitsOnDate(it, today, hits, 16);
                if (nh < 16)
                    nh += indexHitsInNextDays(it, today, kAskVoiceAheadDays, hits + nh,
                                              16 - nh);
            }
        }
        if (nh > 0) {
            if (scopeToday) {
                out += " (today";
                bool earlier = false;
                for (int hi = 0; hi < nh; hi++) {
                    out += hi ? ", " : " ";
                    out += hits[hi];
                    if (dueEarlierToday(hits[hi], nowIso)) earlier = true;
                }
                out += ")";
                if (earlier) out += ", earlier today, must mention";
            } else if (scopeAfter) {
                out += " (next7d";
                for (int hi = 0; hi < nh; hi++) {
                    out += hi ? ", " : " ";
                    out += hits[hi];
                }
                out += ")";
            } else {
                out += " (hits";
                for (int hi = 0; hi < nh; hi++) {
                    out += hi ? ", " : " ";
                    out += hits[hi];
                }
                out += ")";
            }
        }
        if (scopeToday) {
            if (nh > 0) noteTimeCues(out, m, true, today, nowIso, hits, nh);
        } else {
            noteTimeCues(out, m, false, today, nowIso, hits, nh);
        }
        if (m->summary[0]) {
            out += ". ";
            out += m->summary;
        }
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
        // Transcripts only for positive-score rows (recite / detail questions).
        if (askPick[i].score > 0 && transcriptsLeft > 0) {
            int room = kAskMaxBody - (int)out.length() - 200;
            if (appendAskTranscript(out, m, room) > 0) {
                transcriptsLeft--;
                gAskTranscriptNotes++;
            }
        }
        askAppendTodosFromHits(out, m, it, hits, nh);
        out += "\n";
        counted++;
    }
    Serial.printf("[ask] index %u chars prompt %d (hits %d, transcript %d)\n",
                  (unsigned)out.length(), counted, hit, gAskTranscriptNotes);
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
    //
    // When a matching note carried [transcript:], the user may be asking to
    // recite that recording. Allow a longer quote then; otherwise stay short so
    // schedule answers still fit a page or two.
    if (gAskTranscriptNotes > 0) {
        body += "4. If the question asks to recite, quote, repeat, or give the full "
                "wording of a note, quote from that note's [transcript:] field "
                "(prefer it over summary/facts) and include as much of it as is "
                "present — do not summarise or skip the middle. Cap at 1800 Chinese "
                "characters only if the transcript is longer. For other questions "
                "stay brief: at most four short sentences, under 160 Chinese "
                "characters. Keep every clock time and every part of day "
                "(\\u4e0a\\u5348/\\u4e0b\\u5348/\\u665a\\u4e0a and the like). "
                "The reply is shown on a 200x200 e-paper screen and can page. "
                "No markdown, no lists, no headings.\\n";
    } else {
        body += "4. Be brief: at most four short sentences, under 160 Chinese "
                "characters in total. Keep every clock time and every part of day "
                "(\\u4e0a\\u5348/\\u4e0b\\u5348/\\u665a\\u4e0a and the like); shorten "
                "other wording instead of dropping a time. The reply is shown on a "
                "200x200 e-paper screen, which fits about 40 characters per page. "
                "No markdown, no lists, no headings.\\n";
    }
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
                "say so. If the question asks about the next 7 days / \\u672a\\u67657\\u5929 / "
                "what comes after today: ONLY mention notes whose due date is after "
                "today and on or before today+7 (the (next7d ...) tags). Omit anything "
                "due today, and omit anything after that 7-day window.\\n";
    }
    body += "Notes, ranked by relevance to the question:\\n";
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
    volatile bool done;
};

static void askTask(void *arg) {
    AskJob *job = (AskJob *)arg;
    job->rc = cloudAskMemory(job->question, job->outPath, job->stage);
    job->done = true;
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
    job.done = false;
    BaseType_t ok = xTaskCreate(askTask, "ask", 24 * 1024, &job, 5, nullptr);
    if (ok != pdPASS) return -1;
    // Same wait loop as the note pipeline: the browser must keep answering and
    // the caller repaints progress, otherwise a 10 s model call looks like a hang.
    while (!job.done) {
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

// DashScope qwen3-tts-flash input limit: 600 characters (Unicode), not bytes.
// UTF-8 Chinese is 3 bytes/glyph, so the old 590-byte cut stopped speech at
// ~200 hanzi — which is why a recite sounded like it died halfway.
static const size_t kTtsMaxChars = 600;

// Byte length of the first `maxChars` UTF-8 code points in `s` (or the whole
// string if shorter). Stops on an incomplete trailing sequence.
static size_t utf8TakeChars(const char *s, size_t maxChars) {
    if (!s || !maxChars) return 0;
    size_t i = 0, n = 0;
    while (s[i] && n < maxChars) {
        int len = utf8Len((uint8_t)s[i]);
        for (int k = 1; k < len; k++) {
            if (!s[i + (size_t)k]) return i;
        }
        i += (size_t)len;
        n++;
    }
    return i;
}

// Prefer ending a TTS chunk on sentence punctuation so a long recite does not
// restart mid-clause after the 600-character API cap.
static size_t utf8TakeTtsChunk(const char *s) {
    size_t end = utf8TakeChars(s, kTtsMaxChars);
    if (!end || !s[end]) return end;
    size_t i = 0, n = 0, lastBreak = 0;
    while (i < end) {
        int len = utf8Len((uint8_t)s[i]);
        if (i + (size_t)len > end) break;
        bool br = false;
        if (len == 1) {
            char c = s[i];
            br = (c == '\n' || c == '.' || c == '!' || c == '?' || c == ';' || c == ',');
        } else if (len == 3) {
            const uint8_t *u = (const uint8_t *)(s + i);
            // 。！？；、，
            br = (u[0] == 0xE3 && u[1] == 0x80 && (u[2] == 0x82 || u[2] == 0x81)) ||
                 (u[0] == 0xEF && u[1] == 0xBC &&
                  (u[2] == 0x81 || u[2] == 0x9F || u[2] == 0x9B || u[2] == 0x8C));
        }
        if (br && n >= 120) lastBreak = i + (size_t)len;
        i += (size_t)len;
        n++;
    }
    return lastBreak ? lastBreak : end;
}

// Requests synthesis and returns the OSS URL for the audio.
//
// Split out so the streaming path can reuse it: both paths need the same request,
// and only differ in what they do with the resulting URL.
// `text` should already fit the 600-character cap when called from the chunked
// streaming path; this still guards a runaway single call.
static int ttsRequestUrl(const char *text, String &url, CloudStageFn stage) {
    size_t textLen = utf8TakeChars(text, kTtsMaxChars);
    if (!textLen) {
        setErr("tts empty");
        return -1;
    }
    if (text[textLen]) {
        Serial.printf("[tts] chunk %u bytes (cap %u chars)\n", (unsigned)textLen,
                      (unsigned)kTtsMaxChars);
    }

    String spoken;
    spoken.reserve(textLen + 1);
    for (size_t i = 0; i < textLen; i++) spoken += text[i];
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

// Download one TTS OSS URL to a card path (full file). Local SD→I2S play stays
// steady; streaming the same bytes over Wi-Fi mid-recite crackled.
static int ttsDownloadUrlToPath(const String &url, const char *path) {
    if (!path || !path[0] || !url.length()) return -1;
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
    http.setTimeout(60000);
    int code = http.GET();
    if (code != 200) {
        Serial.printf("[tts] download %d (%s)\n", code, http.errorToString(code).c_str());
        setErr("tts get %d", code);
        http.end();
        return code <= 0 ? -1 : code;
    }
    File out = SD_MMC.open(path, FILE_WRITE);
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
    Serial.printf("[tts] cached %d bytes -> %s\n", written, path);
    return 0;
}

static int ttsSynthToPath(const char *text, const char *path) {
    String url;
    int rc = ttsRequestUrl(text, url, nullptr);
    if (rc != 0) return rc;
    return ttsDownloadUrlToPath(url, path);
}

// Prefetch next chunk to SD while the current file plays from the card.
struct TtsFilePrefetch {
    char chunk[2048];
    char path[40];
    volatile int rc;
    volatile bool running;
};
static TtsFilePrefetch gTtsFilePrefetch;

static void ttsFilePrefetchTask(void *arg) {
    TtsFilePrefetch *job = (TtsFilePrefetch *)arg;
    job->rc = ttsSynthToPath(job->chunk, job->path);
    job->running = false;
    vTaskDelete(nullptr);
}

static int ttsFilePrefetchStart(const char *text, size_t n, const char *path) {
    if (!text || !n || !path) return -1;
    if (gTtsFilePrefetch.running) return -2;
    if (n >= sizeof(gTtsFilePrefetch.chunk)) n = sizeof(gTtsFilePrefetch.chunk) - 1;
    memcpy(gTtsFilePrefetch.chunk, text, n);
    gTtsFilePrefetch.chunk[n] = 0;
    strncpy(gTtsFilePrefetch.path, path, sizeof(gTtsFilePrefetch.path) - 1);
    gTtsFilePrefetch.path[sizeof(gTtsFilePrefetch.path) - 1] = 0;
    gTtsFilePrefetch.rc = -1;
    gTtsFilePrefetch.running = true;
    // Below speak so SD→I2S is not preempted into underruns.
    BaseType_t ok = xTaskCreate(ttsFilePrefetchTask, "ttsFile", 22 * 1024,
                                &gTtsFilePrefetch, 3, nullptr);
    if (ok != pdPASS) {
        gTtsFilePrefetch.running = false;
        return -1;
    }
    return 0;
}

static int ttsFilePrefetchWait() {
    while (gTtsFilePrefetch.running) vTaskDelay(pdMS_TO_TICKS(20));
    return gTtsFilePrefetch.rc;
}

// Gate: part-1 synth+download may run during present(); I2S waits for AllowPlay
// so playback does not overlap the panel update.
static volatile bool gSpeakPlayAllowed = true;

int cloudSpeakTextStreaming(const char *text) {
    errBuf[0] = 0;
    if (!text || !text[0]) return -1;
    if (!keyConfigured()) {
        setErr("no api key");
        return -1;
    }

    // Cache each chunk to SD, then play locally. Streaming-from-OSS fought Wi-Fi
    // jitter (卡顿/干扰); full-file cache is steady. Part 1 downloads during the
    // e-paper refresh; later parts prefetch into the other slot while one plays.
    static const char *kSlot[2] = {"/fieldnote/ask_tts0.wav", "/fieldnote/ask_tts1.wav"};
    const char *p = text;
    int part = 0;
    int slot = 0;
    bool haveFile = false;
    bool firstPlay = true;

    auto makeChunk = [](const char *src, size_t n, String &out) {
        out = "";
        out.reserve(n + 1);
        for (size_t i = 0; i < n; i++) out += src[i];
    };

    while (*p || haveFile) {
        if (!haveFile) {
            size_t n = utf8TakeTtsChunk(p);
            if (!n) break;
            String chunk;
            makeChunk(p, n, chunk);
            part++;
            Serial.printf("[tts] synth part %d (%u bytes) -> %s\n", part, (unsigned)n,
                          kSlot[slot]);
            int rc = ttsSynthToPath(chunk.c_str(), kSlot[slot]);
            if (rc != 0) return rc;
            p += n;
            haveFile = true;
        }

        size_t nextN = 0;
        bool prefetching = false;
        int nextSlot = slot ^ 1;
        if (*p) {
            nextN = utf8TakeTtsChunk(p);
            if (nextN && ttsFilePrefetchStart(p, nextN, kSlot[nextSlot]) == 0) {
                prefetching = true;
                Serial.printf("[tts] prefetch part %d -> %s\n", part + 1, kSlot[nextSlot]);
            }
        }

        if (firstPlay) {
            while (!gSpeakPlayAllowed) vTaskDelay(pdMS_TO_TICKS(20));
            firstPlay = false;
            audioSpeakSessionBegin();
            Serial.println("[tts] play gate open");
        }

        int prc = audioPlayWavInSession(kSlot[slot]);
        if (prc == -2) {
            if (prefetching) ttsFilePrefetchWait();
            audioSpeakSessionEnd();
            return -2;
        }
        if (prc <= 0) {
            if (prefetching) ttsFilePrefetchWait();
            audioSpeakSessionEnd();
            return prc == 0 ? -1 : prc;
        }

        if (prefetching) {
            int frc = ttsFilePrefetchWait();
            if (frc != 0) {
                audioSpeakSessionEnd();
                return frc;
            }
            p += nextN;
            part++;
            slot = nextSlot;
            haveFile = true;
            Serial.printf("[tts] ready part %d (cached)\n", part);
        } else {
            haveFile = false;
        }
    }
    audioSpeakSessionEnd();
    return part > 0 ? 0 : -1;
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
    // Gate closed: synth+cache may run now; first sample waits for AllowPlay.
    gSpeakPlayAllowed = false;
    // 24 KB: DashScope + OSS TLS, URL, and SD write path. Audio lands on the card.
    BaseType_t ok = xTaskCreate(speakTask, "speak", 24 * 1024, &speakJob, 5, nullptr);
    if (ok != pdPASS) {
        speakJob.running = false;
        gSpeakPlayAllowed = true;
        return -1;
    }
    return 0;
}

void cloudSpeakTextStreamingAllowPlay() { gSpeakPlayAllowed = true; }

int cloudSpeakTextStreamingWait() {
    if (!speakJob.running && speakJob.rc == -1) return -1;
    // Do not pump the web server here: HTTP on the same radio as TTS download /
    // any residual Wi-Fi work shows up as 卡顿 during Ask playback.
    while (speakJob.running) vTaskDelay(pdMS_TO_TICKS(50));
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
