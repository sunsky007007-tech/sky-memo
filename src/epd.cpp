#include "epd.h"
#include "board.h"
#include <Arduino.h>
#include <SPI.h>
#include <string.h>

// Display driver for the Waveshare ESP32-S3-ePaper-1.54 (200x200).
//
// NOTE: the initialisation and refresh sequence below is the one this device has
// been verified with. A rewrite modelled on another open-source driver for the same
// board was tried and produced full-screen noise: that driver addresses the panel
// with an inverted Y cursor and a different data-entry mode, and mixing its
// geometry with this panel's setup scrambled the RAM addressing. Everything below
// therefore uses the controller's own OTP waveforms and never writes a LUT.

static void cmd(uint8_t c) {
    digitalWrite(PIN_EPD_DC, LOW);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.transfer(c);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void dat(uint8_t d) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.transfer(d);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void datBuf(const uint8_t *p, size_t n) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.writeBytes(p, n);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void waitBusy() {
    const uint32_t start = millis();
    const uint32_t deadline = start + 8000;
    while (digitalRead(PIN_EPD_BUSY) == HIGH && (int32_t)(deadline - millis()) > 0) {
        delay(1);
    }
    if (digitalRead(PIN_EPD_BUSY) == HIGH) {
        Serial.printf("[epd] waitBusy TIMEOUT after %lu ms\n",
                      (unsigned long)(millis() - start));
    }
}

bool epdBusy() { return digitalRead(PIN_EPD_BUSY) == HIGH; }

// ---------------------------------------------------------------- refresh modes
//
// 0x22 takes one control byte; its bits are, in the order the controller runs
// them: 0x80 clock on, 0x40 analog (the pixel voltages) on, 0x20 read the
// temperature sensor, 0x10 load a waveform, 0x08 display mode 2, 0x04 display,
// 0x02 analog off, 0x01 clock off.
//
//   0xF7 = clock+analog+temp+waveform+display mode 1+off+off   full, ~1860 ms
//   0xFC = clock+analog+temp+waveform+display mode 2+display    differential, ~460 ms
//   0x83 = clock on, analog off, clock off                      power-down only
//
// Mode 1 drives every pixel through black and white before settling, which is
// the visible flashing. Mode 2 drives only the pixels where RAM 0x24 (the new
// image) differs from RAM 0x26 (what the controller believes is on the glass):
// no flash, and a quarter of the time.
//
// Both values are the ones GxEPD2 uses for this exact panel (GxEPD2_154_D67:
// _Update_Full sends 0xF7, _Update_Part sends 0xFC). Its init sequence is
// byte-for-byte what epdBegin() below does -- 0x01=C7 00 00, 0x11=03,
// 0x44=00 18, 0x45=00 00 C7 00, 0x3C=05, 0x18=80 -- so the addressing here is the
// one those built-in waveforms were made for.

// True while the panel's drive voltages are up. 0xFC leaves them on (it has no
// "analog off" bit), which makes back-to-back updates quick but must not be left
// that way: a panel held at drive voltage for minutes is what the vendor warns
// damages the film. epdIdle() takes them down shortly after the last update.
static bool analogOn = false;
static uint32_t lastRefreshAt = 0;

static void refreshFull() {
    cmd(0x22);
    dat(0xF7);
    cmd(0x20);
    waitBusy();
    analogOn = false;       // 0xF7 ends with analog off, clock off
    lastRefreshAt = millis();
}

static void refreshPartial() {
    cmd(0x22);
    dat(0xFC);
    cmd(0x20);
    waitBusy();
    analogOn = true;
    lastRefreshAt = millis();
}

static void powerOffAnalog() {
    if (!analogOn) return;
    cmd(0x22);
    dat(0x83);
    cmd(0x20);
    waitBusy();
    analogOn = false;
}

// ------------------------------------------------------------------- state
//
// The frame that is physically on the glass, and whether we know it.
//
// Kept in RTC memory so it survives deep sleep. E-paper holds its image with no
// power, so after a key wake the glass still shows exactly this frame; with it,
// epdBegin() can reload the controller's two planes and carry on with
// differential updates, instead of opening every wake with a 1.86 s flashing
// full refresh of a page that is already on screen. The bootloader re-initialises
// RTC data on any reset other than a deep-sleep wake, so a cold boot, a crash or
// a reflash starts with lastFrameValid == false and takes the full path.
RTC_DATA_ATTR static uint8_t lastFrame[EPD_BYTES];
RTC_DATA_ATTR static bool lastFrameValid = false;

// Differential updates since the last full one. Mode 2 does not fully settle the
// pigment, so residue ("ghosting") builds up and has to be driven out now and
// then. Also kept across sleep, for the same reason as the frame.
RTC_DATA_ATTR static uint16_t partialsSinceFull = 0;

// True once RAM 0x26 in the controller matches lastFrame. Lost whenever the
// controller is reset or loses power; epdBegin() restores it when it can.
static bool baselineValid = false;

// Residue policy.
//
// A full refresh is the only thing that clears ghosting, and it is also the
// thing that flashes and takes 1.86 s. So it is never done as part of answering
// a key press: once kFullEvery differential updates have accumulated, epdIdle()
// runs the cleaning refresh after the panel has been left alone for
// kCleanQuietMs -- the user is reading at that point, not waiting. kFullHard is
// only a backstop for a screen that repaints continuously and never goes quiet.
// Full refresh flashes (goes briefly darker, then redraws). Keep it rare —
// settle passes already firm up most residue without that blink. Users notice
// the flash as "背景突然变暗再刷一次" when this fires too often after reading.
static const int kFullEvery = 40;
static const int kFullHard = 90;
static const uint32_t kCleanQuietMs = 4000;
// Below this many updates the residue is not worth a flash before sleeping.
static const int kCleanBeforeSleep = 6;
// How long the drive voltages stay up after an update, so a burst of key
// presses does not pay the power-up each time.
static const uint32_t kAnalogHoldMs = 700;

// Settling: the second push.
//
// A differential update pushes each changed pixel once, and once is not quite
// enough: a pixel going from black to white stops a little short, which is the
// faint copy of the previous screen that stays behind. The cure that does not
// flash is to push again in the same direction. Mode 2 drives a pixel when RAM
// 0x26 disagrees with RAM 0x24, so writing the INVERSE of the picture into 0x26
// makes every pixel look changed and the controller drives all of them toward
// the value they are meant to have -- whites whiter, blacks blacker, nothing
// passing through the opposite colour. Same 460 ms as any other mode 2 update.
//
// The second push must never sit between a key press and its result, so it is
// taken in whichever of two ways costs the user nothing:
//
//   the next update   If the picture changes again while a push is owed, that
//                     update is done all-pixels: it draws the new frame and
//                     firms up what the previous one left, in the one refresh
//                     the key press was going to cost anyway.
//   when left alone   If nothing else happens, epdIdle() runs a pass by itself
//                     once the panel has been quiet for kSettleQuietMs (longer
//                     for a change of a few bytes, such as a list cursor).
//
// The quiet time matters because a pass cannot be interrupted. With single taps
// already waiting out the double-tap window before they draw, a short quiet is
// enough: the user is either reading the new page or about to press again after
// the window, and a pass started earlier was what made presses feel dead.
//
// Large page changes get the second push immediately after the draw that put
// them up. Leaving that residue for a second is what reads as "花屏".
//
// Important: the second push must only re-drive the bytes that actually
// changed. The first version inverted the whole frame into 0x26, which made
// every pixel look dirty and the entire background briefly darken -- that was
// the "突然变暗再刷一次" users saw on almost every page flip. settleMask marks
// the owed bytes; untouched background stays out of the pass.
//
// settleDebt is how many bytes still owe that second push.
static int settleDebt = 0;
static const int kSettleBigBytes = 200;
static const uint32_t kSettleQuietMs = 500;
static const uint32_t kSettleQuietSmallMs = 900;
static uint8_t invertedFrame[EPD_BYTES];
static uint8_t settleMask[EPD_BYTES];  // 1 = this byte still owes a second push

static int changedBytes(const uint8_t *a, const uint8_t *b) {
    int changed = 0;
    for (int i = 0; i < EPD_BYTES; i++) {
        if (a[i] != b[i]) changed++;
    }
    return changed;
}

// Build a 0x26 plane that forces a re-drive only on settleMask bytes (and, when
// drawing a new frame, leaves normal differential for bytes that changed now).
static void fillSettleBaseline(const uint8_t *target, const uint8_t *prev) {
    for (int i = 0; i < EPD_BYTES; i++) {
        if (settleMask[i] && target[i] == prev[i]) invertedFrame[i] = (uint8_t)~target[i];
        else invertedFrame[i] = prev[i];
    }
}

// Bytes per scanline: 200 px at 1 bpp.
static const int kRowBytes = EPD_W / 8;

// Restricts subsequent RAM writes to rows [y0, y1], full width.
static void setWindow(int y0, int y1) {
    cmd(0x44);
    dat(0x00);
    dat(kRowBytes - 1);
    cmd(0x45);
    dat(y0 & 0xFF);
    dat((y0 >> 8) & 0xFF);
    dat(y1 & 0xFF);
    dat((y1 >> 8) & 0xFF);
}

// Writes a row band into one of the two image planes.
static void writeBand(uint8_t plane, const uint8_t *mono, int y0, int y1) {
    cmd(0x4E);
    dat(0x00);
    cmd(0x4F);
    dat(y0 & 0xFF);
    dat((y0 >> 8) & 0xFF);
    cmd(plane);
    const uint8_t *p = mono + (size_t)y0 * kRowBytes;
    datBuf(p, (size_t)(y1 - y0 + 1) * kRowBytes);
}

void epdBegin() {
    pinMode(PIN_EPD_PWR, OUTPUT);
    digitalWrite(PIN_EPD_PWR, LOW);
    // The rail is cut before every sleep, so the controller starts cold.
    delay(120);
    pinMode(PIN_EPD_CS, OUTPUT);
    pinMode(PIN_EPD_DC, OUTPUT);
    pinMode(PIN_EPD_RST, OUTPUT);
    pinMode(PIN_EPD_BUSY, INPUT);
    digitalWrite(PIN_EPD_CS, HIGH);
    SPI.begin(PIN_EPD_SCK, -1, PIN_EPD_MOSI, PIN_EPD_CS);
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));

    digitalWrite(PIN_EPD_RST, LOW);
    delay(10);
    digitalWrite(PIN_EPD_RST, HIGH);
    delay(10);
    waitBusy();

    cmd(0x12);          // soft reset
    delay(10);
    waitBusy();

    cmd(0x01);          // driver output control
    dat(0xC7);
    dat(0x00);
    dat(0x00);

    cmd(0x11);          // data entry mode
    dat(0x03);

    cmd(0x44);
    dat(0x00);
    dat(0x18);
    cmd(0x45);
    dat(0x00);
    dat(0x00);
    dat(0xC7);
    dat(0x00);

    cmd(0x3C);          // border waveform
    dat(0x05);
    cmd(0x18);          // temperature sensor
    dat(0x80);
    waitBusy();

    analogOn = false;
    lastRefreshAt = millis();

    // The reset above cleared both planes. If the frame on the glass is known
    // (deep-sleep wake), load it back into both so the controller agrees with the
    // glass again and the next update can be differential. Otherwise the first
    // update has to be a full one.
    if (lastFrameValid) {
        setWindow(0, EPD_H - 1);
        writeBand(0x26, lastFrame, 0, EPD_H - 1);
        writeBand(0x24, lastFrame, 0, EPD_H - 1);
        baselineValid = true;
    } else {
        baselineValid = false;
        partialsSinceFull = 0;
    }

    Serial.printf("[epd] init done, busy=%d, baseline %s\n", digitalRead(PIN_EPD_BUSY),
                  baselineValid ? "restored from sleep" : "unknown");
}

