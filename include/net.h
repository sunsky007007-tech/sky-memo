#pragma once

#include <stdint.h>

void netBegin();
void netLoop();
bool netConnected();
// Strictly "associated to an AP and able to reach the internet". The setup
// portal also counts as connected, but it has no uplink, so cloud calls must
// not be attempted there.
bool netOnline();
// Idle-sleep timeout control. Implemented in main.cpp; declared here because the
// console and the web handler both adjust it.
void setIdleSleepSeconds(uint32_t seconds);
uint32_t idleSleepSeconds();

// Implemented in main.cpp and called from net.cpp on every web request, so a
// browsing session counts as device use and postpones idle sleep. Declared here
// because net.cpp links against it; it is never called by net.h's own users.
void noteUse();
// The current station address, or an empty string when there is none. Printed
// instead of WiFi.localIP() so a released lease cannot render as 0.0.0.0.
const char *netAddress();
const char *netStatus();

// Web access token. Every route requires it, either as ?t=<token> or in the cookie
// the first visit sets. Shown on the Settings screen and printed on the console, so
// the user can open the page without guessing.
const char *netAccessToken();
void netRotateToken();

// True when at least one Wi-Fi profile is stored. Used to tell "never configured"
// apart from "configured but currently out of range": the first should open the
// setup hotspot, the second should stay quiet and keep retrying.
bool netAnyProfileSaved();

// Diagnostic MAC override. "M <mac>" stores an address to run the station under,
// "M" clears it. Takes effect after a reboot: the driver only accepts the change
// before the interface is created. Used to tell "wrong password" apart from "AP is
// blocking this station", which produce the same disconnect reason.
void netSetMacOverride(const char *mac);
const char *netMacStatus();

// Scans once for a saved network and returns its slot, or -1. Costs about 1.6 s
// and no association attempt, which is why the boot path uses it instead of
// trying each slot in turn.
int netProbeKnown();

// Scans once and fills `slots` with every saved network currently in range, active
// first. Returns the count, or -1 when nothing can be tried. Use this instead of
// netProbeKnown() when a failed attempt should fall through to the next candidate.
int netProbeAll(int *slots, int maxSlots);

// Probes and tries every reachable saved network until one connects. This is the
// entry point for "get online", because a single wrong password on the first
// matching slot must not strand the device next to a working second network.
bool netConnectAny();

// The same walk as netConnectAny(), done in steps that never block. Call
// netReconnectStart() once, then netReconnectTick() from loop(): it returns 1 when
// a connection comes up, -1 when the attempt ends without one, 0 otherwise.
// netReconnectCancel() abandons the attempt; the blocking calls do that themselves.
void netReconnectStart();
int netReconnectTick();
bool netReconnectBusy();
void netReconnectCancel();

// Test aid: makes every probe report no match while leaving the stored
// credentials alone, so the "away from every known network" path can be exercised
// without wiping real settings. Survives deep sleep.
void netPretendOutOfRange(bool on);

// Same, but clears itself after `wakes` probe cycles, so the return path can be
// tested without needing to reach the device while it sleeps.
void netPretendOutOfRangeFor(int wakes);

// Connect to a saved network as if it had just come into range. Used by the
// console to rehearse the return path without a physical trip.
bool netConnectSlot(int slot);
// Starts the setup access point. It closes itself after five idle minutes, or
// shortly after a station connection succeeds, so a forgotten hotspot does not
// drain the battery or keep exposing the card to anyone nearby.
void netStartPortal();

// Stops the access point immediately and returns to station mode.
void netStopPortal();

// True while the setup access point is broadcasting.
bool netPortalOpen();

// Call from loop(): retires the AP when idle or once the station is connected.
void netPortalIdleTick();

// True once after any link state change (connected, got IP, disconnected).
// Consuming the flag lets the main loop repaint the display exactly once per
// change instead of polling the driver on every frame.
bool netTakeLinkChanged();
void netRemember(const char *text);

// Prints the active SSID, password length and stored revision, for diagnosing
// a connection that keeps failing without an obvious cause.
void netDebugInfo();

// Lists nearby access points, marking the configured one. Confirms the SSID
// spelling and range before blaming the password.
void netScan();

// Erases the stored network, re-seeds from secrets.h and reconnects. Rules out
// a corrupted NVS entry as the reason a known-good password keeps failing.
void netResetCredentials();

// True when a web client is waiting to be served. A panel refresh blocks the main
// loop during a panel refresh and handleClient() cannot run then, so pending requests are
// served first.
bool netClientWaiting();
void netServePending();
// Both hand the driver a different SSID and nothing else restores it, so the
// device would otherwise keep failing on a network it was never configured for.
void netRestoreProfile();

// Connects with the real password and with a deliberately wrong one, then
// compares the driver reason codes. Tells a wrong password apart from an AP
// that is refusing the station outright.
void netProbe();

// Prints the SSID, BSSID, channel and the AP's advertised auth mode, which is
// what decides whether WPA2/WPA3/AES mismatch is the cause.
void netShowApSecurity();

// Switches to a saved network profile at runtime. Returns false for an empty
// slot, so the caller can report it instead of silently doing nothing.
bool netUseProfile(int index);

// Moves to the next saved profile and connects. Returns its index, or -1 when
// no profile is saved. Bound to a device gesture so the network can be changed
// without a browser, which matters when no network is reachable.
int netCycleProfile();