#pragma once
#include <Arduino.h>
#include <SD_MMC.h>

// Streams a JSON request body that embeds a WAV file as base64.
//
// The point is memory: a 3 minute note is 5.7 MB of PCM, which becomes
// 7.7 MB once base64 encoded. None of that fits in the ESP32-S3 SRAM, so
// the body is produced on demand, a few hundred bytes at a time, straight
// from the SD card into the TLS socket.
class Base64WavBody : public Stream {
public:
    bool begin(const String &wavPath, const String &prefix, const String &suffix);
    size_t length() const { return _total; }
    void close();

    int available() override;
    int read() override;
    int peek() override { return -1; }
    size_t write(uint8_t) override { return 0; }

    size_t readBytes(char *buffer, size_t length) override;
    size_t readBytes(uint8_t *buffer, size_t length) override {
        return readBytes((char *)buffer, length);
    }

private:
    bool refill();
    // Open the WAV only when the base64 phase starts, so TLS can handshake
    // without an SD file handle competing for RAM (that showed up as
    // HTTPC_ERROR_CONNECTION_REFUSED with ~50 KB free heap).
    bool ensureFile();

    File _file;
    String _path;
    String _pre;
    String _suf;
    size_t _preLen = 0;
    size_t _sufLen = 0;
    size_t _bodyLen = 0;
    size_t _rawTotal = 0;
    size_t _rawRead = 0;
    size_t _total = 0;
    size_t _produced = 0;
    int _phase = 0;  // 0 prefix, 1 base64 body, 2 suffix
    size_t _phaseOff = 0;

    uint8_t _stage[384];
    size_t _stageLen = 0;
    size_t _stagePos = 0;
};
