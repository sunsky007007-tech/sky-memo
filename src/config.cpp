#include "config.h"

#include <Arduino.h>
#include <Preferences.h>
#include <cstring>

// Runtime API key override.
//
// The value is held in a Preferences namespace of its own so it survives
// reflashing without being touched by the note pipeline, and read once into a
// static buffer to keep apiKeyCurrent() allocation-free.
//
// The namespace is "sky". It was renamed from the earlier product name, and no
// migration is needed: the key has always come from secrets.h on this device, so
// nothing was ever stored under the old name.
static char override_[256];
static bool overrideLoaded = false;

static void loadOverride() {
    if (overrideLoaded) return;
    Preferences p;
    p.begin("sky", true);
    String v = p.getString("apiKey", "");
    p.end();
    strncpy(override_, v.c_str(), sizeof(override_) - 1);
    override_[sizeof(override_) - 1] = 0;
    overrideLoaded = true;
}

const char *apiKeyCurrent() {
    loadOverride();
    return override_[0] ? override_ : SKY_API_KEY;
}

void apiKeySet(const char *key) {
    loadOverride();
    Preferences p;
    p.begin("sky", false);
    if (!key || !key[0]) {
        p.remove("apiKey");
        override_[0] = 0;
    } else {
        p.putString("apiKey", key);
        strncpy(override_, key, sizeof(override_) - 1);
        override_[sizeof(override_) - 1] = 0;
    }
    p.end();
}

// True when the effective key looks usable, i.e. still not the placeholder.
bool apiKeyLooksValid() {
    const char *k = apiKeyCurrent();
    if (!k || strlen(k) < 20) return false;
    return strncmp(k, "sk-", 3) == 0 && strcmp(k, "sk-REPLACE_ME") != 0;
}
