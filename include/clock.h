#pragma once
#include <Arduino.h>

// Wall-clock date, needed because the notes pipeline has to resolve relative
// times ("tomorrow at 3", "next Friday"). Without a known today, the model
// guesses the year and produced 2024 dates.
//
// Sources, in order of preference:
//   1. SNTP once Wi-Fi is up (most reliable, includes the year)
//   2. PCF85063 RTC on I2C (keeps time across power cycles but has no year)
//   3. compile time as a last resort, so relative dates at least land near now

// Call after netBegin(). Non-blocking; returns true once a date is known.
bool clockBegin();
void clockLoop();

// True when the date came from a trustworthy source (SNTP or a set RTC).
bool clockValid();

// "2026-11-13" and "Friday". `buf` should hold at least 24 bytes.
bool clockDateIso(char *buf, size_t n);
const char *clockWeekday();

// Current local time as ISO 8601 "2026-11-13T15:04", or "" when unknown.
bool clockNowIso(char *buf, size_t n);

// Waits briefly for SNTP, then rewrites the RTC from the system clock. Used to
// repair an RTC that is holding a skewed time.
void clockForceSync();

// Clears the stored year and rewrites the RTC from SNTP. Use after the RTC has
// been left holding a skewed time by a timezone bug.
void clockResetRtc();
