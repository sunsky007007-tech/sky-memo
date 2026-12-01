#pragma once
#include <Arduino.h>
#include "store.h"

// Speech to text, then text to structured JSON, both over Bailian.
//
// Every response body is written straight to the SD card instead of being
// buffered in RAM: an ASR reply for a four minute note is a few kilobytes,
// but the LLM reply can be larger and there is no reason to hold it.

typedef void (*CloudStageFn)(const char *stage, uint8_t step);

// Runs the whole note pipeline for a recorded WAV sitting on the card.
//   wavPath   /fieldnote/note001.wav
//   baseName  "note001" so we can derive .txt / .json / .asr.json
//   skipAsr   when true, reuse existing .txt (or .asr.json) and only re-run LLM
// Returns 0 when every stage succeeded, otherwise the failing HTTP status or
// a negative transport error. Files that did make it to the card stay there.
int cloudProcessNote(const char *wavPath, const char *baseName, CloudStageFn stage,
                     bool skipAsr = false);

// Last human readable failure, safe to show on the e-paper display.
const char *cloudError();

// Cost and length accounting from the last ASR call, useful on the serial log.
int cloudLastAudioSeconds();

// Live ASR chunk progress for multi-slice notes (1-based). Both 0 when the
// current call is a single short POST or ASR is idle. UI shows "ASR n/m".
int cloudAsrChunk();
int cloudAsrChunks();

// Raw transcript of the last successful ASR call. Used as the memo title so
// the notes list has something readable before any JSON parsing exists.
const char *cloudLastTranscript();

// Filing fields from the last successful LLM turn. Empty until a note has been
// processed. `due` is an ISO 8601 timestamp or "" when there is no fixed time.
const char *cloudLastTitle();
const char *cloudLastKind();
const char *cloudLastDue();
// Newline-separated ISO dues aligned with cloudLastActions() (from
// actions[{due,action},...]). Empty lines mean due:null on that row.
const char *cloudLastDues();
const char *cloudLastSummary();
const char *cloudLastTopics();
// Newline-separated action labels, 1:1 with cloudLastDues() when dated.
const char *cloudLastActions();
const char *cloudLastFacts();
// Records the wall-clock time the note was spoken. Set before the pipeline runs
// so meta.json carries it; the LLM also uses this day to resolve 今天/明天/本周/下周.
void cloudSetCreatedAt(const char *iso);

// No-op log helper: multi-day schedules stay on one note as
// actions[{due,action},...] (dues[] derived). Kept for existing call sites.
int cloudExpandExtraDues(Kind kind, const char *title);

// The value set above, so callers can store it without keeping their own copy.
const char *cloudCreatedAt();

bool cloudLastSomeday();

// False while kApiKey is still the placeholder. Callers use this to explain
// the problem instead of letting the API return a confusing 401.
bool keyConfigured();

// Extracts the transcript from a DashScope-native ASR reply. Exposed so a
// stored response can be re-parsed on the device when something goes wrong.
bool cloudParseAsr(const String &body, String &out);

// Same as cloudProcessNote, but runs the work on a dedicated task with a
// 28 KB stack. The Arduino loop task only has 8 KB, which is not enough for
// an HTTPS request plus its response, so this is the entry point to use.
int cloudProcessNoteOnTask(const char *wavPath, const char *baseName, CloudStageFn stage,
                           bool skipAsr = false);

// Speech-to-text only. Writes the transcript into `out` (NUL-terminated) and
// the raw ASR reply beside the wav as <stem>.asr.json when possible. Used by
// voice-ASK: the words become the question, not a filed note.
// Returns 0 on success.
int cloudTranscribeOnTask(const char *wavPath, char *out, size_t outLen);

// Re-runs LLM filing for a WAV already on the card (skips ASR: uses .txt, or
// falls back to parsing .asr.json). Relative dates resolve against meta
// `created` when present, else the WAV mtime. `baseName` is like "note004".
int cloudReprocess(const char *baseName);

