#pragma once
#include <stddef.h>
#include <stdint.h>

bool audioBegin();
bool audioReady();
void audioBeep();
int audioRecordSeconds(uint8_t **pcmOut, int seconds);
size_t audioRecordWhile(bool (*keepGoing)(), const char *path, int maxSeconds);
bool audioWriteWav(const char *path, const uint8_t *pcm, size_t pcmBytes);
void audioPlayPcm(const uint8_t *pcm, size_t pcmBytes);
int audioPlayWav(const char *path);

// Plays a mono 16-bit WAV at its own sample rate, reconfiguring the codec clock for
// the duration and restoring 16 kHz afterwards.
//
// This replaced software resampling: the TTS audio is clean, but feeding it to a
// codec clocked for a different rate produced the rushing noise. Clocking correctly
// is both simpler and lossless.
//
// Returns 1 when audio was heard, 0 when the file was unreadable, -1 when silent.
// Either key skips to the end and returns early.
int audioPlayWavResampled(const char *path);
int audioPlayWavAtRate(const char *path);

// Plays at an explicit rate, ignoring the header's. Diagnostic only: it is how the
// difference between "the samples are wrong" and "the clock is wrong" gets measured.
int audioPlayWavForceRate(const char *path, uint32_t rate);

// ---------------------------------------------------------------- streaming
//
// Plays a WAV that is still arriving over the network.
//
// Downloading the whole file first cost 6.7 s for a 13 s answer, and that wait was
// the entire reason playback felt late. But the link is not the limit: 633 KB in
// 6.7 s is 94 KB/s, while 24 kHz 16-bit mono consumes 48 KB/s. The transfer is
// already twice as fast as playback, so waiting for it to finish buys nothing.
//
// `pull` fills up to `max` bytes and returns how many it produced; 0 means the
// stream is finished. The function never holds more than a small header buffer plus
// one block, so memory use does not grow with the length of the answer.
typedef size_t (*AudioPullFn)(uint8_t *out, size_t max, void *ctx);

// Returns 1 when audio was heard, 0 when the stream was unusable, -1 when silent,
// -2 when interrupted by a key.
int audioPlayWavStream(AudioPullFn pull, void *ctx);

// Multi-chunk Ask recite: keep the amp up and leave the codec at the file rate
// between parts so seams are not a click + re-init. Call End when finished (or
// after an abort). Play with audioPlayWavInSession while the session is open.
void audioSpeakSessionBegin();
void audioSpeakSessionEnd();
int audioPlayWavInSession(const char *path);

void audioEnd();
