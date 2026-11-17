// Host-side check of battery percent mapping (UT-BAT-01).
//
// Mirrors ui.cpp: 3.30 V → 0%, 4.20 V → 100%, clamped.
#include <cstdio>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

static int batteryPercentFromMv(int mv) {
    int pct = (mv - 3300) * 100 / 900;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static int batteryBarsFromMv(int mv) {
    if (mv < 3400) return 1;
    if (mv < 3600) return 2;
    if (mv < 3850) return 3;
    return 4;
}

int main() {
    printf("-- UT-BAT-01 percent --\n");
    CHECK(batteryPercentFromMv(3300) == 0, "3.30 V -> 0%");
    CHECK(batteryPercentFromMv(3750) == 50, "3.75 V -> 50%");
    CHECK(batteryPercentFromMv(4200) == 100, "4.20 V -> 100%");
    CHECK(batteryPercentFromMv(3000) == 0, "below empty clamps to 0%");
    CHECK(batteryPercentFromMv(4400) == 100, "above full clamps to 100%");

    printf("\n-- bars (Settings icon) --\n");
    CHECK(batteryBarsFromMv(3300) == 1, "empty-ish -> 1 bar");
    CHECK(batteryBarsFromMv(3500) == 2, "mid-low -> 2 bars");
    CHECK(batteryBarsFromMv(3700) == 3, "mid -> 3 bars");
    CHECK(batteryBarsFromMv(4000) == 4, "high -> 4 bars");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
