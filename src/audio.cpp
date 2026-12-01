#include "audio.h"
#include "board.h"
#include "config.h"
#include <Arduino.h>
#include <ESP_I2S.h>
#include <SD_MMC.h>
#include <Wire.h>
#include <cstring>
#include <esp_heap_caps.h>

static I2SClass i2s;
static bool ready = false;

static void esWrite(uint8_t reg, uint8_t val) {
    Wire.beginTransmission(ES8311_ADDR);
    Wire.write(reg);
    Wire.write(val);
    Wire.endTransmission();
}

bool audioReady() { return ready; }

void audioBeep() {
    if (!ready) return;
    const int rate = 16000;
    const int ms = 90;
    const int n = rate * ms / 1000;
    static int16_t mono[1440];
    const int period = rate / 988;
    const int edge = 160;
    for (int i = 0; i < n; i++) {
        int16_t s = ((i % period) < period / 2) ? 7000 : -7000;
        if (i < edge) s = (int16_t)((int32_t)s * i / edge);
        if (i > n - edge) s = (int16_t)((int32_t)s * (n - i) / edge);
        mono[i] = s;
    }
    digitalWrite(PIN_PA, HIGH);
    delay(12);
    for (int i = 0; i < n;) {
        int16_t frame[64];
        int k = 0;
        while (k < 32 && i < n) {
            frame[k * 2] = mono[i];
            frame[k * 2 + 1] = mono[i];
            i++;
            k++;
        }
        i2s.write((uint8_t *)frame, (size_t)k * 4);
    }
    delay(ms + 30);
    digitalWrite(PIN_PA, LOW);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = (v >> 24) & 0xFF;
}

size_t audioRecordWhile(bool (*keepGoing)(), const char *path, int maxSeconds) {
    if (!ready || !keepGoing || !path) return 0;
    if (maxSeconds < 1) maxSeconds = 1;
    // Cap at the note budget. Longer audio is transcribed in kAsrChunkSeconds
    // pieces; anything past kMaxNoteSeconds still cannot be filed today.
    if (maxSeconds > kMaxNoteSeconds) maxSeconds = kMaxNoteSeconds;
    digitalWrite(PIN_PA, LOW);

    int16_t stereo[128];
    uint32_t dropUntil = millis() + 30;
    while ((int32_t)(dropUntil - millis()) > 0) {
        if (i2s.readBytes((char *)stereo, sizeof(stereo)) != sizeof(stereo)) break;
    }

    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) return 0;
    uint8_t hdr[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
        16,0,0,0, 1,0, 1,0, 0x80,0x3E,0,0, 0x00,0x7D,0,0, 2,0, 16,0,
        'd','a','t','a', 0,0,0,0
    };
    if (f.write(hdr, 44) != 44) {
        f.close();
        SD_MMC.remove(path);
        return 0;
    }

    const size_t maxBytes = (size_t)maxSeconds * 16000 * 2;
    size_t pcmBytes = 0;
    int16_t mono[256];
    size_t filled = 0;
    while (keepGoing() && pcmBytes < maxBytes) {
        if (i2s.readBytes((char *)stereo, sizeof(stereo)) != sizeof(stereo)) break;
        for (int i = 0; i < 64; i++) {
            int32_t l = stereo[i * 2];
            int32_t r = stereo[i * 2 + 1];
            // Both channels carry the same mic signal: averaging preserves the
            // level, adding doubles it and clips on anything but silence.
            int32_t s = (l + r) / 2;
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            mono[filled++] = (int16_t)s;
        }
        if (filled == 256) {
            size_t bytes = sizeof(mono);
            if (pcmBytes + bytes > maxBytes) bytes = maxBytes - pcmBytes;
            if (f.write((uint8_t *)mono, bytes) != bytes) {
                f.close();
                SD_MMC.remove(path);
                return 0;
            }
            pcmBytes += bytes;
            filled = 0;
        }
    }
    if (filled && pcmBytes < maxBytes) {
        size_t bytes = filled * 2;
        if (pcmBytes + bytes > maxBytes) bytes = maxBytes - pcmBytes;
        bytes &= ~1u;
        if (bytes && f.write((uint8_t *)mono, bytes) != bytes) {
            f.close();
            SD_MMC.remove(path);
            return 0;
        }
        pcmBytes += bytes;
    }
    if (pcmBytes < 1600) {
        f.close();
        SD_MMC.remove(path);
        return 0;
    }
    uint8_t b[4];
    f.flush();
    f.seek(4);
    put32(b, 36 + (uint32_t)pcmBytes);
    f.write(b, 4);
    f.seek(40);
    put32(b, (uint32_t)pcmBytes);
    f.write(b, 4);
    f.close();
    return pcmBytes;
}

