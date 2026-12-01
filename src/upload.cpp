#include "upload.h"
#include <SD_MMC.h>

static const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// 3 raw bytes become 4 output chars. Padding is only emitted for a short
// final block, which can only happen at end of file.
static size_t b64Encode(const uint8_t *in, size_t n, uint8_t *out) {
    size_t o = 0;
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = kB64[(v >> 18) & 0x3F];
        out[o++] = kB64[(v >> 12) & 0x3F];
        out[o++] = kB64[(v >> 6) & 0x3F];
        out[o++] = kB64[v & 0x3F];
    }
    if (i < n) {
        uint32_t v = (uint32_t)in[i] << 16;
        int rem = (int)(n - i);
        if (rem == 2) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = kB64[(v >> 18) & 0x3F];
        out[o++] = kB64[(v >> 12) & 0x3F];
        out[o++] = (rem == 2) ? kB64[(v >> 6) & 0x3F] : '=';
        out[o++] = '=';
    }
    return o;
}

bool Base64WavBody::begin(const String &wavPath, const String &prefix, const String &suffix) {
    close();
    // Size only: keep the handle closed through the TLS handshake.
    File probe = SD_MMC.open(wavPath.c_str(), FILE_READ);
    if (!probe) return false;
    _rawTotal = probe.size();
    probe.close();
    if (_rawTotal < 2) return false;

    _path = wavPath;
    _rawRead = 0;
    _pre = prefix;
    _suf = suffix;
    _preLen = _pre.length();
    _sufLen = _suf.length();
    _bodyLen = 4 * ((_rawTotal + 2) / 3);
    _total = _preLen + _bodyLen + _sufLen;
    _produced = 0;
    _phase = 0;
    _phaseOff = 0;
    _stageLen = 0;
    _stagePos = 0;
    return true;
}

bool Base64WavBody::ensureFile() {
    if (_file) return true;
    if (!_path.length()) return false;
    _file = SD_MMC.open(_path.c_str(), FILE_READ);
    return (bool)_file;
}

void Base64WavBody::close() {
    if (_file) _file.close();
    _path = "";
    _stageLen = 0;
    _stagePos = 0;
}

int Base64WavBody::available() {
    if (_produced >= _total) return 0;
    return (int)(_total - _produced);
}

bool Base64WavBody::refill() {
    if (_stagePos < _stageLen) return true;
    _stageLen = 0;
    _stagePos = 0;

    while (_phase < 3) {
        if (_phase == 0) {
            if (_phaseOff >= _preLen) {
                _phase = 1;
                _phaseOff = 0;
                continue;
            }
            size_t n = _preLen - _phaseOff;
            if (n > sizeof(_stage)) n = sizeof(_stage);
            memcpy(_stage, _pre.c_str() + _phaseOff, n);
            _phaseOff += n;
            _stageLen = n;
            return true;
        }

        if (_phase == 1) {
            if (_phaseOff >= _bodyLen) {
                _phase = 2;
                _phaseOff = 0;
                continue;
            }
            if (!ensureFile()) return false;
            size_t rawLeft = _rawTotal - _rawRead;
            size_t rawWant = (sizeof(_stage) / 4) * 3;
            if (rawWant > rawLeft) rawWant = rawLeft;

            uint8_t raw[(sizeof(_stage) / 4) * 3];
            size_t got = 0;
            while (got < rawWant) {
                size_t r = _file.read(raw + got, rawWant - got);
                if (r == 0) break;
                got += r;
            }
            if (got == 0) return false;  // card read error, abort the upload
            _rawRead += got;

            size_t out = b64Encode(raw, got, _stage);
            if (_phaseOff + out > _bodyLen) out = _bodyLen - _phaseOff;
            _phaseOff += out;
            _stageLen = out;
            return true;
        }

        if (_phaseOff >= _sufLen) {
            _phase = 3;
            break;
        }
        size_t n = _sufLen - _phaseOff;
        if (n > sizeof(_stage)) n = sizeof(_stage);
        memcpy(_stage, _suf.c_str() + _phaseOff, n);
        _phaseOff += n;
        _stageLen = n;
        return true;
    }
    return false;
}

int Base64WavBody::read() {
    if (_stagePos >= _stageLen && !refill()) return -1;
    return _stage[_stagePos++];
}

size_t Base64WavBody::readBytes(char *buffer, size_t length) {
    size_t n = 0;
    while (n < length) {
        if (_stagePos >= _stageLen && !refill()) break;
        size_t avail = _stageLen - _stagePos;
        size_t take = length - n;
        if (take > avail) take = avail;
        memcpy(buffer + n, _stage + _stagePos, take);
        _stagePos += take;
        n += take;
    }
    _produced += n;
    return n;
}
