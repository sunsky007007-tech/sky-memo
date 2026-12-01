// Host-side check of ASR chunk sizing and transcript joining.
//
// Mirrors the constants and helpers used by runAsr() in src/cloud.cpp so a
// long note is split the same way on the device.

#include <cstdio>
#include <cstring>
#include <string>

static int fails = 0;
#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond)                                                              \
            printf("  OK  %s\n", msg);                                         \
        else {                                                                 \
            printf(" FAIL %s\n", msg);                                         \
            fails++;                                                           \
        }                                                                      \
    } while (0)

static const int kAsrChunkSeconds = 30;
static const int kMaxNoteSeconds = 120;
static const size_t kPcmBytesPerSec = 16000 * 2;
static const size_t kChunkBytes = (size_t)kAsrChunkSeconds * kPcmBytesPerSec;

static int chunkCount(size_t pcmTotal) {
    if (!pcmTotal) return 0;
    if (pcmTotal <= kChunkBytes) return 1;
    return (int)((pcmTotal + kChunkBytes - 1) / kChunkBytes);
}

static void appendTranscriptPart(std::string &all, const std::string &part) {
    std::string t = part;
    while (!t.empty() && (t.back() == ' ' || t.back() == '\n' || t.back() == '\r' ||
                          t.back() == '\t'))
        t.pop_back();
    size_t start = 0;
    while (start < t.size() &&
           (t[start] == ' ' || t[start] == '\n' || t[start] == '\r' || t[start] == '\t'))
        start++;
    t = t.substr(start);
    if (t.empty()) return;
    if (all.empty()) {
        all = t;
        return;
    }
    char a = all.back();
    char b = t.front();
    auto latin = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (latin(a) && latin(b)) all += ' ';
    all += t;
}

int main() {
    printf("== ASR chunk budget ==\n");
    CHECK(kMaxNoteSeconds == 120, "recording cap is 120 s");
    CHECK(kAsrChunkSeconds == 30, "chunk length is 30 s");
    CHECK(kChunkBytes == 960000, "30 s PCM is 960000 bytes");
    CHECK(chunkCount(kChunkBytes) == 1, "exactly 30 s stays one call");
    CHECK(chunkCount(kChunkBytes - 2) == 1, "under 30 s stays one call");
    CHECK(chunkCount(kChunkBytes + 2) == 2, "just over 30 s becomes two calls");
    CHECK(chunkCount((size_t)kMaxNoteSeconds * kPcmBytesPerSec) == 4,
          "120 s becomes four calls");

    printf("\n== transcript join ==\n");
    std::string all;
    appendTranscriptPart(all, "明天开会");
    appendTranscriptPart(all, "讨论预算");
    CHECK(all == "明天开会讨论预算", "CJK concatenates with no space");

    all.clear();
    appendTranscriptPart(all, "buy milk");
    appendTranscriptPart(all, "and eggs");
    CHECK(all == "buy milk and eggs", "Latin join inserts a space");

    all.clear();
    appendTranscriptPart(all, "  ");
    appendTranscriptPart(all, "只留有效");
    CHECK(all == "只留有效", "blank chunk is skipped");

    printf("\n== parts path / resume join ==\n");
    // Mirrors asrPartsPath(): strip ".asr.json", append ".asr.parts".
    auto partsPath = [](const std::string &asrJson) {
        const std::string suffix = ".asr.json";
        if (asrJson.size() >= suffix.size() &&
            asrJson.compare(asrJson.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return asrJson.substr(0, asrJson.size() - suffix.size()) + ".asr.parts";
        }
        return asrJson + ".asr.parts";
    };
    CHECK(partsPath("/fieldnote/pending/pending001.asr.json") ==
              "/fieldnote/pending/pending001.asr.parts",
          "parts path beside asr.json");

    // Resume rebuilds the joined transcript from completed parts only.
    std::string resumed;
    const char *saved[] = {"第一段", "第二段", "第三段"};
    for (int i = 0; i < 2; i++) appendTranscriptPart(resumed, saved[i]);
    CHECK(resumed == "第一段第二段", "resume joins finished parts before retry");

    if (fails) {
        printf("\n%d failure(s)\n", fails);
        return 1;
    }
    printf("\nall passed\n");
    return 0;
}
