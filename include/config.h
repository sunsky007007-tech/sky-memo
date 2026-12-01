#pragma once
#include <Arduino.h>

// Build-time secrets live in secrets.h, which is git-ignored so the key never
// lands in a commit. `secrets.h` is created from `secrets.h.example`; when it
// is absent the stubs below keep the build green and the device reports
// "No API key" instead of silently failing at the API.
//
//   kApiKey     - DashScope / Bailian API key, starts with "sk-"
//   kApiBase    - OpenAI-compatible base URL. Either the shared endpoint
//                 "https://dashscope.aliyuncs.com/compatible-mode/v1" or the
//                 workspace-scoped one
//                 "https://<WorkspaceId>.cn-beijing.maas.aliyuncs.com/compatible-mode/v1"
//   kNoteLang   - "zh" / "en" / "" . Empty means auto-detect, which is the
//                 right choice when a note mixes languages.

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

// qwen-audio-3.1-asr-flash only exists on the DashScope-native path, which has
// a different host layout from the OpenAI-compatible one. If you switched
// SKY_API_BASE to a workspace-scoped host such as
// https://<WorkspaceId>.cn-beijing.maas.aliyuncs.com/compatible-mode/v1, set
// SKY_ASR_URL to the matching native path in secrets.h.
#ifndef SKY_ASR_URL
#define SKY_ASR_URL "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"
#endif

// The API key can come from two places, in order of precedence:
//   1. a key saved through the web setup page (stored in NVS)
//   2. the compile-time default from secrets.h
//
// Runtime override matters because rotating a key should not require a reflash,
// and the setup page is reachable over the device's own AP when there is no
// internet at all.
const char *apiKeyCurrent();

// Persists a new key, or clears the override when `key` is empty so the
// compile-time default applies again.
void apiKeySet(const char *key);

// True when the effective key is present and not the placeholder.
bool apiKeyLooksValid();

static const char *kApiBase = SKY_API_BASE;
static const char *kAsrUrl = SKY_ASR_URL;
static const char *kNoteLang = "zh";

// ASR goes through OpenAI-compatible chat/completions (same host path as the
// LLM). The native multimodal-generation URL started returning TLS
// HTTPC_ERROR_CONNECTION_REFUSED on-device while compatible-mode still worked
// (2026-11); Alibaba docs also note Beijing multimodal hosts moving off
// dashscope.aliyuncs.com onto workspace-scoped maas hosts.
static const char *kAsrModel = "qwen3-asr-flash";
static const char *kLlmModel = "qwen3.7-plus";

// Speech synthesis, used for reading an answer aloud.
//
// qwen3-tts-flash is reached through the same multimodal-generation endpoint the
// ASR call uses, but it answers with a URL to a WAV rather than inline audio, so
// playback needs a second request to fetch it. Cherry is a clear Mandarin voice.
static const char *kTtsModel = "qwen3-tts-flash";
static const char *kTtsVoice = "Cherry";

// Optional built-in Wi-Fi credentials, so a fresh device joins without the
// setup portal. Values saved through the portal (NVS) take precedence, so a
// reflash is not needed to change networks. Set these in secrets.h.
#ifndef SKY_WIFI_SSID
#define SKY_WIFI_SSID ""
#endif
#ifndef SKY_WIFI_PASS
#define SKY_WIFI_PASS ""
#endif
#ifndef SKY_WIFI_REV
#define SKY_WIFI_REV 0
#endif

// qwen-audio-3.1-asr-flash is the synchronous endpoint: 5 minutes, 2 GB.
//
// Measured round trips on a fast wired connection (2026-11, Beijing region):
// 20 s audio took 23 s, 45 s took 56 s, 195 s took about 7 minutes, 205 s took
// about 11 minutes. Latency grows faster than linearly, so audio duration is
// the real budget per HTTP call.
//
// HTTPClient::setTimeout() takes a uint16_t (max 65535 ms) and is a socket
// read timeout: while the synchronous ASR is thinking the server sends no bytes
// at all, so it is effectively a hard wall-clock cap on one call. A 60 s note
// needed >70 s and timed out every time. Notes longer than one call's budget
// are split into kAsrChunkSeconds pieces in runAsr() and transcribed one by
// one; a note that already fits in one chunk takes the original single-call
// path unchanged. Going beyond kMaxNoteSeconds (or avoiding chunk billing)
// needs the async filetrans endpoint plus a publicly reachable URL.
static const int kAsrChunkSeconds = 30;
static const int kMaxNoteSeconds = 120;

// qwen-audio-3.1-asr-flash is DashScope-native only: it is NOT reachable
// through the OpenAI-compatible /chat/completions path, and its reply nests
// the transcript under output.text rather than choices[].message.content.
// The LLM below still uses the OpenAI-compatible path.
#define SKY_ASR_NATIVE 1

// Per ASR/LLM HTTP call (one chunk). Must clear a kAsrChunkSeconds round trip
// (~35 s) plus upload/TLS. HTTPClient::setTimeout() is uint16_t, so 65000 ms
// is the practical ceiling; do not raise kAsrChunkSeconds without SSE/async.
static const uint16_t kCloudTimeoutMs = 65000;