void epdForceFull(const uint8_t *mono) {
    const uint32_t t0 = millis();
    setWindow(0, EPD_H - 1);
    writeBand(0x24, mono, 0, EPD_H - 1);
    refreshFull();
    // Seed the "old" plane: it is now what the glass shows.
    writeBand(0x26, mono, 0, EPD_H - 1);
    if (mono != lastFrame) memcpy(lastFrame, mono, EPD_BYTES);
    lastFrameValid = true;
    baselineValid = true;
    partialsSinceFull = 0;
    settleDebt = 0;
    memset(settleMask, 0, EPD_BYTES);
    Serial.printf("[epd] full %lu ms, busy=%d\n", (unsigned long)(millis() - t0),
                  digitalRead(PIN_EPD_BUSY));
}

// Re-drives only the bytes marked in settleMask toward the frame already
// showing. Untouched background is left alone, so the pass does not darken the
// whole panel.
static void settleNow() {
    if (settleDebt <= 0) return;
    const uint32_t t0 = millis();
    fillSettleBaseline(lastFrame, lastFrame);
    setWindow(0, EPD_H - 1);
    writeBand(0x26, invertedFrame, 0, EPD_H - 1);
    writeBand(0x24, lastFrame, 0, EPD_H - 1);
    refreshPartial();
    writeBand(0x26, lastFrame, 0, EPD_H - 1);
    Serial.printf("[epd] settle %lu ms (%dB firmed, selective), busy=%d\n",
                  (unsigned long)(millis() - t0), settleDebt, digitalRead(PIN_EPD_BUSY));
    settleDebt = 0;
    memset(settleMask, 0, EPD_BYTES);
}

