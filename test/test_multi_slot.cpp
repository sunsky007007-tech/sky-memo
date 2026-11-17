// Host-side check of the multi-slot connect fallback.
//
// The device must try every saved network that is in range, not just the first SSID
// match. The earlier implementation returned a single slot and the caller gave up if
// it failed, so a stale password on the preferred network left the device offline
// next to a working second network -- and it never stopped retrying the wrong one.
//
// This models the two pieces that matter: which slots the probe reports as reachable
// (ordered: active first, then ascending), and how the connect loop walks them.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const int kMax = 5;
static int failures = 0;

#define CHECK(cond, label)                                  \
    do {                                                    \
        bool ok_ = (cond);                                  \
        if (!ok_) failures++;                               \
        printf("%-56s %s\n", label, ok_ ? "ok" : "FAIL");   \
    } while (0)

struct Pool {
    std::string ssid[kMax];
    std::string pass[kMax];
    int active = -1;

    void set(int i, const char *s, const char *p) {
        if (i < 0 || i >= kMax) return;
        ssid[i] = s ? s : "";
        pass[i] = p ? p : "";
    }
    bool get(int i) const { return i >= 0 && i < kMax && !ssid[i].empty(); }
};

// Mirrors netProbeAll: only saved networks that appear in the scan, active first.
static std::vector<int> probeAll(const Pool &pool,
                                 const std::vector<std::string> &scan,
                                 bool pretendOutOfRange = false) {
    std::vector<int> slots;
    if (pretendOutOfRange) return slots;
    auto visible = [&](const std::string &ssid) {
        for (const auto &s : scan) {
            if (s == ssid) return true;
        }
        return false;
    };
    if (pool.active >= 0 && pool.get(pool.active) && visible(pool.ssid[pool.active])) {
        slots.push_back(pool.active);
    }
    for (int i = 0; i < kMax; i++) {
        if (i == pool.active) continue;
        if (!pool.get(i)) continue;
        if (!visible(pool.ssid[i])) continue;
        slots.push_back(i);
    }
    return slots;
}

// Mirrors netConnectAny: try each in turn, stop at the first success.
// `works` says whether a slot's credentials are accepted.
static int connectAny(const std::vector<int> &slots,
                      const std::vector<int> &works,
                      std::vector<int> *tried = nullptr) {
    for (size_t i = 0; i < slots.size(); i++) {
        if (tried) tried->push_back(slots[i]);
        if (works[i]) return slots[i];
    }
    return -1;
}

static std::string join(const std::vector<int> &v) {
    std::string out;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) out += ",";
        out += std::to_string(v[i] + 1);   // 1-based for readability
    }
    return out.empty() ? "(none)" : out;
}

int main() {
    printf("multi-slot fallback\n");

    // --- 1. the reported bug: preferred network has a bad password ---
    {
        Pool p;
        p.set(0, "office", "old-password");   // in range, credentials stale
        p.set(1, "home", "good-password");    // in range, credentials fine
        p.active = 0;
        auto slots = probeAll(p, {"office", "home"});
        CHECK(slots.size() == 2, "both networks reported in range");
        CHECK(join(slots) == "1,2", "active slot listed first");
        std::vector<int> tried;
        int hit = connectAny(slots, {0, 1}, &tried);
        CHECK(hit == 1, "falls through to the working network");
        CHECK(join(tried) == "1,2", "tried both, in order");
    }

    // --- 2. first candidate works: no wasted attempts ---
    {
        Pool p;
        p.set(0, "home", "good");
        p.set(1, "office", "good");
        p.active = 0;
        auto slots = probeAll(p, {"home", "office"});
        std::vector<int> tried;
        int hit = connectAny(slots, {1, 0}, &tried);
        CHECK(hit == 0, "stops at the first success");
        CHECK(tried.size() == 1, "does not touch the second network");
    }

    // --- 3. none of the credentials work ---
    {
        Pool p;
        p.set(0, "a", "x");
        p.set(1, "b", "x");
        p.active = 0;
        auto slots = probeAll(p, {"a", "b"});
        std::vector<int> tried;
        int hit = connectAny(slots, {0, 0}, &tried);
        CHECK(hit == -1, "reports failure when all are rejected");
        CHECK(tried.size() == 2, "still tried every candidate");
    }

    // --- 4. only a non-active slot is in range ---
    {
        Pool p;
        p.set(0, "far-away", "x");
        p.set(2, "nearby", "y");
        p.active = 0;
        auto slots = probeAll(p, {"nearby"});
        CHECK(join(slots) == "3", "finds the in-range slot even when it is not active");
        CHECK(connectAny(slots, {1}) == 2, "connects on that slot");
    }

    // --- 5. nothing in range at all ---
    {
        Pool p;
        p.set(0, "gone", "x");
        p.active = 0;
        auto slots = probeAll(p, {});
        CHECK(slots.empty(), "no candidates when nothing is visible");
        CHECK(connectAny(slots, {}) == -1, "connectAny reports failure");
    }

    // --- 6. simulated outage yields no candidates ---
    {
        Pool p;
        p.set(0, "home", "x");
        auto slots = probeAll(p, {"home"}, /*pretendOutOfRange=*/true);
        CHECK(slots.empty(), "pretend-out-of-range suppresses all candidates");
    }

    // --- 7. empty slots are skipped, not treated as candidates ---
    {
        Pool p;
        p.set(0, "home", "x");
        p.set(3, "office", "y");     // 1 and 2 empty
        auto slots = probeAll(p, {"home", "office"});
        CHECK(join(slots) == "1,4", "empty slots skipped in the listing");
    }

    if (failures) {
        printf("\n%d check(s) FAILED\n", failures);
        return 1;
    }
    printf("\nall multi-slot checks passed\n");
    return 0;
}
