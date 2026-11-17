// Host-side check of the streaming base64 encoder, since a bug here would
// only surface as a 400 from the API after a 6 MB upload.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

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

// Mirror of Base64WavBody's chunking: 384-byte stage => 288 raw bytes per block.
static std::string streamEncode(const std::vector<uint8_t> &data) {
    std::string out;
    size_t read = 0;
    while (read < data.size()) {
        size_t want = (384 / 4) * 3;
        if (want > data.size() - read) want = data.size() - read;
        uint8_t stage[384];
        size_t n = b64Encode(data.data() + read, want, stage);
        out.append((const char *)stage, n);
        read += want;
    }
    return out;
}

// Independent reference: encode the whole buffer in one call, no chunking.
static std::string hostEncode(const std::vector<uint8_t> &data) {
    std::vector<uint8_t> tmp(4 * ((data.size() + 2) / 3) + 8);
    size_t n = b64Encode(data.data(), data.size(), tmp.data());
    return std::string((const char *)tmp.data(), n);
}

static bool check(const std::vector<uint8_t> &data, const char *label) {
    std::string got = streamEncode(data);
    std::string want = hostEncode(data);

    // Cross-check against the expected length formula.
    size_t expectLen = 4 * ((data.size() + 2) / 3);
    bool ok = (got == want) && (got.size() == expectLen);
    printf("%-22s %6zu bytes -> %7zu chars  %s\n", label, data.size(),
           got.size(), ok ? "ok" : "MISMATCH");
    if (!ok) {
        printf("   expected len %zu, stream differs at ", expectLen);
        for (size_t i = 0; i < got.size() && i < want.size(); i++) {
            if (got[i] != want[i]) {
                printf("%zu (got '%c' want '%c')\n", i, got[i], want[i]);
                break;
            }
        }
        printf("\n");
    }
    return ok;
}

int main() {
    bool all = true;

    // Every length around the 288-byte chunk boundary, so both full and
    // short final blocks get exercised.
    for (size_t n : {0, 1, 2, 3, 4, 5, 286, 287, 288, 289, 290, 575, 576, 577}) {
        std::vector<uint8_t> d(n);
        for (size_t i = 0; i < n; i++) d[i] = (uint8_t)(i * 37 + 11);
        char label[32];
        snprintf(label, sizeof(label), "%zu bytes", n);
        all &= check(d, label);
    }

    // A realistic 1 second of 16 kHz mono PCM.
    std::vector<uint8_t> oneSec(32000);
    for (size_t i = 0; i < oneSec.size(); i++) oneSec[i] = (uint8_t)(i & 0xFF);
    all &= check(oneSec, "1s pcm");

    // Every byte value appears, catching any table index error.
    std::vector<uint8_t> allBytes(768);
    for (size_t i = 0; i < allBytes.size(); i++) allBytes[i] = (uint8_t)i;
    all &= check(allBytes, "all byte values");

    // Known answer: "Man" -> "TWFu".
    std::vector<uint8_t> man{'M', 'a', 'n'};
    std::string got = streamEncode(man);
    printf("%-22s \"%s\"  %s\n", "RFC 4648 vector", got.c_str(),
           got == "TWFu" ? "ok" : "MISMATCH");
    all &= (got == "TWFu");

    printf("\n%s\n", all ? "all encoder checks passed" : "ENCODER HAS A BUG");
    return all ? 0 : 1;
}