bool audioBegin() {
    pinMode(PIN_AUDIO_PWR, OUTPUT);
    digitalWrite(PIN_AUDIO_PWR, LOW);
    pinMode(PIN_PA, OUTPUT);
    digitalWrite(PIN_PA, LOW);
    delay(30);

    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
    Wire.beginTransmission(ES8311_ADDR);
    if (Wire.endTransmission() != 0) {
        digitalWrite(PIN_AUDIO_PWR, HIGH);
        return false;
    }

    esWrite(0x00, 0x1F);
    delay(20);
    esWrite(0x00, 0x00);
    esWrite(0x01, 0x3F);
    esWrite(0x02, 0x08);
    esWrite(0x03, 0x10);
    esWrite(0x04, 0x20);
    esWrite(0x05, 0x00);
    esWrite(0x06, 0x03);
    esWrite(0x07, 0x00);
    esWrite(0x08, 0xFF);
    esWrite(0x09, 0x0C);
    esWrite(0x0A, 0x0C);
    esWrite(0x0D, 0x01);
    esWrite(0x0E, 0x02);
    esWrite(0x12, 0x00);
    esWrite(0x13, 0x10);
    esWrite(0x14, 0x1A);
    esWrite(0x16, 0x24);
    esWrite(0x17, 0xBF);
    esWrite(0x1C, 0x6A);
    esWrite(0x31, 0x00);
    esWrite(0x32, 0xE0);
    esWrite(0x37, 0x08);
    esWrite(0x00, 0x80);
    delay(10);

    i2s.setPins(PIN_I2S_BCLK, PIN_I2S_WS, PIN_I2S_DOUT, PIN_I2S_DIN, PIN_I2S_MCLK);
    ready = i2s.begin(I2S_MODE_STD, 16000, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    if (!ready) digitalWrite(PIN_AUDIO_PWR, HIGH);
    return ready;
}

int audioRecordSeconds(uint8_t **pcmOut, int seconds) {
    *pcmOut = nullptr;
    if (!ready) return 0;
    if (seconds < 1) seconds = 1;
    if (seconds > 20) seconds = 20;
    const size_t samples = (size_t)seconds * 16000;
    int16_t *pcm = (int16_t *)heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) pcm = (int16_t *)malloc(samples * sizeof(int16_t));
    if (!pcm) return 0;

    digitalWrite(PIN_PA, LOW);
    size_t got = 0;
    const uint32_t deadline = millis() + (uint32_t)seconds * 1000 + 200;
    while (got < samples && (int32_t)(deadline - millis()) > 0) {
        int16_t stereo[2];
        if (i2s.readBytes((char *)stereo, sizeof(stereo)) == sizeof(stereo)) {
            pcm[got++] = stereo[0];
        }
    }
    *pcmOut = (uint8_t *)pcm;
    return (int)(got * sizeof(int16_t));
}

bool audioWriteWav(const char *path, const uint8_t *pcm, size_t pcmBytes) {
    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) return false;
    uint32_t dataSize = (uint32_t)pcmBytes;
    uint32_t chunk = 36 + dataSize;
    uint8_t hdr[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
        16,0,0,0, 1,0, 1,0, 0x80,0x3E,0,0, 0x00,0x7D,0,0, 2,0, 16,0,
        'd','a','t','a', 0,0,0,0
    };
    hdr[4] = chunk & 0xFF; hdr[5] = (chunk >> 8) & 0xFF; hdr[6] = (chunk >> 16) & 0xFF; hdr[7] = (chunk >> 24) & 0xFF;
    hdr[40] = dataSize & 0xFF; hdr[41] = (dataSize >> 8) & 0xFF; hdr[42] = (dataSize >> 16) & 0xFF; hdr[43] = (dataSize >> 24) & 0xFF;
    f.write(hdr, 44);
    f.write(pcm, pcmBytes);
    f.close();
    return true;
}

