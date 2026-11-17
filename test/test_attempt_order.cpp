// Host-side check of the boot-time network attempt order.
//
// The device tries the active network first, then the others. Getting this wrong
// means it connects to the wrong network, or never reaches the one in range and
// sits offline. The ordering and the fallback are verified here.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const int kMax = 5;
static int failures = 0;

struct Pool {
    std::string ssid[kMax];
    int active = -1;
    void set(int i, const char *s) {
        if (i >= 0 && i < kMax) ssid[i] = s ? s : "";
    }
    bool get(int i) const { return i >= 0 && i < kMax && !ssid[i].empty(); }

    // Mirrors netBegin: active first, then ascending, skipping empties.
    std::vector<int> attemptOrder() const {
        std::vector<int> order;
        if (active >= 0 && get(active)) order.push_back(active);
        for (int i = 0; i < kMax; i++) {
            if (i == active) continue;
            if (get(i)) order.push_back(i);
        }
        return order;
    }
};

static std::string orderStr(const std::vector<int> &v) {
    std::string out;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) out += ",";
        out += std::to_string(v[i]);
    }
    return out.empty() ? "(none)" : out;
}

static void expectOrder(const char *label, const Pool &p, const char *want) {
    std::string got = orderStr(p.attemptOrder());
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-42s %-12s %s\n", label, got.c_str(), ok ? "ok" : "FAIL");
    if (!ok) printf("   wanted %s\n", want);
}

int main() {
    printf("== active first, then ascending ==\n");
    {
        Pool p;
        p.set(0, "home");
        p.set(2, "office");
        p.set(4, "hotspot");
        p.active = 2;
        expectOrder("active 2 out of 0,2,4", p, "2,0,4");
    }
    {
        Pool p;
        p.set(0, "a");
        p.set(1, "b");
        p.active = 0;
        expectOrder("active already first", p, "0,1");
    }

    printf("\n== active unset falls back to ascending ==\n");
    {
        Pool p;
        p.set(1, "a");
        p.set(3, "b");
        p.active = -1;
        expectOrder("no active, slots 1 and 3", p, "1,3");
    }

    printf("\n== active pointing at an empty slot ==\n");
    {
        Pool p;
        p.set(0, "a");
        p.set(2, "c");
        p.active = 2;
        p.set(2, "");  // cleared underneath us
        expectOrder("stale active is skipped", p, "0");
    }

    printf("\n== nothing saved ==\n");
    {
        Pool p;
        expectOrder("empty pool", p, "(none)");
    }

    printf("\n== single network ==\n");
    {
        Pool p;
        p.set(3, "only");
        p.active = 3;
        expectOrder("one slot", p, "3");
    }

    printf("\n== all five saved ==\n");
    {
        Pool p;
        for (int i = 0; i < kMax; i++) p.set(i, ("net" + std::to_string(i)).c_str());
        p.active = 4;
        expectOrder("active last wraps order", p, "4,0,1,2,3");
    }

    printf("\n== every slot visited exactly once ==\n");
    {
        Pool p;
        for (int i = 0; i < kMax; i++) p.set(i, ("n" + std::to_string(i)).c_str());
        for (int a = 0; a < kMax; a++) {
            p.active = a;
            auto v = p.attemptOrder();
            bool seen[kMax] = {false};
            bool ok = v.size() == (size_t)kMax && v[0] == a;
            for (int idx : v) {
                if (idx < 0 || idx >= kMax || seen[idx]) ok = false;
                else seen[idx] = true;
            }
            if (!ok) {
                failures++;
                printf("active %d -> %s  FAIL\n", a, orderStr(v).c_str());
            }
        }
        printf("%-42s %s\n", "all five actives produce a permutation",
               failures == 0 ? "ok" : "FAIL");
    }

    printf("\n%s\n", failures == 0 ? "all attempt-order checks passed"
                                   : "ATTEMPT ORDER HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
