#pragma once
#include <Arduino.h>

// Line-oriented serial console for inspecting and clearing the card without
// reflashing. Commands are single letters plus Enter:
//
//   l  list files in /fieldnote with sizes
//   a  delete audio (.wav) and the memo entries that reference them
//   s  delete sidecars (.txt / .json / .asr.json)
//   x  delete both audio and sidecars
//   d  report free space
void consoleBegin();
void consoleLoop();

// Toggled by the console 'h' command. Declared here because console.cpp flips it
// and main.cpp reads it.
extern bool gLoopHeartbeat;

// Implemented in main.cpp. Repaints the current page; used by the console so the
// UI can be checked without pressing keys.
void repaintNow();

// Implemented in main.cpp. Runs the ASK flow exactly as a double tap does, so the
// feature can be exercised over serial when the physical gesture is awkward to
// perform -- for example with the board on a bench and a probe on the panel.
void askFromConsole();

// Week question, the PWR double-tap path.
void askWeekFromConsole();

// Implemented in main.cpp. Presses keys by pulling the key pins low, so the UI can
// be driven from a host exactly as a finger would drive it. `seq` is a string of
// b (BOOT tap), p (PWR tap), B (BOOT hold) and "," (pause).
void simulateKeys(const char *seq);

// Prints one "[state] ..." line: page, cursor positions, last boot time.
void printUiState();

// Implemented in main.cpp. Prints the on-device event record: every key press with
// its press-to-screen time, every long pass of the main loop, every sleep, power
// off and boot. Kept in RTC memory, so it is still there after a sleep or a crash.
void diagDump();

// Sleeps now and wakes on a 3 s timer as if `key` ('b' or 'p') had been pressed;
// any other value wakes without a key. For testing the wake path unattended.
void testSleepWake(char key);
