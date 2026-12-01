#pragma once
#include <Arduino.h>

// Build-time secrets live in secrets.h, which is git-ignored so the key never
// lands in a commit. `secrets.h` is created from `secrets.h.example`; when it
// is absent the stubs below keep the build green and the device reports
// "No API key" instead of silently failing at the API.
//
//   SKY_API_KEY  - DashScope / Bailian API key, starts with "sk-"
//   SKY_API_BASE - OpenAI-compatible base (ASR + LLM chat/completions)
//   SKY_ASR_URL  - multimodal-generation URL (TTS); name is historical
//   kNoteLang    - "zh" / "en" / "" (empty = auto-detect)

#if defined(__has_include)
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#endif

#ifndef SKY_API_KEY
#define SKY_API_KEY "sk-REPLACE_ME"
#endif
#ifndef SKY_API_BASE
#define SKY_API_BASE "https://dashscope.aliyuncs.com/compatible-mode/v1"
#endif

// Multimodal host for TTS (qwen3-tts-flash returns an OSS WAV URL).
// ASR does NOT use this URL; it posts to SKY_API_BASE + /chat/completions.
#ifndef SKY_ASR_URL
#define SKY_ASR_URL "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"
#endif

// The API key can come from two places, in order of precedence:
//   1. a key saved through the web setup page (stored in NVS)
//   2. the compile-time default from secrets.h
const char *apiKeyCurrent();
void apiKeySet(const char *key);
bool apiKeyLooksValid();

static const char *kApiBase = SKY_API_BASE;
static const char *kAsrUrl = SKY_ASR_URL;
static const char *kNoteLang = "zh";

// ASR + LLM share the OpenAI-compatible chat/completions path.
static const char *kAsrModel = "qwen3-asr-flash";
static const char *kLlmModel = "qwen3.7-plus";

// TTS: multimodal endpoint (kAsrUrl) returns a URL; firmware downloads to SD
// then plays locally. Cherry is a clear Mandarin voice.
static const char *kTtsModel = "qwen3-tts-flash";
static const char *kTtsVoice = "Cherry";

#ifndef SKY_WIFI_SSID
#define SKY_WIFI_SSID ""
#endif
#ifndef SKY_WIFI_PASS
#define SKY_WIFI_PASS ""
#endif
#ifndef SKY_WIFI_REV
#define SKY_WIFI_REV 0
#endif

// HTTPClient::setTimeout() is uint16_t. While ASR thinks, the server may send
// no bytes, so the timeout is a wall-clock cap per chunk. Notes longer than
// kAsrChunkSeconds are sliced on the card and transcribed one chunk at a time.
static const int kAsrChunkSeconds = 30;
static const int kMaxNoteSeconds = 120;

// Per ASR/LLM HTTP call (one chunk). ~35 s round trip for a 30 s slice + TLS.
static const uint16_t kCloudTimeoutMs = 65000;
