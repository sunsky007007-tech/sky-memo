// Regression: sticky createdAt across pending-queue drains.
//
// cloudProcessNote only reloads createdAt from meta/WAV when the in-RAM value
// is empty. A live recording sets it via cloudSetCreatedAt(); the offline queue
// must clear it before each note, or note N+1 resolves "today/tomorrow" against
// note N's speaking day.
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

// Minimal model of the pipeline's createdAt policy.
struct Pipeline {
    std::string createdAt;

    void setCreatedAt(const char *iso) { createdAt = iso ? iso : ""; }

    // Mirrors cloudProcessNote's reload gate.
    void ensureCreatedAt(const char *metaCreated, const char *wavMtime) {
        if (createdAt.size() >= 10) return;
        if (metaCreated && strlen(metaCreated) >= 10) {
            createdAt = metaCreated;
            return;
        }
        if (wavMtime && strlen(wavMtime) >= 10) createdAt = wavMtime;
    }

    const char *anchorDay() const {
        return createdAt.size() >= 10 ? createdAt.c_str() : "";
    }
};

// Correct queue drain: clear before each note, then let the pipeline reload.
static std::string drainOne(Pipeline &p, const char *meta, const char *mtime,
                            bool clearFirst) {
    if (clearFirst) p.setCreatedAt("");
    p.ensureCreatedAt(meta, mtime);
    return p.createdAt.size() >= 10 ? p.createdAt.substr(0, 10) : std::string();
}

int main() {
    printf("-- sticky createdAt (bug reproduced without clear) --\n");
    {
        Pipeline p;
        p.setCreatedAt("2026-11-14T18:52");  // leftover from a live capture
        std::string day = drainOne(p, nullptr, "2026-11-17T09:00", false);
        CHECK(day == "2026-11-14", "without clear, second note keeps prior day");
    }

    printf("\n-- queue drain clears between notes --\n");
    {
        Pipeline p;
        p.setCreatedAt("2026-11-14T18:52");
        std::string a = drainOne(p, "2026-11-16T10:00", "2026-11-16T10:01", true);
        std::string b = drainOne(p, nullptr, "2026-11-17T09:00", true);
        CHECK(a == "2026-11-16", "note A anchors to its meta created");
        CHECK(b == "2026-11-17", "note B anchors to its wav mtime after clear");
        CHECK(a != b, "two pending notes do not share one anchor day");
    }

    printf("\n-- live capture may keep an explicit timestamp --\n");
    {
        Pipeline p;
        p.setCreatedAt("2026-11-17T08:15");  // set just before pipeline
        p.ensureCreatedAt(nullptr, "2026-11-17T08:20");
        CHECK(strncmp(p.anchorDay(), "2026-11-17T08:15", 16) == 0,
              "explicit recording time wins over wav mtime");
    }

    printf("\n-- prefer meta created over wav mtime when cleared --\n");
    {
        Pipeline p;
        std::string day = drainOne(p, "2026-11-10T12:00", "2026-11-11T12:00", true);
        CHECK(day == "2026-11-10", "meta created beats wav mtime");
    }

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
