#include "wifistore.h"

#include <Preferences.h>
#include <cstring>

// Keys are short because NVS has a 15-character limit on key names:
// "w0s"/"w0p" for slot 0's ssid/password, and so on.
static Preferences prefs;

void wifiStoreBegin() { prefs.begin("fieldnote", false); }

static void keyFor(int index, const char *kind, char *out, size_t n) {
    snprintf(out, n, "w%d%s", index, kind);
}

bool wifiGetProfile(int index, WifiProfile *out) {
    if (!out || index < 0 || index >= kMaxWifiProfiles) return false;
    char ks[8], kp[8];
    keyFor(index, "s", ks, sizeof(ks));
    keyFor(index, "p", kp, sizeof(kp));

    String ssid = prefs.getString(ks, "");
    if (!ssid.length()) return false;
    strncpy(out->ssid, ssid.c_str(), sizeof(out->ssid) - 1);
    out->ssid[sizeof(out->ssid) - 1] = 0;
    String pass = prefs.getString(kp, "");
    strncpy(out->pass, pass.c_str(), sizeof(out->pass) - 1);
    out->pass[sizeof(out->pass) - 1] = 0;
    return true;
}

void wifiSetProfile(int index, const char *ssid, const char *pass) {
    if (index < 0 || index >= kMaxWifiProfiles) return;
    char ks[8], kp[8];
    keyFor(index, "s", ks, sizeof(ks));
    keyFor(index, "p", kp, sizeof(kp));
    if (!ssid || !ssid[0]) {
        // Clearing the slot also drops any active pointer to it.
        prefs.remove(ks);
        prefs.remove(kp);
        if (wifiActiveProfile() == index) wifiSetActive(-1);
        return;
    }
    prefs.putString(ks, ssid);
    prefs.putString(kp, pass ? pass : "");
}

int wifiActiveProfile() {
    int v = prefs.getInt("wActive", -1);
    return (v >= 0 && v < kMaxWifiProfiles) ? v : -1;
}

void wifiSetActive(int index) {
    if (index < -1 || index >= kMaxWifiProfiles) return;
    prefs.putInt("wActive", index);
}

int wifiCycleActive() {
    int cur = wifiActiveProfile();
    // Walk the remaining slots once, so a single pass finds the next non-empty.
    for (int step = 1; step <= kMaxWifiProfiles; step++) {
        int idx = ((cur + step) % kMaxWifiProfiles + kMaxWifiProfiles) % kMaxWifiProfiles;
        WifiProfile p;
        if (wifiGetProfile(idx, &p)) {
            wifiSetActive(idx);
            return idx;
        }
    }
    return -1;
}