void audioPlayPcm(const uint8_t *pcm, size_t pcmBytes) {
    if (!ready || !pcm || pcmBytes < 2) return;
    digitalWrite(PIN_PA, HIGH);
    delay(20);
    const int16_t *s = (const int16_t *)pcm;
    size_t n = pcmBytes / 2;
    for (size_t i = 0; i < n; i++) {
        int16_t frame[2] = {s[i], s[i]};
        i2s.write((uint8_t *)frame, sizeof(frame));
    }
    delay(40);
    digitalWrite(PIN_PA, LOW);
}

static int16_t amplify(int32_t s) {
    s *= 4;
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    return (int16_t)s;
}

// Parses a WAV header, skipping any chunks before "data".
//
// The old audioPlayWav() assumes 44 bytes and reads straight into samples. That
// holds for files this firmware writes, but not for one produced by a cloud service:
// those commonly carry a LIST/INFO or fact chunk, and treating that metadata as
// audio produces a burst of noise followed by misaligned samples. Walking the chunk
// list is a dozen lines and removes the whole class of problem.
struct WavInfo {
    uint32_t rate = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint32_t dataAt = 0;   // file offset of the first sample
    uint32_t dataBytes = 0;
};

static bool readWavInfo(File &f, WavInfo &info) {
    uint8_t h[12];
    if (f.read(h, 12) != 12) return false;
    if (memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return false;

    for (int guard = 0; guard < 16; guard++) {
        uint8_t ck[8];
        if (f.read(ck, 8) != 8) return false;
        uint32_t size = (uint32_t)ck[4] | ((uint32_t)ck[5] << 8) |
                        ((uint32_t)ck[6] << 16) | ((uint32_t)ck[7] << 24);
        uint32_t body = f.position();

        if (!memcmp(ck, "fmt ", 4)) {
            uint8_t fmt[16];
            if (f.read(fmt, 16) != 16) return false;
            info.channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
            info.rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                        ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            info.bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
            f.seek(body + size + (size & 1));
        } else if (!memcmp(ck, "data", 4)) {
            info.dataAt = body;
            // Trust the file length over the declared chunk size.
            //
            // The cloud service writes the WAV while it streams and leaves 0xFFFFFFFF
            // in this field, which came back as 2147483547 bytes -- four gigabytes of
            // audio that does not exist. Using the real remaining length instead is
            // correct for both a well-formed file and this placeholder, and removes
            // the need to special-case either.
            uint32_t declared = size;
            uint32_t real = (uint32_t)(f.size() - body);
            info.dataBytes = (declared == 0xFFFFFFFFu || declared > real) ? real : declared;
            if (declared != info.dataBytes) {
                Serial.printf("[tts] data size %u -> %u (using the file length)\n",
                              (unsigned)declared, (unsigned)info.dataBytes);
            }
            return info.rate > 0 && info.channels > 0;
        } else {
            // Unknown chunk: skip it. The odd-byte pad is required by the spec and
            // omitting it misaligns every following chunk.
            f.seek(body + size + (size & 1));
        }
    }
    return false;
}

// Reconfigures the I2S link and the codec for a different sample rate.
//
// The ES8311 is a clock slave: it derives its converters from the MCLK/BCLK the ESP
// generates, so changing rate means rewriting its clock-divider registers as well as
// re-opening I2S. Missing the codec side is what makes a rate change sound like
// noise rather than music.
//
// Returns true when the link is at `rate` afterwards.
static bool audioSetRate(uint32_t rate) {
    if (!ready) return false;
    if (rate == 0) return false;

    i2s.end();
    delay(20);

    // 0x02 is the codec's master clock divider: MCLK = rate * 256, and the register
    // holds the divisor that produces it from the 12.288 MHz source this board
    // feeds. For both 16 kHz and 24 kHz the default 256x setting is right, so only
    // the I2S side actually changes -- but the register is rewritten anyway so the
    // codec is never left on a stale divider after a failed previous switch.
    esWrite(0x02, 0x08);

    if (!i2s.begin(I2S_MODE_STD, rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
        ready = false;
        return false;
    }
    ready = true;
    Serial.printf("[audio] rate -> %u Hz\n", (unsigned)rate);
    return true;
}

// Plays a WAV whose sample rate may differ from the recorder's 16 kHz.
//
// Earlier versions resampled in software and produced a loud rushing noise whatever
// the gain. The file itself is clean -- peak 15807 of 32767, no clipped samples --
// and the resampling arithmetic checks out in isolation, so the noise comes from
// feeding the codec a rate it was not clocked for. The fix is to clock it correctly
// instead: switch the link to the file's own rate, play the samples untouched, then
// switch back.
//
// The rate is restored before returning. Recording assumes 16 kHz and would
// otherwise capture at the wrong pitch for the rest of the session.
// Ask multi-part recite: amp stays on; codec rate restored only in End.
static bool gSpeakSession = false;
static uint32_t gSpeakRate = 16000;

void audioSpeakSessionBegin() {
    if (!ready) return;
    gSpeakSession = true;
    gSpeakRate = 16000;
    digitalWrite(PIN_PA, HIGH);
    delay(60);
}

void audioSpeakSessionEnd() {
    delay(40);
    digitalWrite(PIN_PA, LOW);
    if (gSpeakRate != 16000) {
        audioSetRate(16000);
        gSpeakRate = 16000;
    }
    gSpeakSession = false;
}

// Shared body. `forceRate` of 0 means "use the file's own rate".
static int playWavCore(const char *path, uint32_t forceRate) {
    if (!ready || !path || !path[0]) return 0;
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;

    WavInfo wi;
    if (!readWavInfo(f, wi)) {
        Serial.println("[tts] not a usable wav");
        f.close();
        return 0;
    }
    uint32_t playRate = forceRate ? forceRate : wi.rate;
    Serial.printf("[tts] wav %u Hz %u ch %u bit, %u bytes -> playing at %u Hz\n",
                  (unsigned)wi.rate, (unsigned)wi.channels, (unsigned)wi.bits,
                  (unsigned)wi.dataBytes, (unsigned)playRate);
    if (wi.bits != 16 || wi.rate == 0 || wi.channels == 0) {
        Serial.println("[tts] unsupported wav format");
        f.close();
        return 0;
    }

    if (playRate != gSpeakRate || (!gSpeakSession && playRate != 16000)) {
        if (!audioSetRate(playRate)) {
            Serial.println("[tts] could not switch rate, aborting playback");
            f.close();
            return 0;
        }
        gSpeakRate = playRate;
    }

    if (!gSpeakSession) {
        digitalWrite(PIN_PA, HIGH);
        // The amp needs a moment to come out of shutdown; feeding it immediately
        // puts a click through the speaker that sounds like a fault.
        delay(60);
    }

    // Block buffers. Writes are chunked: one i2s.write per 256 frames keeps the DMA
    // buffer fed with far less overhead than a call per frame.
    const uint32_t kBlock = 256;
    int16_t raw[kBlock * 2];
    int16_t out[kBlock * 2];
    int32_t peak = 0;
    bool aborted = false;
    uint32_t remaining = wi.dataBytes;
    int outCount = 0;

    f.seek(wi.dataAt);
    while (remaining > 0 && !aborted) {
        uint32_t wantFrames = kBlock;
        uint32_t frameBytes = 2u * wi.channels;
        if (wantFrames * frameBytes > remaining) wantFrames = remaining / frameBytes;
        if (wantFrames == 0) break;

        size_t got = f.read((uint8_t *)raw, wantFrames * frameBytes);
        uint32_t frames = got / frameBytes;
        if (frames == 0) break;
        remaining -= (uint32_t)got;

        for (uint32_t k = 0; k < frames; k++) {
            int16_t s;
            if (wi.channels == 1) {
                s = raw[k];
            } else {
                int32_t sum = 0;
                for (uint32_t c = 0; c < wi.channels && c < 2; c++) {
                    sum += raw[k * wi.channels + c];
                }
                s = (int16_t)(sum / 2);
            }
            int32_t mag = s < 0 ? -(int32_t)s : (int32_t)s;
            if (mag > peak) peak = mag;

            // No gain stage. The source is already levelled; anything added here can
            // only clip, and clipping is exactly the harsh sound this replaced.
            out[outCount * 2] = s;
            out[outCount * 2 + 1] = s;
            if (++outCount == (int)kBlock) {
                i2s.write((uint8_t *)out, outCount * 4);
                outCount = 0;
                if (digitalRead(PIN_BOOT) == LOW || digitalRead(PIN_PWR) == LOW) {
                    aborted = true;
                    break;
                }
            }
        }
    }
    if (outCount > 0) i2s.write((uint8_t *)out, outCount * 4);

    f.close();
    if (!gSpeakSession) {
        delay(60);
        digitalWrite(PIN_PA, LOW);
        if (playRate != 16000) {
            audioSetRate(16000);
            gSpeakRate = 16000;
        }
    }
    if (aborted) Serial.println("[tts] playback interrupted");
    Serial.printf("[tts] played %u Hz, peak=%d%s\n", (unsigned)playRate, (int)peak,
                  aborted ? " (abort)" : "");
    return aborted ? -2 : (peak > 80 ? 1 : -1);
}

int audioPlayWavAtRate(const char *path) { return playWavCore(path, 0); }

int audioPlayWavInSession(const char *path) {
    if (!gSpeakSession) audioSpeakSessionBegin();
    return playWavCore(path, 0);
}

int audioPlayWavForceRate(const char *path, uint32_t rate) {
    return playWavCore(path, rate);
}

int audioPlayWavResampled(const char *path) {
    // Kept as the entry point the ask flow already calls; the implementation now
    // clocks the codec instead of resampling.
    return playWavCore(path, 0);
}

// Finds the fmt fields and the data offset in a partially received header.
//
// Returns true once both are known. `have` is how many bytes of `buf` are valid; the
// caller keeps pulling and retrying until this succeeds or the stream ends.
static bool parseStreamHeader(const uint8_t *buf, size_t have, uint32_t &rate,
                              uint16_t &channels, uint16_t &bits, size_t &dataAt) {
    if (have < 12) return false;
    if (memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4)) return false;

    size_t i = 12;
    while (i + 8 <= have) {
        uint32_t sz = (uint32_t)buf[i + 4] | ((uint32_t)buf[i + 5] << 8) |
                      ((uint32_t)buf[i + 6] << 16) | ((uint32_t)buf[i + 7] << 24);
        if (!memcmp(buf + i, "fmt ", 4)) {
            if (i + 8 + 16 > have) return false;   // need more bytes
            channels = (uint16_t)(buf[i + 8 + 2] | (buf[i + 8 + 3] << 8));
            rate = (uint32_t)buf[i + 8 + 4] | ((uint32_t)buf[i + 8 + 5] << 8) |
                   ((uint32_t)buf[i + 8 + 6] << 16) | ((uint32_t)buf[i + 8 + 7] << 24);
            bits = (uint16_t)(buf[i + 8 + 14] | (buf[i + 8 + 15] << 8));
            i += 8 + sz + (sz & 1);
        } else if (!memcmp(buf + i, "data", 4)) {
            dataAt = i + 8;
            return rate > 0 && channels > 0;
        } else {
            // A chunk we do not care about; its size may still be beyond what has
            // arrived, in which case there is nothing to do but wait for more.
            if (i + 8 + sz > have) return false;
            i += 8 + sz + (sz & 1);
        }
    }
    return false;
}

int audioPlayWavStream(AudioPullFn pull, void *ctx) {
    if (!ready || !pull) return 0;

    // ---- header ----
    //
    // Accumulated in one buffer rather than parsed field by field, because a chunk
    // boundary can fall inside a TCP segment: the first pull may end in the middle
    // of "fmt ". Retrying the parse against a growing buffer is far simpler than
    // resuming a state machine.
    static const size_t kHeadMax = 2048;
    static uint8_t head[kHeadMax];
    size_t headLen = 0;
    uint32_t rate = 0;
    uint16_t channels = 0, bits = 0;
    size_t dataAt = 0;

    while (!parseStreamHeader(head, headLen, rate, channels, bits, dataAt)) {
        if (headLen >= kHeadMax) {
            Serial.println("[tts] header too large");
            return 0;
        }
        size_t got = pull(head + headLen, kHeadMax - headLen, ctx);
        if (got == 0) {
            Serial.println("[tts] stream ended before the header completed");
            return 0;
        }
        headLen += got;
    }

    Serial.printf("[tts] stream %u Hz %u ch %u bit, header %u bytes\n", (unsigned)rate,
                  (unsigned)channels, (unsigned)bits, (unsigned)(dataAt));
    if (bits != 16) {
        Serial.println("[tts] only 16-bit wav is supported");
        return 0;
    }

    if (rate != gSpeakRate) {
        if (!audioSetRate(rate)) {
            Serial.println("[tts] could not switch rate");
            return 0;
        }
        gSpeakRate = rate;
    }

    if (!gSpeakSession) {
        digitalWrite(PIN_PA, HIGH);
        delay(60);
    }

    // ---- samples ----
    //
    // `pending` holds audio bytes not yet converted. It starts with whatever arrived
    // past the header and is topped up from the network whenever a block is needed.
    // It never grows past kFillCap, so a long answer costs no more memory than a
    // short one.
    static const size_t kBlock = 256;  // frames per i2s write
    // ~0.5 s of 16 kHz mono 16-bit — was 4 KB and underran on Wi-Fi jitter
    // during long Ask recites (心经). Larger fill keeps I2S fed across stalls.
    static const size_t kFillCap = 16384;
    static uint8_t pending[kFillCap];
    static int16_t out[kBlock * 2];

    size_t pendLen = 0;
    size_t pendAt = 0;
    if (headLen > dataAt) {
        pendLen = headLen - dataAt;
        if (pendLen > kFillCap) pendLen = kFillCap;
        memcpy(pending, head + dataAt, pendLen);
    }

    const size_t frameBytes = 2u * channels;
    int32_t peak = 0;
    int aborted = 0;
    bool eof = false;

    for (;;) {
        // Compact the consumed prefix before topping up.
        if (pendAt > 0) {
            if (pendLen > pendAt) memmove(pending, pending + pendAt, pendLen - pendAt);
            pendLen -= pendAt;
            pendAt = 0;
        }
        size_t needBytes = kBlock * frameBytes;
        while (pendLen < needBytes && !eof && pendLen < kFillCap) {
            size_t room = kFillCap - pendLen;
            size_t got = pull(pending + pendLen, room, ctx);
            if (got == 0) {
                eof = true;
                break;
            }
            pendLen += got;
        }
        if (pendLen < frameBytes) break;   // nothing left worth playing

        size_t frames = pendLen / frameBytes;
        if (frames > kBlock) frames = kBlock;
        int outCount = 0;
        for (size_t k = 0; k < frames; k++) {
            const uint8_t *p = pending + k * frameBytes;
            int16_t s;
            if (channels == 1) {
                s = (int16_t)(p[0] | (p[1] << 8));
            } else {
                int32_t l = (int16_t)(p[0] | (p[1] << 8));
                int32_t r = (int16_t)(p[2] | (p[3] << 8));
                s = (int16_t)((l + r) / 2);
            }
            int32_t mag = s < 0 ? -(int32_t)s : (int32_t)s;
            if (mag > peak) peak = mag;
            out[outCount * 2] = s;
            out[outCount * 2 + 1] = s;
            outCount++;
        }
        pendAt = frames * frameBytes;

        // One write per block. This is what paces the whole loop: it blocks until
        // the DMA has room, so the network read happens between blocks at playback
        // speed and the buffer stays ahead on its own.
        i2s.write((uint8_t *)out, outCount * 4);

        if (digitalRead(PIN_BOOT) == LOW || digitalRead(PIN_PWR) == LOW) {
            aborted = -2;
            break;
        }
    }

    if (!gSpeakSession) {
        delay(60);
        digitalWrite(PIN_PA, LOW);
        if (rate != 16000) {
            audioSetRate(16000);
            gSpeakRate = 16000;
        }
    }
    Serial.printf("[tts] stream played, peak=%d%s\n", (int)peak, eof ? " (eof)" : "");
    if (aborted) return aborted;
    return peak > 80 ? 1 : -1;
}

int audioPlayWav(const char *path) {
    if (!ready || !path || !path[0]) return 0;
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return 0;
    uint8_t hdr[44];
    if (f.read(hdr, 44) != 44) {
        f.close();
        return 0;
    }
    digitalWrite(PIN_PA, HIGH);
    delay(30);
    int16_t mono[128];
    int32_t peak = 0;
    while (f.available()) {
        int n = f.read((uint8_t *)mono, sizeof(mono));
        if (n < 2) break;
        int samples = (n & ~1) / 2;
        for (int i = 0; i < samples; i++) {
            int32_t raw = mono[i];
            if (raw < 0) raw = -raw;
            if (raw > peak) peak = raw;
            int16_t v = amplify(mono[i]);
            int16_t frame[2] = {v, v};
            i2s.write((uint8_t *)frame, sizeof(frame));
        }
        if (digitalRead(PIN_BOOT) == LOW || digitalRead(PIN_PWR) == LOW) break;
    }
    f.close();
    delay(80);
    digitalWrite(PIN_PA, LOW);
    return peak > 80 ? 1 : -1;
}

void audioEnd() {
    digitalWrite(PIN_PA, LOW);
    digitalWrite(PIN_AUDIO_PWR, HIGH);
}
