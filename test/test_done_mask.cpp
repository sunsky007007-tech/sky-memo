// Host-side check of the action completion bitmask.
//
// Ticking an action persists a bitmask in <base>.done. Getting the bit indexing
// wrong would tick the wrong row, and a bad mask write could lose the state
// across a reboot, so the arithmetic is verified here.
#include <cstdint>
#include <cstdio>
#include <cstdlib>

static int failures = 0;

// Mirrors store.cpp: bit i corresponds to action index i.
static uint16_t toggleBit(uint16_t mask, int index) {
    if (index < 0 || index > 15) return mask;
    return (uint16_t)(mask ^ (uint16_t)(1u << index));
}

static bool isDone(uint16_t mask, int index) {
    if (index < 0 || index > 15) return false;
    return (mask >> index) & 1;
}

static void expectToggle(int start, int index, uint16_t wantMask) {
    uint16_t got = toggleBit((uint16_t)start, index);
    bool ok = got == wantMask;
    if (!ok) failures++;
    printf("mask %5u toggle[%d] -> %5u (want %5u)  %s\n", start, index, got, wantMask,
           ok ? "ok" : "FAIL");
}

static void expectDone(uint16_t mask, int index, bool want) {
    bool got = isDone(mask, index);
    bool ok = got == want;
    if (!ok) failures++;
    printf("mask %5u bit[%d] = %-5s (want %-5s)  %s\n", mask, index,
           got ? "true" : "false", want ? "true" : "false", ok ? "ok" : "FAIL");
}

int main() {
    printf("== toggling ==\n");
    expectToggle(0, 0, 1);
    expectToggle(0, 1, 2);
    expectToggle(0, 2, 4);
    expectToggle(1, 0, 0);        // untick
    expectToggle(2, 1, 0);        // untick a different bit
    expectToggle(3, 2, 7);        // add a third
    expectToggle(7, 1, 5);        // untick the middle one, others stay

    printf("\n== independence ==\n");
    // Ticking 3 must not disturb 0 or 1.
    uint16_t m = 0;
    m = toggleBit(m, 0);
    m = toggleBit(m, 1);
    m = toggleBit(m, 3);
    printf("after ticking 0,1,3 mask = %u\n", m);
    for (int i = 0; i < 4; i++) expectDone(m, i, i == 0 || i == 1 || i == 3);

    printf("\n== out of range is a no-op ==\n");
    expectToggle(0, -1, 0);
    expectToggle(0, 16, 0);
    expectDone(0xFFFF, 16, false);

    printf("\n== round trip through text ==\n");
    // The mask is stored as a decimal string; parsing it back must be exact.
    uint16_t vals[] = {0, 1, 15, 256, 4095, 65535};
    for (uint16_t v : vals) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%u", (unsigned)v);
        uint16_t back = (uint16_t)atoi(buf);
        bool ok = back == v;
        if (!ok) failures++;
        printf("store %5u as \"%-5s\" -> %5u  %s\n", v, buf, back, ok ? "ok" : "FAIL");
    }

    printf("\n%s\n", failures == 0 ? "all completion checks passed" : "COMPLETION HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}
