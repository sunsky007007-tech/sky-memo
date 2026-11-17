// Host-side check of LLM filing JSON → meta fields (UT-JSON-01/02/03).
//
// Mirrors cloud.cpp jsonField / jsonActionObjects / parseFiling enough to catch
// aligned actions/dues, null dues, missing fields, and UTF-8-safe truncation.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

static const int kTitleLen = 72;
static const int kActionsLen = 512;

static bool unescapeAt(const std::string &body, size_t at, std::string &out) {
    out.clear();
    while (at < body.size()) {
        char c = body[at++];
        if (c == '"') return true;
        if (c == '\\' && at < body.size()) {
            char e = body[at++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                out += e;
                break;
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            default:
                out += e;
                break;
            }
        } else {
            out += c;
        }
    }
    return false;
}

static bool jsonField(const std::string &obj, const char *key, std::string &out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t at = obj.find(needle);
    if (at == std::string::npos) return false;
    at = obj.find(':', at + needle.size());
    if (at == std::string::npos) return false;
    at++;
    while (at < obj.size() && (obj[at] == ' ' || obj[at] == '\n' || obj[at] == '\r' ||
                               obj[at] == '\t'))
        at++;
    if (at >= obj.size()) return false;
    if (obj.compare(at, 4, "null") == 0) {
        out = "";
        return true;
    }
    if (obj[at] == '"') return unescapeAt(obj, at + 1, out);
    size_t end = at;
    while (end < obj.size() && obj[end] != ',' && obj[end] != '}' && obj[end] != ' ') end++;
    out = obj.substr(at, end - at);
    return true;
}

