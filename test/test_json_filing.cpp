// Host-side check of LLM filing JSON shape (tasks[] authority, UT-JSON-01/02/03).
#include <cstdio>
#include <cstring>
#include <string>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

static const int kTitleLen = 72;
static const int kTaskTitlesLen = 256;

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

static bool extractJsonArray(const std::string &json, const char *key, std::string &out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t at = json.find(needle);
    if (at == std::string::npos) return false;
    at = json.find(':', at);
    if (at == std::string::npos) return false;
    at++;
    while (at < json.size() &&
           (json[at] == ' ' || json[at] == '\n' || json[at] == '\r' || json[at] == '\t'))
        at++;
    if (at >= json.size() || json[at] != '[') return false;
    size_t start = at;
    int depth = 0;
    bool inStr = false;
    for (size_t i = at; i < json.size(); i++) {
        char c = json[i];
        if (inStr) {
            if (c == '\\' && i + 1 < json.size()) {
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
                out = json.substr(start, i + 1 - start);
                return !out.empty();
            }
        }
    }
    return false;
}

static bool hasExactKey(const std::string &json, const char *key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t at = 0;
    while ((at = json.find(needle, at)) != std::string::npos) {
        size_t after = at + needle.size();
        if (after >= json.size() || json[after] == '"' || json[after] == ':' ||
            json[after] == ' ' || json[after] == '\n' || json[after] == '\r' ||
            json[after] == '\t')
            return true;
        at = after;
    }
    return false;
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
    printf("-- UT-JSON-01 tasks[] authority --\n");
    {
        const char *js =
            "{\"title\":\"买螺丝\",\"kind\":\"calendar\",\"someday\":false,"
            "\"summary\":\"开会并买牛奶\",\"topics\":[\"会\"],\"facts\":[],"
            "\"tasks\":["
            "{\"title\":\"开会\",\"dtstart\":\"2026-11-18T15:00:00\","
            "\"timezone\":\"Asia/Shanghai\",\"rrule_set\":[],"
            "\"time_meta\":{\"is_all_day\":false,\"fuzzy_period\":null,"
            "\"duration_minutes\":null},"
            "\"exceptions\":{\"holiday_policy\":\"NONE\",\"lunar_rule\":null},"
            "\"repeat_from\":null,\"human_readable_summary\":\"开会\"},"
            "{\"title\":\"买牛奶\",\"dtstart\":\"2026-11-19\","
            "\"timezone\":\"Asia/Shanghai\",\"rrule_set\":[],"
            "\"time_meta\":{\"is_all_day\":true,\"fuzzy_period\":null,"
            "\"duration_minutes\":null},"
            "\"exceptions\":{\"holiday_policy\":\"NONE\",\"lunar_rule\":null},"
            "\"repeat_from\":null,\"human_readable_summary\":\"买牛奶\"}"
            "]}";
        std::string title, kind, tasks;
        CHECK(jsonField(js, "title", title) && title == "买螺丝", "title parsed");
        CHECK(jsonField(js, "kind", kind) && kind == "calendar", "kind parsed");
        CHECK(extractJsonArray(js, "tasks", tasks) && tasks.front() == '[', "tasks array");
        CHECK(tasks.find("\"dtstart\":\"2026-11-18T15:00:00\"") != std::string::npos,
              "first dtstart kept");
        CHECK(tasks.find("买牛奶") != std::string::npos, "second task title");
        CHECK(!hasExactKey(js, "due") && !hasExactKey(js, "dues") &&
                  !hasExactKey(js, "actions") && !hasExactKey(js, "repeat"),
              "no legacy schedule keys");
    }

    printf("\n-- UT-JSON-02 null / missing fields --\n");
    {
        const char *js =
            "{\"title\":\"随便记一下\",\"kind\":\"note\",\"someday\":false,"
            "\"summary\":\"备忘\",\"topics\":[\"备忘\"],\"facts\":[\"回头再看\"],"
            "\"tasks\":[]}";
        std::string kind, tasks, dt;
        CHECK(jsonField(js, "kind", kind) && kind == "note", "kind present");
        CHECK(extractJsonArray(js, "tasks", tasks) && tasks == "[]", "note tasks empty");
        CHECK(!jsonField(js, "due", dt), "no top-level due field");
    }
    {
        const char *js = "{\"title\":\"只有标题\"}";
        std::string title, kind, tasks;
        CHECK(jsonField(js, "title", title) && title == "只有标题", "title alone ok");
        CHECK(!jsonField(js, "kind", kind), "missing kind");
        CHECK(!extractJsonArray(js, "tasks", tasks), "missing tasks");
    }
    {
        const char *js =
            "{\"title\":\"待办\",\"kind\":\"todo\",\"someday\":false,"
            "\"summary\":\"无日期\",\"topics\":[\"todo\"],\"facts\":[],"
            "\"tasks\":[{\"title\":\"先想想\",\"dtstart\":null,"
            "\"timezone\":\"Asia/Shanghai\",\"rrule_set\":[],"
            "\"time_meta\":{\"is_all_day\":true,\"fuzzy_period\":null,"
            "\"duration_minutes\":null},"
            "\"exceptions\":{\"holiday_policy\":\"NONE\",\"lunar_rule\":null},"
            "\"repeat_from\":null,\"human_readable_summary\":\"先想想\"}]}";
        std::string tasks, dtstart;
        CHECK(extractJsonArray(js, "tasks", tasks), "todo tasks present");
        CHECK(jsonField(tasks, "dtstart", dtstart) && dtstart.empty(), "dtstart null -> empty");
        CHECK(tasks.find("\"rrule_set\":[]") != std::string::npos, "empty rrule_set");
    }

    printf("\n-- UT-JSON-03 UTF-8 safe truncation --\n");
    {
        std::string longTitle;
        for (int i = 0; i < 40; i++) longTitle += "\xE4\xB8\xAD";
        char buf[kTitleLen];
        copyUtf8(buf, sizeof(buf), longTitle.c_str());
        CHECK(strlen(buf) < kTitleLen, "title truncated under cap");
        CHECK(utf8Valid(buf), "title truncation stays valid UTF-8");
        CHECK((strlen(buf) % 3) == 0, "title cut on hanzi boundary");
    }
    {
        std::string longAct;
        for (int i = 0; i < 200; i++) longAct += "\xE4\xB9\xB0";
        char buf[kTaskTitlesLen];
        copyUtf8(buf, sizeof(buf), longAct.c_str());
        CHECK(strlen(buf) < kTaskTitlesLen, "taskTitles truncated under cap");
        CHECK(utf8Valid(buf), "taskTitles truncation stays valid UTF-8");
    }

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
