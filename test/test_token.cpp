// Host-side check of web access-token policy (UT-TOK-01).
//
// Firmware: 8 random bytes as 16 hex chars. Load only accepts length==16;
// anything else regenerates. Rotate must yield a different value.
#include <cstdio>
#include <cstring>
#include <random>
#include <string>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

static std::string generateToken(std::mt19937_64 &rng) {
    uint8_t raw[8];
    for (int i = 0; i < 8; i++) raw[i] = (uint8_t)(rng() & 0xFF);
    char out[17];
    for (int i = 0; i < 8; i++) snprintf(out + i * 2, 3, "%02x", raw[i]);
    return std::string(out);
}

static bool tokenLooksValid(const std::string &t) {
    if (t.size() != 16) return false;
    for (char c : t) {
        bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex) return false;
    }
    return true;
}

// Mirrors tokenBegin load rule: only length 16 is kept.
static std::string loadOrCreate(const std::string &stored, std::mt19937_64 &rng) {
    if (stored.size() == 16) return stored;
    return generateToken(rng);
}

static bool tokenOk(const std::string &access, const char *queryT, const char *cookieT) {
    if (access.empty()) return true;  // not initialised: do not lock out
    if (queryT && access == queryT) return true;
    if (cookieT && access == cookieT) return true;
    return false;
}

int main() {
    std::mt19937_64 rng(0x5E70C001ull);

    printf("-- UT-TOK-01 format / rotate / auth --\n");
    std::string a = generateToken(rng);
    std::string b = generateToken(rng);
    CHECK(tokenLooksValid(a), "generated token is 16 lowercase hex");
    CHECK(tokenLooksValid(b), "second token is 16 lowercase hex");
    CHECK(a != b, "rotate/generate yields a different token");

    CHECK(loadOrCreate(a, rng) == a, "length-16 stored token is kept");
    std::string fromEmpty = loadOrCreate("", rng);
    CHECK(tokenLooksValid(fromEmpty), "empty stored -> new token");
    std::string fromShort = loadOrCreate("abcd", rng);
    CHECK(tokenLooksValid(fromShort), "short stored -> new token");
    CHECK(fromShort != "abcd", "short value is not reused");

    CHECK(tokenOk(a, a.c_str(), nullptr), "query t= matches");
    CHECK(tokenOk(a, nullptr, a.c_str()), "cookie matches");
    CHECK(!tokenOk(a, "0000000000000000", nullptr), "wrong query rejected");
    CHECK(!tokenOk(a, nullptr, "ffffffffeeeeaaaa"), "wrong cookie rejected");
    CHECK(tokenOk("", "anything", nullptr), "uninitialised token does not lock out");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