static bool jsonActionObjects(const std::string &obj, std::string &actionsOut,
                              std::string &duesOut) {
    actionsOut.clear();
    duesOut.clear();
    size_t at = obj.find("\"actions\"");
    if (at == std::string::npos) return false;
    at = obj.find('[', at);
    if (at == std::string::npos) return false;
    at++;
    while (at < obj.size() &&
           (obj[at] == ' ' || obj[at] == '\n' || obj[at] == '\r' || obj[at] == '\t'))
        at++;
    if (at >= obj.size() || obj[at] != '{') return false;

    bool first = true;
    int depth = 0;
    int objStart = -1;
    for (size_t i = at; i < obj.size(); i++) {
        char c = obj[i];
        if (c == '{') {
            if (depth == 0) objStart = (int)i;
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0 && objStart >= 0) {
                std::string one = obj.substr((size_t)objStart, i + 1 - (size_t)objStart);
                std::string due, act;
                if (!jsonField(one, "action", act)) act = "";
                if (!jsonField(one, "due", due)) due = "";
                while (!act.empty() && (act.back() == ' ' || act.back() == '\n')) act.pop_back();
                while (!due.empty() && (due.back() == ' ' || due.back() == '\n')) due.pop_back();
                if (!act.empty()) {
                    if (!first) {
                        actionsOut += '\n';
                        duesOut += '\n';
                    }
                    actionsOut += act;
                    duesOut += due;
                    first = false;
                }
                objStart = -1;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return !actionsOut.empty();
}

struct Filing {
    std::string title, kind, due, summary, actions, dues;
};

static Filing parseFiling(const std::string &contentJson) {
    Filing f;
    if (!jsonField(contentJson, "title", f.title)) f.title = "";
    if (!jsonField(contentJson, "kind", f.kind)) f.kind = "";
    if (!jsonField(contentJson, "due", f.due)) f.due = "";
    if (!jsonField(contentJson, "summary", f.summary)) f.summary = "";
    if (!jsonActionObjects(contentJson, f.actions, f.dues)) {
        f.actions = "";
        f.dues = "";
    }
    if (f.due.empty() && !f.dues.empty()) {
        size_t cut = f.dues.find('\n');
        f.due = cut == std::string::npos ? f.dues : f.dues.substr(0, cut);
        size_t pos = cut;
        while (f.due.empty() && pos != std::string::npos && pos + 1 < f.dues.size()) {
            size_t next = f.dues.find('\n', pos + 1);
            f.due = next == std::string::npos ? f.dues.substr(pos + 1)
                                              : f.dues.substr(pos + 1, next - (pos + 1));
            pos = next;
        }
    }
    return f;
}

static int nlCount(const std::string &s) {
    if (s.empty()) return 0;
    int n = 1;
    for (char c : s)
        if (c == '\n') n++;
    return n;
}

static void copyUtf8(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        size_t cut = n;
        while (cut > 0 && ((unsigned char)src[cut] & 0xC0) == 0x80) cut--;
        n = cut;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static bool utf8Valid(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80) {
            p++;
            continue;
        }
        if ((*p & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
            p += 2;
            continue;
        }
        if ((*p & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            p += 3;
            continue;
        }
        return false;
    }
    return true;
}

int main() {
    printf("-- UT-JSON-01 actions[{due,action}] alignment --\n");
    {
        const char *js =
            "{\"title\":\"买螺丝\",\"kind\":\"calendar\","
            "\"due\":\"2026-11-18T15:00\","
            "\"actions\":["
            "{\"due\":\"2026-11-18T15:00\",\"action\":\"开会\"},"
            "{\"due\":\"2026-11-19\",\"action\":\"买牛奶\"}"
            "]}";
        Filing f = parseFiling(js);
        CHECK(f.title == "买螺丝", "title parsed");
        CHECK(f.kind == "calendar", "kind parsed");
        CHECK(f.due == "2026-11-18T15:00", "top-level due kept");
        CHECK(nlCount(f.actions) == 2, "two action rows");
        CHECK(nlCount(f.dues) == 2, "two due rows");
        CHECK(f.actions == "开会\n买牛奶", "action labels joined");
        CHECK(f.dues == "2026-11-18T15:00\n2026-11-19", "dues aligned 1:1");
    }

    printf("\n-- UT-JSON-02 null / missing fields --\n");
    {
        const char *js =
            "{\"title\":\"随便记一下\",\"kind\":\"note\",\"due\":null,"
            "\"actions\":[{\"due\":null,\"action\":\"回头再看\"}]}";
        Filing f = parseFiling(js);
        CHECK(f.due.empty(), "due:null -> empty");
        CHECK(f.kind == "note", "kind present");
        CHECK(f.actions == "回头再看", "action kept when due null");
        CHECK(f.dues.empty() || f.dues == "", "null due row stays empty string");
        CHECK(nlCount(f.actions) == nlCount(f.dues) || f.dues.empty(),
              "single null-due action still one row");
    }
    {
        const char *js = "{\"title\":\"只有标题\"}";
        Filing f = parseFiling(js);
        CHECK(f.title == "只有标题", "title alone ok");
        CHECK(f.kind.empty(), "missing kind -> empty (caller maps to note)");
        CHECK(f.due.empty(), "missing due -> empty");
        CHECK(f.actions.empty(), "missing actions -> empty");
    }
    {
        // due null on first row, real due on second: earliest non-empty becomes top due
        const char *js =
            "{\"title\":\"混合\",\"kind\":\"todo\",\"due\":null,"
            "\"actions\":["
            "{\"due\":null,\"action\":\"先想想\"},"
            "{\"due\":\"2026-11-20\",\"action\":\"再去做\"}"
            "]}";
        Filing f = parseFiling(js);
        CHECK(f.actions == "先想想\n再去做", "both actions kept");
        CHECK(nlCount(f.dues) == 2, "dues has two lines (first empty)");
        CHECK(f.due == "2026-11-20", "top due skips leading empty dues");
    }

    printf("\n-- UT-JSON-03 UTF-8 safe truncation --\n");
    {
        // 中 is 3 bytes; fill past kTitleLen.
        std::string longTitle;
        for (int i = 0; i < 40; i++) longTitle += "\xE4\xB8\xAD";  // 120 bytes
        char buf[kTitleLen];
        copyUtf8(buf, sizeof(buf), longTitle.c_str());
        CHECK(strlen(buf) < kTitleLen, "title truncated under cap");
        CHECK(utf8Valid(buf), "title truncation stays valid UTF-8");
        CHECK((strlen(buf) % 3) == 0, "title cut on hanzi boundary");
    }
    {
        std::string longAct;
        for (int i = 0; i < 200; i++) longAct += "\xE4\xB9\xB0";  // 买
        char buf[kActionsLen];
        copyUtf8(buf, sizeof(buf), longAct.c_str());
        CHECK(strlen(buf) < kActionsLen, "actions truncated under cap");
        CHECK(utf8Valid(buf), "actions truncation stays valid UTF-8");
    }

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