void epdSettle() {
    if (settleDebt > 0 && baselineValid && lastFrameValid) settleNow();
}

// The one entry point for putting a frame on the panel.
//
// Differential whenever the controller's baseline is known, which is always
// except for the very first frame after a cold boot. That includes page
// switches: mode 2 takes the same ~460 ms however many pixels it drives, and it
// does not flash. The two-plane protocol is the only rule -- after each update
// RAM 0x26 is rewritten with the frame just shown, so the next difference is
// taken against what is really on the glass.
void epdShow(const uint8_t *mono) {
    if (!baselineValid || !lastFrameValid) {
        epdForceFull(mono);
        return;
    }
    if (partialsSinceFull >= kFullHard) {
        Serial.println("[epd] residue backstop reached, full refresh");
        epdForceFull(mono);
        return;
    }

    // Nothing differs from what is already on the glass. Callers repaint without
    // knowing whether anything moved -- a network event that resolved to the same
    // address, a wake that restored the page already showing -- and driving the
    // panel for those costs time and residue for no visible change.
    const int changed = changedBytes(mono, lastFrame);
    if (changed == 0) {
        Serial.println("[epd] skipped, frame unchanged");
        return;
    }

    // A second push is still owed on settleMask: fold it into this refresh by
    // forcing only those unchanged-but-owed bytes to look dirty. New changes
    // already differ from lastFrame in 0x26 and drive themselves.
    const bool foldSettle = settleDebt > 0;

    const uint32_t t0 = millis();
    setWindow(0, EPD_H - 1);
    if (foldSettle) {
        fillSettleBaseline(mono, lastFrame);
        writeBand(0x26, invertedFrame, 0, EPD_H - 1);
    }
    writeBand(0x24, mono, 0, EPD_H - 1);   // the new image
    refreshPartial();                       // mode 2: drive what differs from 0x26
    writeBand(0x26, mono, 0, EPD_H - 1);   // it is now what the glass shows

    // Mark this update's dirty bytes as owing a second push (replaces prior debt).
    for (int i = 0; i < EPD_BYTES; i++) settleMask[i] = (mono[i] != lastFrame[i]) ? 1 : 0;
    memcpy(lastFrame, mono, EPD_BYTES);
    partialsSinceFull++;
    settleDebt = changed;
    Serial.printf("[epd] partial %lu ms, %dB changed%s, %d since full, busy=%d\n",
                  (unsigned long)(millis() - t0), changed, foldSettle ? " + settle" : "",
                  (int)partialsSinceFull, digitalRead(PIN_EPD_BUSY));

    // Page-scale changes: selective second push now (background untouched).
    if (changed >= kSettleBigBytes) settleNow();
}

