// Host-side check of the ASK paging and memory-index logic.
//
// Two pieces are pure enough to verify without hardware, and both are the kind
// that fail silently on the device:
//
//   1. Paging. The page count goes in the header before the first page is drawn,
//      so an off-by-one shows the wrong total and can leave the last page blank.
//      Splitting by code point also has to be UTF-8 safe -- slicing a hanzi in
//      half renders one garbage cell and shifts the rest of the line.
//
//   2. Ordering the notes for the prompt. memoAt() returns filename order, and
//      serials restart per box, so "take the last N" silently picks the wrong
//      notes. This models the collect-and-sort-by-created path instead.
//
// Build/run: see tools/run_host_tests.sh or compile directly with g++ -std=c++17.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, label)                                  \
    do {                                                    \
        bool ok_ = (cond);                                  \
        if (!ok_) failures++;                               \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL");   \
    } while (0)

// ---------------------------------------------------------------- paging

// Byte length of one UTF-8 code point; 1 for ASCII and for a malformed lead byte
// (so the walk still advances and cannot loop forever).
static int utf8Len(const char *p) {
    unsigned char c = (unsigned char)*p;
    if ((c & 0x80) == 0x00) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int codePointCount(const std::string &s) {
    int n = 0;
    for (size_t i = 0; i < s.size();) {
        i += utf8Len(s.c_str() + i);
        n++;
    }
    return n;
}

// Mirrors advancePage() in main.cpp for CJK-dense answers: fixed 16 px cells.
// Firmware now uses cjkTakeFit (proportional ASCII) with kAskLines = 5.
static const int kAskLineW = 176;
static const int kAskLines = 5;
static const int kAskCellW = 16;
static const int kAsciiW = 8;
// 176 / 16 = 11 CJK cells per line; 5 lines => 55 cells per page.

static int cpWidth(const char *p) {
    unsigned char c = (unsigned char)*p;
    return (c < 0x80) ? kAsciiW : kAskCellW;
}

static bool isNoLineStart(const char *p) {
    static const char *const kBanned[] = {
        "\xEF\xBC\x8C", "\xE3\x80\x82", "\xE3\x80\x81", "\xEF\xBC\x9B", "\xEF\xBC\x9A",
        "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xEF\xBC\x89", "\xE3\x80\x8B", "\xE3\x80\x91",
        ",", ".", ";", ":", "?", "!", ")", "]", "}",
    };
    for (const char *b : kBanned) {
        if (strncmp(p, b, strlen(b)) == 0) return true;
    }
    return false;
}

static const char *advancePage(const char *p, int maxW) {
    int w = 0;
    int lines = 1;
    const char *lastSpace = nullptr;
    const char *q = p;
    while (*q) {
        int cw = cpWidth(q);
        if (w + cw > maxW) {
            if (lines >= kAskLines) {
                if (lastSpace) return lastSpace + 1;
                const char *cut = q;
                for (int guard = 0; guard < 4 && cut > p && isNoLineStart(cut); guard++) {
                    cut--;
                    while (cut > p && ((unsigned char)*cut & 0xC0) == 0x80) cut--;
                }
                return cut > p ? cut : q;
            }
            lines++;
            w = 0;
            if (*q == ' ') {
                q++;
                continue;
            }
        }
        if (*q == ' ') lastSpace = q;
        w += cw;
        q += utf8Len(q);
    }
    return q;
}

static std::vector<std::string> splitPages(const std::string &s) {
    std::vector<std::string> out;
    const char *p = s.c_str();
    while (*p) {
        const char *next = advancePage(p, kAskLineW);
        out.push_back(std::string(p, next - p));
        p = next;
    }
    if (out.empty()) out.push_back("");
    return out;
}

static void testPaging() {
    printf("-- paging --\n");

    CHECK(splitPages("").size() == 1, "empty answer is still one page");
    CHECK(splitPages("short").size() == 1, "short ASCII -> 1 page");

    // Capacity with the simplified ASCII=8 model: 22/line × 5 lines = 110.
    std::string a100(100, 'a');
    CHECK(splitPages(a100).size() == 1, "100 ASCII chars -> 1 page");
    std::string a200(200, 'a');
    CHECK(splitPages(a200).size() == 2, "200 ASCII chars -> 2 pages");

    // CJK: 11/line × 5 lines = 55 cells per page.
    std::string hanzi;
    for (int i = 0; i < 45; i++) hanzi += "\xE4\xB8\xAD";
    std::vector<std::string> hp = splitPages(hanzi);
    CHECK(hp.size() == 1, "45 hanzi -> 1 page");
    CHECK(codePointCount(hp[0]) == 45, "single page holds all 45 hanzi");

    std::string hanzi60;
    for (int i = 0; i < 60; i++) hanzi60 += "\xE4\xB8\xAD";
    std::vector<std::string> hp60 = splitPages(hanzi60);
    CHECK(hp60.size() == 2, "60 hanzi -> 2 pages");
    CHECK(codePointCount(hp60[0]) == 55, "page 1 holds 55 hanzi");

    // The real English answer from the device, which exposed word-splitting.
    std::string real =
        "Today you must buy M4 screws with cash and prepare seafood for lunch. "
        "Attend the meeting scheduled for 3 PM. All tasks due yesterday appear "
        "completed in the notes. No other outstanding items are listed for today.";
    std::vector<std::string> rp = splitPages(real);
    printf("  English: %d chars -> %d page(s)\n", (int)real.size(), (int)rp.size());

    bool cleanBreaks = true;
    for (size_t i = 0; i + 1 < rp.size(); i++) {
        size_t nextStart = 0;
        for (size_t k = 0; k <= i; k++) nextStart += rp[k].size();
        if (nextStart > 0 && nextStart < real.size() &&
            real[nextStart] != ' ' && real[nextStart - 1] != ' ') {
            cleanBreaks = false;
            printf("    broken at: ...%s|%s...\n",
                   real.substr(nextStart > 12 ? nextStart - 12 : 0,
                               nextStart > 12 ? 12 : nextStart).c_str(),
                   real.substr(nextStart, 12).c_str());
        }
    }
    CHECK(cleanBreaks, "no English page break splits a word");

    // A Chinese answer, which is what the device asks for now. No spaces at all, so
    // every break is a hard character cut -- and the punctuation rule has to keep
    // the page from opening with a full stop.
    std::string zh =
        "\xE4\xBB\x8A\xE5\xA4\xA9\xE8\xA6\x81\xE4\xB9\xB0"
        "M4\xE8\x9E\xBA\xE4\xB8\x9D\xEF\xBC\x8C"
        "\xE5\x87\x86\xE5\xA4\x87\xE5\x8D\x88\xE9\xA4\x90\xE7\x9A\x84\xE6\xB5\xB7\xE9\xB2\x9C\xE9\xA3\x9F\xE6\x9D\x90\xEF\xBC\x9B"
        "\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE5\xBC\x80\xE4\xBC\x9A\xE3\x80\x82"
        "\xE7\xAC\x94\xE8\xAE\xB0\xE9\x87\x8C\xE6\xB2\xA1\xE6\x9C\x89\xE5\x85\xB6\xE4\xBB\x96"
        "\xE6\x9C\xAA\xE5\xAE\x8C\xE6\x88\x90\xE7\x9A\x84\xE4\xBA\x8B\xE6\x83\x85\xE3\x80\x82";
    std::vector<std::string> zp = splitPages(zh);
    int zcells = codePointCount(zh);
    printf("  Chinese: %d cells (%d bytes) -> %d page(s)\n", zcells, (int)zh.size(),
           (int)zp.size());

    // A page must never begin with closing punctuation.
    bool noBadLead = true;
    for (size_t i = 1; i < zp.size(); i++) {
        if (zp[i].empty()) continue;
        const char *lead = zp[i].c_str();
        if (strncmp(lead, "\xEF\xBC\x8C", 3) == 0 ||   // ，
            strncmp(lead, "\xE3\x80\x82", 3) == 0 ||   // 。
            strncmp(lead, "\xEF\xBC\x9B", 3) == 0 ||   // ；
            strncmp(lead, "\xE3\x80\x81", 3) == 0) {   // 、
            noBadLead = false;
            printf("    page %d starts with punctuation\n", (int)i + 1);
        }
    }
    CHECK(noBadLead, "no Chinese page starts with closing punctuation");

    // A longer Chinese answer that actually spans pages, with punctuation landing
    // near the 40-cell boundary. Building it by hand so the punctuation sits where
    // the break falls: 38 hanzi, then "，" at position 39, so a naive cut at 40 would
    // start page 2 with the comma.
    std::string zh2;
    for (int i = 0; i < 38; i++) zh2 += "\xE4\xB8\xAD";      // 38 x 中
    zh2 += "\xEF\xBC\x8C";                                    // ，
    for (int i = 0; i < 30; i++) zh2 += "\xE6\x96\x87";      // 30 x 文
    zh2 += "\xE3\x80\x82";                                    // 。
    std::vector<std::string> zp2 = splitPages(zh2);
    printf("  Chinese long: %d cells -> %d page(s)\n", codePointCount(zh2),
           (int)zp2.size());
    CHECK(zp2.size() >= 2, "long Chinese answer spans pages");
    bool leadOk = true;
    for (size_t i = 1; i < zp2.size(); i++) {
        if (!zp2[i].empty() && strncmp(zp2[i].c_str(), "\xEF\xBC\x8C", 3) == 0) {
            leadOk = false;
            printf("    page %d starts with a full-width comma\n", (int)i + 1);
        }
    }
    CHECK(leadOk, "long Chinese pages avoid a leading comma");
    std::string zr2;
    for (const std::string &pg : zp2) zr2 += pg;
    CHECK(zr2 == zh2, "long Chinese pages reassemble exactly");

    // Reassembly must be lossless for both scripts.
    std::string rebuilt;
    for (const std::string &pg : rp) rebuilt += pg;
    CHECK(rebuilt == real, "English pages reassemble exactly");
    std::string zrebuild;
    for (const std::string &pg : zp) zrebuild += pg;
    CHECK(zrebuild == zh, "Chinese pages reassemble exactly");
}

// ---------------------------------------------------------------- ordering

struct Note {
    std::string file;
    std::string created;
};

// Mirrors buildMemoryIndex(): insertion sort by `created`, newest first, with an
// empty stamp sinking to the end.
static std::vector<Note> newestFirst(const std::vector<Note> &in) {
    std::vector<Note> out;
    for (const Note &m : in) {
        size_t j = out.size();
        while (j > 0 && out[j - 1].created < m.created) {
            j--;
        }
        out.insert(out.begin() + j, m);
    }
    return out;
}

static void testOrdering() {
    printf("\n-- prompt ordering --\n");

    // Serial order across boxes is calendar001, note001, note002, todo001 -- the
    // file order memoAt() reports. Taking the tail would pick todo001 (oldest).
    std::vector<Note> flat = {
        {"calendar001", "2026-11-10T08:00"},
        {"note001", "2026-11-14T21:30"},
        {"note002", "2026-11-15T07:45"},
        {"todo001", "2026-11-02T19:00"},
    };

    std::vector<Note> sorted = newestFirst(flat);
    CHECK(sorted.size() == 4, "all notes kept");
    CHECK(sorted[0].file == "note002", "newest note first");
    CHECK(sorted[1].file == "note001", "second newest next");
    CHECK(sorted[2].file == "calendar001", "then the 11-10 note");
    CHECK(sorted[3].file == "todo001", "oldest last");

    // The bug this guards against: naive reverse of file order.
    std::vector<Note> naive(flat.rbegin(), flat.rend());
    CHECK(naive[0].file == "todo001",
          "reversing file order would have led with the oldest");

    // Undated notes must not jump the queue.
    std::vector<Note> withEmpty = {
        {"note001", ""},
        {"note002", "2026-11-15T07:45"},
        {"note003", "2026-11-01T10:00"},
    };
    std::vector<Note> s2 = newestFirst(withEmpty);
    CHECK(s2[0].file == "note002", "dated note leads when one is undated");
    CHECK(s2[2].file == "note001", "undated note sorts last");
}

// ---------------------------------------------------------------- actions / .done

// Ask currently lists every action (mask ignored). Web Open/Done uses the mask.
static std::vector<std::string> askActions(const std::string &actions) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < actions.size()) {
        size_t nl = actions.find('\n', start);
        std::string one = (nl == std::string::npos) ? actions.substr(start)
                                                    : actions.substr(start, nl - start);
        while (!one.empty() && (one.back() == ' ' || one.back() == '\r')) one.pop_back();
        while (!one.empty() && one.front() == ' ') one.erase(one.begin());
        if (!one.empty()) out.push_back(one);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

// UI helper: which actions are still Open given <base>.done bitmask.
static std::vector<std::string> openForUi(const std::string &actions, uint16_t mask) {
    std::vector<std::string> out;
    size_t start = 0;
    int idx = 0;
    while (start < actions.size()) {
        size_t nl = actions.find('\n', start);
        std::string one = (nl == std::string::npos) ? actions.substr(start)
                                                    : actions.substr(start, nl - start);
        while (!one.empty() && (one.back() == ' ' || one.back() == '\r')) one.pop_back();
        while (!one.empty() && one.front() == ' ') one.erase(one.begin());
        if (!one.empty() && !((mask >> idx) & 1)) out.push_back(one);
        idx++;
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

static void testActions() {
    printf("\n-- actions / .done --\n");

    std::string acts = "edit the video\nwalk the dog\nbuy cat food";
    CHECK(askActions(acts).size() == 3, "ask lists all actions");
    CHECK(askActions(acts)[1] == "walk the dog", "ask keeps middle action");

    // Bit 1 Done in UI only — ask still sees three.
    CHECK(openForUi(acts, 0b010).size() == 2, "UI: one Done -> 2 Open");
    CHECK(openForUi(acts, 0b010)[1] == "buy cat food", "UI: Done action hidden");
    CHECK(askActions(acts).size() == 3, "ask ignores .done mask");

    CHECK(openForUi(acts, 0b111).empty(), "UI: all Done -> none Open");
    CHECK(askActions("only one").size() == 1, "single action, no newline");
}

int main() {
    testPaging();
    testOrdering();
    testActions();
    printf("\n%s\n", failures == 0 ? "ask logic ok"
                                   : (std::to_string(failures) + " failure(s)").c_str());
    return failures == 0 ? 0 : 1;
}
