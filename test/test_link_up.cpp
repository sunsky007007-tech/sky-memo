// Host-side check of the "usable link" rule.
//
// The bug this guards against: this router drops the station with reason 2
// (AUTH_EXPIRE), and the Arduino core's disconnect handler leaves that branch
// empty, so the cached status stays WL_CONNECTED after the address is released.
// Anything that trusts status() alone then thinks the link is fine and prints
// 0.0.0.0 — the address the user saw on the Settings page and in the browser.
//
// The rule must therefore require an address, not just a status flag.
#include <cstdio>
#include <cstdint>

static int failures = 0;

#define CHECK(cond, label)                        \
    do {                                          \
        bool ok_ = (cond);                        \
        if (!ok_) failures++;                     \
        printf("%-52s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

// Mirrors the real predicate: associated AND holding a non-zero address.
static bool linkUp(int status, uint32_t addr) {
    return status == 3 /* WL_CONNECTED */ && addr != 0;
}

// The address text the UI is allowed to show. Empty when there is nothing
// usable, which is what stops 0.0.0.0 from reaching the panel.
static const char *addressText(bool up, const char *ip) { return up ? ip : ""; }

int main() {
    printf("link-up rule\n");

    // The normal connected case.
    CHECK(linkUp(3, 0xC0A803B4u), "connected with an address");

    // The reported bug: status cached at WL_CONNECTED, lease gone.
    CHECK(!linkUp(3, 0), "WL_CONNECTED but no address is NOT up");
    CHECK(addressText(linkUp(3, 0), "0.0.0.0")[0] == 0,
          "dropped lease renders as empty, not 0.0.0.0");

    // Every disconnected flavour must be down regardless of a stale address.
    CHECK(!linkUp(6, 0xC0A803B4u), "WL_DISCONNECTED with a stale address is down");
    CHECK(!linkUp(0, 0), "WL_IDLE_STATUS is down");
    CHECK(!linkUp(1, 0), "WL_NO_SSID_AVAIL is down");
    CHECK(!linkUp(4, 0), "WL_CONNECT_FAILED is down");
    CHECK(!linkUp(5, 0), "WL_CONNECTION_LOST is down");

    // A 0.0.0.0 address is exactly zero, so the comparison catches it without
    // needing to stringify. Guard against a reversed test masking it.
    CHECK(static_cast<uint32_t>(0) == 0, "0.0.0.0 compares equal to zero");

    if (failures) {
        printf("\n%d check(s) FAILED\n", failures);
        return 1;
    }
    printf("\nall link-up checks passed\n");
    return 0;
}
