#pragma once
#include <Arduino.h>

// Retries pending recordings in the background.
//
// A note lands in /fieldnote/pending the moment recording stops, so nothing is
// lost when the upload fails or the device is offline. This drains that queue
// whenever there is a connection, filing each note into its box when the LLM
// answers.
//
// Failures are counted per note in a .tries sidecar. After kMaxTries the note is
// renamed failedNNN so it stops consuming the queue, but the audio is kept.

static const int kMaxTries = 3;

// Call from loop(). Non-blocking: it only acts when a connection exists and it
// has been a while since the last attempt.
void queueLoop();

// True while a retry is in progress, so the UI can avoid starting a recording.
bool queueBusy();

// Number of notes still waiting.
int queuePending();

// Progress of the drain in progress, for the display.
//
// `done` counts notes filed since the current drain began and `total` is how many
// were waiting at that moment, so the counter does not shrink as work completes.
int queueSyncDone();
int queueSyncTotal();

// True once a note has been filed since the drain started, so the progress screen can
// show "SAVED" briefly before moving on to the next item.
bool queueLastSaved();
void queueClearSaved();

// Human-readable stage of the note being uploaded, e.g. "TRANSCRIBING".
const char *queueSyncStage();

// Draws the upload progress screen for the note currently being processed.
//
// Called from the pipeline wait loop in cloud.cpp: that is the only place executing
// while the queue is blocked on a long upload, so it is the only place that can
// repaint the panel during one.
void showQueueProgress();

// True once after a drain finishes, so the caller can repaint the normal screen.
// Without this the progress page stayed on its last stage indefinitely, because
// nothing repaints once the queue stops working.
bool queueTakeSyncFinished();
