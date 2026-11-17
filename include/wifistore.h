#pragma once
#include <Arduino.h>

// A small pool of saved networks, selectable from the device or the web page.
//
// Devices move between places: home, office, phone hotspot. Remembering a few
// networks means no laptop is needed to reconfigure, which matters because the
// setup portal is the only way in when there is no network at all.
static const int kMaxWifiProfiles = 5;

struct WifiProfile {
    char ssid[33];
    char pass[64];
};

// Loads the stored profiles. Call once after NVS is available.
void wifiStoreBegin();

// Reads one profile. Returns false when that slot is empty.
bool wifiGetProfile(int index, WifiProfile *out);

// Writes one profile. `index` is 0..kMaxWifiProfiles-1. Empty ssid clears it.
void wifiSetProfile(int index, const char *ssid, const char *pass);

// Index of the profile currently selected as the active network, or -1.
int wifiActiveProfile();
void wifiSetActive(int index);

// Moves the active profile to the next non-empty one and returns its index.
// Used by the device button so the user can switch networks without the web UI.
int wifiCycleActive();
