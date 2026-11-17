// Host-side check of the Wi-Fi profile pool bookkeeping.
//
// The device keeps five slots and an "active" pointer. Getting the cycling wrong
// would make the BOOT gesture switch to an empty slot and drop the connection,
// which is the one situation where the user has no browser to recover with.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const int kMax = 5;
static int failures = 0;

// Minimal stand-in for the NVS-backed store.
struct Pool {
    std::string ssid[kMax];
    std::string pass[kMax];
    int active = -1;

    bool get(int i) const { return i >= 0 && i < kMax && !ssid[i].empty(); }
    void set(int i, const char *s, const char *p) {
        if (i < 0 || i >= kMax) return;
        if (!s || !s[0]) {
            ssid[i].clear();
            pass[i].clear();
            if (active == i) active = -1;
            return;
        }
        ssid[i] = s;
        pass[i] = p ? p : "";
    }
    // Mirrors wifiCycleActive: one pass over the remaining slots.
    int cycle() {
        for (int step = 1; step <= kMax; step++) {
            int idx = ((active + step) % kMax + kMax) % kMax;
            if (get(idx)) {
                active = idx;
                return idx;
            }
        }
        return -1;
    }
};

static void expectCycle(const char *label, Pool &p, int wantIndex, const char *wantSsid) {
    int got = p.cycle();
    bool ok = got == wantIndex;
    if (ok && wantIndex >= 0) ok = p.ssid[wantIndex] == wantSsid;
    if (!ok) failures++;
    printf("%-40s -> idx %2d (%s)  %s\n", label, got,
           got >= 0 ? p.ssid[got].c_str() : "none", ok ? "ok" : "FAIL");
}

int main() {
    printf("== cycling skips empty slots ==\n");
    {
        Pool p;
        p.set(0, "home", "p1");
        p.set(2, "office", "p2");
        p.set(4, "hotspot", "p3");
        p.active = 0;
        expectCycle("home -> next saved", p, 2, "office");
        expectCycle("office -> next saved", p, 4, "hotspot");
        expectCycle("hotspot wraps to home", p, 0, "home");
    }

    printf("\n== a single saved network stays put ==\n");
    {
        Pool p;
        p.set(0, "only", "x");
        p.active = 0;
        expectCycle("one network cycles to itself", p, 0, "only");
    }

    printf("\n== no networks at all ==\n");
    {
        Pool p;
        expectCycle("empty pool returns -1", p, -1, "");
    }

    printf("\n== active is stale or unset ==\n");
    {
        Pool p;
        p.set(1, "a", "x");
        p.set(3, "b", "y");
        p.active = -1;
        // -1 means start from the last slot, so slot 1 is the first found.
        expectCycle("unset active finds slot 1", p, 1, "a");
    }
    {
        Pool p;
        p.set(1, "a", "x");
        p.active = 0;  // points at an empty slot
        expectCycle("stale active skips to 1", p, 1, "a");
    }

    printf("\n== clearing the active slot ==\n");
    {
        Pool p;
        p.set(0, "home", "x");
        p.set(1, "work", "y");
        p.active = 0;
        p.set(0, "", "");  // clear slot 0
        bool ok = p.active == -1;
        if (!ok) failures++;
        printf("%-40s -> active %2d  %s\n", "clearing active resets pointer", p.active,
               ok ? "ok" : "FAIL");
    }

    printf("\n== overwriting a slot keeps the count ==\n");
    {
        Pool p;
        p.set(2, "old", "a");
        p.set(2, "new", "b");
        bool ok = p.ssid[2] == "new";
        if (!ok) failures++;
        printf("%-40s -> %s  %s\n", "slot 2 overwritten", p.ssid[2].c_str(),
               ok ? "ok" : "FAIL");
    }

    printf("\n== bounds ==\n");
    {
        Pool p;
        p.set(-1, "bad", "x");
        p.set(kMax, "bad", "x");
        bool ok = true;
        for (int i = 0; i < kMax; i++)
            if (!p.ssid[i].empty()) ok = false;
        if (!ok) failures++;
        printf("%-40s -> %s  %s\n", "out-of-range writes ignored",
               ok ? "nothing stored" : "STORED", ok ? "ok" : "FAIL");
    }

    printf("\n%s\n", failures == 0 ? "all profile pool checks passed"
                                   : "PROFILE POOL HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
