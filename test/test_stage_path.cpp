// Regression: after a failed stageToPending(), the cloud path must stay on
// notes/tmp*, not pending/<tmp>.wav (which does not exist).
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

static std::string pendingPath(const char *base) {
    return std::string("/fieldnote/pending/") + base + ".wav";
}

static std::string notePath(const char *base) {
    return std::string("/fieldnote/notes/") + base + ".wav";
}

// Mirrors the capture path choice after staging.
static std::string wavForPipeline(bool staged, const char *baseName) {
    if (staged) return pendingPath(baseName);
    return notePath(baseName);
}

int main() {
    printf("-- staging path selection --\n");

    CHECK(wavForPipeline(true, "pending003") == "/fieldnote/pending/pending003.wav",
          "staged note uses pending/");
    CHECK(wavForPipeline(false, "tmp003") == "/fieldnote/notes/tmp003.wav",
          "staging failure keeps notes/tmp*");

    // The old bug: always calling pendingPath after a failed stage.
    std::string buggy = pendingPath("tmp003");
    CHECK(buggy == "/fieldnote/pending/tmp003.wav", "buggy path would point at pending/tmp");
    CHECK(buggy != wavForPipeline(false, "tmp003"),
          "fixed path must not equal the buggy pending/tmp path");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
