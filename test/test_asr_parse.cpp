// Host-side check of the DashScope-native ASR response parser.
//
// The real reply nests a sentence object inside output, and sentence.text
// appears BEFORE output.text in the byte stream. A parser that just searches
// for "text" returns the wrong (partial) string, so this is worth a test.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

static void appendUtf8(std::string &out, uint32_t cp) {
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

static bool unescapeAt(const std::string &body, size_t at, std::string &out) {
    out.clear();
    while (at < body.size()) {
        char c = body[at++];
        if (c == '"') return true;
        if (c != '\\') {
            out += c;
            continue;
        }
        if (at >= body.size()) break;
        char e = body[at++];
        switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            if (at + 4 > body.size()) return false;
            int h0 = hexVal(body[at]), h1 = hexVal(body[at + 1]);
            int h2 = hexVal(body[at + 2]), h3 = hexVal(body[at + 3]);
            if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return false;
            uint32_t cp = (h0 << 12) | (h1 << 8) | (h2 << 4) | h3;
            at += 4;
            appendUtf8(out, cp);
            break;
        }
        default: out += e; break;
        }
    }
    return false;
}

static bool extractContent(const std::string &body, std::string &out) {
    size_t at = body.find("\"message\"");
    if (at == std::string::npos) return false;
    at = body.find("\"content\"", at);
    if (at == std::string::npos) return false;
    at = body.find(':', at);
    if (at == std::string::npos) return false;
    at++;
    while (at < body.size() && (body[at] == ' ' || body[at] == '\n' || body[at] == '\r' || body[at] == '\t')) at++;
    if (at >= body.size() || body[at] != '"') return false;
    return unescapeAt(body, at + 1, out);
}

static bool extractNativeText(const std::string &body, std::string &out) {
    size_t at = body.find("\"output\"");
    if (at == std::string::npos) return false;
    at = body.find('{', at);
    if (at == std::string::npos) return false;

    int baseDepth = 1;
    at++;
    bool inStr = false;
    bool esc = false;

    for (size_t i = at; i < body.size(); i++) {
        char c = body[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            if (baseDepth == 1 && body.compare(i, 6, "\"text\"") == 0) {
                size_t colon = body.find(':', i + 6);
                if (colon == std::string::npos) return false;
                size_t q = colon + 1;
                while (q < body.size() && (body[q] == ' ' || body[q] == '\n' || body[q] == '\r' || body[q] == '\t')) q++;
                if (q >= body.size() || body[q] != '"') return false;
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

static int failures = 0;

static void expect(const char *label, const std::string &body, bool wantOk, const std::string &wantText) {
    std::string got;
    bool ok = extractNativeText(body, got);
    bool pass = (ok == wantOk) && (!wantOk || got == wantText);
    if (!pass) failures++;
    printf("%-32s %s", label, pass ? "ok\n" : "FAIL");
    if (!pass) {
        printf("  (ok=%d text=\"%s\" wanted ok=%d text=\"%s\")\n",
               ok, got.c_str(), wantOk, wantText.c_str());
    }
}

int main() {
    // Shape taken from a real qwen-audio-3.1-asr-flash reply: the sentence
    // object (and its own "text") comes first inside output.
    const std::string real =
        "{\"output\":{\"output\":{\"request_id\":\"x\",\"sentence\":{\"begin_time\":160,"
        "\"end_time\":1698,\"sentence_end\":true,\"sentence_id\":1,\"text\":\"关于使用阿里云。\","
        "\"words\":[{\"begin_time\":160,\"end_time\":520,\"text\":\"关于\"}]},"
        "\"text\":\"关于使用阿里云。\"},\"request_id\":\"x\","
        "\"sentence\":{\"text\":\"关于使用阿里云。\"},\"text\":\"关于使用阿里云。\","
        "\"usage\":{\"duration\":2}},\"usage\":{\"duration\":2},\"request_id\":\"x\"}";
    expect("real reply, one sentence", real, true, "关于使用阿里云。");

    // Multi-sentence: output.text is the joined full transcript while the
    // nested sentence.text is only the final sentence. Picking the wrong one
    // silently loses audio.
    const std::string multi =
        "{\"output\":{\"text\":\"第一句。第二句。\","
        "\"sentence\":{\"text\":\"第二句。\"},\"usage\":{\"duration\":9}}}";
    expect("multi-sentence takes full text", multi, true, "第一句。第二句。");

    // Keys that merely contain the word text must not match.
    const std::string tricky =
        "{\"output\":{\"text_with_suffix\":\"nope\",\"text\":\"right\"}}";
    expect("ignores text_with_suffix", tricky, true, "right");

    // Escapes inside the transcript.
    const std::string escapes =
        "{\"output\":{\"text\":\"line1\\nline2 \\\"q\\\"\"}}";
    expect("unescapes newline and quotes", escapes, true, "line1\nline2 \"q\"");

    // Unicode escapes.
    const std::string uni = "{\"output\":{\"text\":\"\\u4f60\\u597d\"}}";
    expect("decodes \\u escapes", uni, true, "你好");

    expect("missing output is an error", "{\"code\":\"x\"}", false, "");
    expect("empty object is an error", "{}", false, "");

    printf("\n%s\n", failures == 0 ? "all parser checks passed" : "PARSER HAS A BUG");
    return failures == 0 ? 0 : 1;
}
