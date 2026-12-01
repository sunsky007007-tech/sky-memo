#pragma once
#include <stddef.h>

// One RRULE string from the filing schema. Hour/minute stay out of the
// recurrence buffers: -1 means the rule has no clock (all-day).
struct RruleParsed {
    bool ok;
    char freq[12];
    char byDay[40];      // "MO,WE" or ordinals kept, e.g. "3WE,-1FR"
    char monthdays[32];  // "1,15" or "-1"
    char until[11];
    int month;
    int monthday;
    int hour;
    int minute;
    int count;     // 0 when the rule has no COUNT
    int interval;  // 1 when the rule has no INTERVAL
    int bysetpos;  // 0 when the rule has no BYSETPOS
};

bool rruleDateToIso10(const char *token, char *out, size_t n);
bool rruleParseOne(const char *rrule, RruleParsed *out);