// Same, then files it into its box and renames to <kind><NNN>.
int cloudReprocessToKind(const char *baseName);

// ---------------------------------------------------------------- ask
//
// Answers a question about what the device already has on the card.
//
// Distinct from the note pipeline: there is no audio to upload and nothing gets
// filed. The note index (titles, summaries, due dates, open actions, facts) is
// packed into one prompt; question-matching notes may also include a truncated
// .txt. The answer comes from the device's own memory rather than from the
// model's general knowledge -- which is why the screen caption is
// "FROM MEMORY" and not "ANSWER".
//
// The reply is written to outPath as plain text, not JSON: it is prose meant to
// be paged on a 200x200 panel, and a schema would only get in the way.
// Returns 0 on success, otherwise an HTTP status or negative transport error.
int cloudAskMemory(const char *question, const char *outPath, CloudStageFn stage);

// Same, on its own task with a real stack, pumping the web server while it waits.
int cloudAskMemoryOnTask(const char *question, const char *outPath, CloudStageFn stage);

// Reads the reply written by cloudAskMemory back into RAM, paging from there.
// Returns the number of bytes read, or -1 when the file is missing.
int cloudLoadAnswer(const char *path, char *out, size_t n);

// ---------------------------------------------------------------- speech
//
// Turns an answer into a WAV on the card so it can be spoken.
//
// Two requests, not one: the synthesis call returns a URL to an OSS object rather
// than the audio itself, so the file has to be fetched afterwards. That is still
// cheaper than the alternative of taking base64 in the JSON reply -- a 40-second
// answer is over a megabyte of PCM, which would have to be held in RAM while the
// response is still arriving.
//
// `text` is the answer to speak; `outPath` is where the WAV lands (e.g.
// /fieldnote/tts.wav). Returns 0 on success, otherwise an HTTP status or negative
// transport error.
int cloudSpeakText(const char *text, const char *outPath, CloudStageFn stage);

// Same, on its own task, pumping the web server while it waits.
int cloudSpeakTextOnTask(const char *text, const char *outPath, CloudStageFn stage);

// Synthesises and plays in one pass, without ever writing the audio to the card.
//
// This is the low-latency path: the download starts feeding the speaker as soon as
// the header is parsed, instead of after the whole file has landed. The measured
// numbers that make it worthwhile: a 13 s answer is 633 KB, the OSS transfer runs at
// about 94 KB/s, and 24 kHz mono only consumes 48 KB/s -- so the network is twice as
// fast as playback and nothing is gained by waiting for it to finish.
//
// Returns 0 when the answer was spoken, otherwise an HTTP status or a negative
// transport error. A card write failure cannot happen here: the card is not used.
int cloudSpeakTextStreaming(const char *text);

// Starts cloudSpeakTextStreaming() on its own task and returns immediately.
//
// Part-1 synth + SD cache begins at once; the first I2S write waits until
// cloudSpeakTextStreamingAllowPlay(). Ask overlaps the download with the panel
// refresh, then plays from the card (steady; no mid-play OSS stream).
//
// Returns 0 when the task started, negative on immediate failure.
int cloudSpeakTextStreamingStart(const char *text);

// Opens the play gate for a task started by cloudSpeakTextStreamingStart().
void cloudSpeakTextStreamingAllowPlay();

// Blocks until that task finishes, pumping the web server. Returns its result.
int cloudSpeakTextStreamingWait();

// Starts synthesis in the background and returns immediately.
//
// Split from cloudSpeakTextOnTask so the caller can do the 1840 ms panel refresh
// while the request is in flight. The two workloads are independent -- one is SPI to
// the panel, the other is Wi-Fi -- and running them in sequence wasted the whole
// refresh interval in silence.
//
// Returns 0 when the task started, negative on immediate failure. Pair with
// cloudSpeakTextWait() to collect the result.
int cloudSpeakTextStart(const char *text, const char *outPath);

// Blocks until the task started by cloudSpeakTextStart() finishes and returns its
// result (0 on success). Safe to call when no task is running: returns -1.
int cloudSpeakTextWait();