// Housekeeping, called from loop() whenever no key is waiting.
void epdIdle() {
    const uint32_t quiet = millis() - lastRefreshAt;
    const bool known = baselineValid && lastFrameValid;

    if (known && partialsSinceFull >= kFullEvery) {
        // A full refresh is due, and it cleans far more thoroughly than a
        // settling pass would, so there is no point in doing both.
        if (quiet >= kCleanQuietMs) {
            Serial.printf("[epd] cleaning residue after %d partials\n", (int)partialsSinceFull);
            epdForceFull(lastFrame);
            return;
        }
    } else if (known && settleDebt > 0) {
        const uint32_t wait = settleDebt >= kSettleBigBytes ? kSettleQuietMs : kSettleQuietSmallMs;
        if (quiet >= wait) settleNow();
        // Either way the voltages stay up until the pass has run: taking them
        // down and bringing them back costs more than leaving them for a second.
        return;
    }
    if (analogOn && quiet >= kAnalogHoldMs) {
        const uint32_t t0 = millis();
        powerOffAnalog();
        Serial.printf("[epd] analog off %lu ms\n", (unsigned long)(millis() - t0));
    }
}

// Called just before the device sleeps on its own. Nobody is pressing keys at
// that point, so it is the free moment to leave a clean image on the glass for
// however long the sleep lasts.
void epdCleanForSleep() {
    if (!baselineValid || !lastFrameValid) return;
    if (partialsSinceFull >= kCleanBeforeSleep) {
        Serial.printf("[epd] cleaning residue before sleep (%d partials)\n",
                      (int)partialsSinceFull);
        epdForceFull(lastFrame);
    } else {
        epdSettle();
    }
}

const uint8_t *epdLastFrame() { return lastFrameValid ? lastFrame : nullptr; }

void epdHibernate() {
    powerOffAnalog();
    cmd(0x10);
    dat(0x01);
    // The controller stops answering until the next hardware reset, so its planes
    // are out of reach. lastFrame is still what the glass shows.
    baselineValid = false;
    settleDebt = 0;
}

// Cuts the panel's rail. The image survives because e-paper is bistable, and
// lastFrame keeps describing it, so the next epdBegin() can pick up from there.
void epdPowerOff() {
    powerOffAnalog();
    SPI.endTransaction();
    pinMode(PIN_EPD_CS, INPUT);
    pinMode(PIN_EPD_DC, INPUT);
    pinMode(PIN_EPD_RST, INPUT);
    pinMode(PIN_EPD_PWR, OUTPUT);
    digitalWrite(PIN_EPD_PWR, HIGH);   // active low: HIGH disables the rail
    analogOn = false;
    baselineValid = false;
    settleDebt = 0;
}
