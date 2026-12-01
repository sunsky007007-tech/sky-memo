#include "clock.h"
#include "board.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Wire.h>
#include <stdlib.h>
#include <time.h>

// PCF85063 register map (I2C 0x51). Seconds/mins/hours, then day-of-month.
static const uint8_t kRtcAddr = 0x51;

static bool haveDate = false;
static bool haveYear = false;      // RTC alone cannot supply the year
static bool sntpStarted = false;
static int rtcYear = 0;            // learned from SNTP while the RTC was live
static Preferences prefs;

static int bcdDecode(uint8_t v) { return (v & 0x0F) + ((v >> 4) & 0x0F) * 10; }
static uint8_t bcdEncode(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
static void writeRtcFromSystem();

// Snapshot of whatever time source is currently authoritative.
static bool localTm(struct tm *out) {
    time_t now = time(nullptr);
    // Anything before 2024 means SNTP has not landed yet.
    if (now < 1704067200) return false;
    localtime_r(&now, out);
    return true;
}

static bool readRtc(struct tm *out) {
    Wire.beginTransmission(kRtcAddr);
    Wire.write(0x04);  // start at SECONDS
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((uint8_t)kRtcAddr, (uint8_t)7) != 7) return false;

    uint8_t sec = Wire.read();
    uint8_t min = Wire.read();
    uint8_t hour = Wire.read();
    uint8_t mday = Wire.read();
    uint8_t wday = Wire.read();
    uint8_t mon = Wire.read();
    uint8_t year = Wire.read();

    if (sec & 0x80) return false;  // oscillator stopped, time is unreliable

    memset(out, 0, sizeof(*out));
    out->tm_sec = bcdDecode(sec & 0x7F);
    out->tm_min = bcdDecode(min & 0x7F);
    out->tm_hour = bcdDecode(hour & 0x3F);
    out->tm_mday = bcdDecode(mday & 0x3F);
    out->tm_wday = wday & 0x07;
    out->tm_mon = bcdDecode(mon & 0x1F) - 1;
    out->tm_year = bcdDecode(year) + 100;  // RTC stores years since 2000

    if (out->tm_mon < 0 || out->tm_mon > 11) return false;
    if (out->tm_mday < 1 || out->tm_mday > 31) return false;
    return true;
}

static void writeRtcFromSystem() {
    struct tm t;
    if (!localTm(&t)) return;
    Wire.beginTransmission(kRtcAddr);
    Wire.write(0x04);
    Wire.write(bcdEncode(t.tm_sec));
    Wire.write(bcdEncode(t.tm_min));
    Wire.write(bcdEncode(t.tm_hour));
    Wire.write(bcdEncode(t.tm_mday));
    Wire.write((uint8_t)t.tm_wday);
    Wire.write(bcdEncode(t.tm_mon + 1));
    Wire.write(bcdEncode((t.tm_year + 1900) % 100));
    Wire.endTransmission();

    prefs.begin("fieldnote", false);
    prefs.putInt("rtcYear", t.tm_year + 1900);
    prefs.end();
    rtcYear = t.tm_year + 1900;
}

bool clockBegin() {
    prefs.begin("fieldnote", false);
    rtcYear = prefs.getInt("rtcYear", 0);
    prefs.end();

    // The timezone must be set before any mktime/localtime call, otherwise the
    // offset is applied inconsistently.
    //
    // POSIX TZ strings are inverted from the usual sign: "CST-8" means UTC+8.
    // Getting this backwards silently shifts the clock by 16 hours (first 8 the
    // wrong way via mktime, then 8 again on read), so it is spelled out here.
    setenv("TZ", "CST-8", 1);
    tzset();

    struct tm rtc;
    if (readRtc(&rtc) && rtc.tm_year > 120) {
        haveDate = true;
        haveYear = true;
        // mktime interprets the fields as LOCAL time, which is what the RTC
        // holds. Calling settimeofday with that value is correct only because
        // TZ is already set: without it mktime assumed UTC and the clock came
        // out 8 hours fast, which pushed the date to the next day.
        struct tm copy = rtc;
        copy.tm_isdst = -1;
        time_t t = mktime(&copy);
        if (t > 1704067200) {
            struct timeval tv = {t, 0};
            settimeofday(&tv, nullptr);
        }
    }

    // SNTP needs a network; start it lazily and do not block.
    // configTzTime (not configTime) is required here: configTime internally
    // calls setenv("TZ", "UTC0"), which silently discarded the CST-8 set above
    // and made localtime return UTC, i.e. 8 hours behind wall clock.
    if (WiFi.status() == WL_CONNECTED && !sntpStarted) {
        configTzTime("CST-8", "ntp.aliyun.com", "pool.ntp.org", "time.cloudflare.com");
        sntpStarted = true;
    }
    return haveDate;
}

void clockLoop() {
    // Once connected, try SNTP. It also lets us write the year back into the
    // RTC so the next cold boot starts with a correct date.
    if (!sntpStarted && WiFi.status() == WL_CONNECTED) {
        // configTzTime rather than configTime, for the reason noted in clockBegin.
        configTzTime("CST-8", "ntp.aliyun.com", "pool.ntp.org", "time.cloudflare.com");
        sntpStarted = true;
    }
    struct tm t;
    if (!localTm(&t)) return;
    haveDate = true;
    haveYear = true;
    if (!sntpStarted) return;

    // clockBegin() seeds the system clock from the RTC, so "was the date
    // valid?" is already true on every RTC-backed cold boot and the old
    // `if (!wasValid)` branch never ran: an SNTP correction was never written
    // back and the RTC drift survived every reboot. Instead compare the two
    // clocks directly -- once SNTP lands they diverge, and writing the system
    // time into the RTC brings them back together (so this runs at most once
    // per correction, plus once a day as the RTC drifts).
    static uint32_t lastCheck = 0;
    const uint32_t now = millis();
    if (lastCheck && (uint32_t)(now - lastCheck) < 60000) return;
    lastCheck = now;

    struct tm rtc;
    if (!readRtc(&rtc)) return;
    struct tm sys = t;
    sys.tm_isdst = -1;
    struct tm rtcCopy = rtc;
    rtcCopy.tm_isdst = -1;
    const long drift = (long)(mktime(&sys) - mktime(&rtcCopy));
    if (drift > 2 || drift < -2) {
        writeRtcFromSystem();
        Serial.printf("[clock] rtc updated from sntp (drift %ld s)\n", drift);
    }
}

bool clockValid() { return haveDate && haveYear; }

bool clockDateIso(char *buf, size_t n) {
    struct tm t;
    if (!localTm(&t)) {
        // Without a trustworthy year, "1970-xx-xx" silently mis-maps "today"
        // against every note. Callers treat an empty buffer as unavailable, so
        // leave it empty rather than inventing a date.
        if (!rtcYear) return false;
        struct tm rtc;
        if (!readRtc(&rtc)) return false;
        snprintf(buf, n, "%04d-%02d-%02d", rtcYear, rtc.tm_mon + 1, rtc.tm_mday);
        return true;
    }
    snprintf(buf, n, "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    return true;
}

const char *clockWeekday() {
    static const char *names[] = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                  "Thursday", "Friday", "Saturday"};
    struct tm t;
    if (!localTm(&t)) return "unknown";
    return names[t.tm_wday % 7];
}

bool clockNowIso(char *buf, size_t n) {
    struct tm t;
    if (!localTm(&t)) {
        // A note recorded before SNTP lands used to get "created":"", which
        // broke relative-date parsing. The year from the last successful sync
        // plus the RTC's month/day is a usable timestamp in the meantime.
        if (!rtcYear) return false;
        struct tm rtc;
        if (!readRtc(&rtc)) return false;
        snprintf(buf, n, "%04d-%02d-%02dT%02d:%02d", rtcYear, rtc.tm_mon + 1,
                 rtc.tm_mday, rtc.tm_hour, rtc.tm_min);
        return true;
    }
    snprintf(buf, n, "%04d-%02d-%02dT%02d:%02d", t.tm_year + 1900, t.tm_mon + 1,
             t.tm_mday, t.tm_hour, t.tm_min);
    return true;
}

void clockForceSync() {
    // Give SNTP a few seconds to land. If it does not, we cannot invent the
    // time, so leave the RTC alone rather than writing a guessed value.
    for (int i = 0; i < 40; i++) {
        struct tm t;
        if (localTm(&t)) break;
        delay(250);
    }
    struct tm t;
    if (!localTm(&t)) {
        Serial.println("no time source, rtc left as is");
        return;
    }
    writeRtcFromSystem();
    Serial.println("rtc rewritten from system clock");
}

void clockResetRtc() {
    // Clear the stored year so the next boot cannot trust the RTC, then rewrite
    // it from SNTP. Needed after a timezone bug put a skewed time in the chip.
    prefs.begin("fieldnote", false);
    prefs.remove("rtcYear");
    prefs.end();
    rtcYear = 0;
    for (int i = 0; i < 40; i++) {
        struct tm t;
        if (localTm(&t)) break;
        delay(250);
    }
    struct tm t;
    if (!localTm(&t)) {
        Serial.println("cannot reset rtc: no time source");
        return;
    }
    writeRtcFromSystem();
    char iso[24] = "";
    clockNowIso(iso, sizeof(iso));
    Serial.printf("rtc reset to %s\n", iso);
}
