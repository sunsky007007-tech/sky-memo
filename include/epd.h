#pragma once
#include <stdint.h>

// Powers the panel up and initialises the controller. After a deep-sleep wake it
// also reloads the frame that is still on the glass, so the first update can be
// differential instead of a flashing full refresh.
void epdBegin();

// Puts a frame on the panel. This is the call to use everywhere.
//
// Differential (~460 ms, no flash) whenever the driver knows what is on the
// glass, which is always except for the first frame after a cold boot; that one
// is a full refresh. A frame identical to the one showing is skipped outright.
void epdShow(const uint8_t *mono5000);

// Full-waveform refresh, ~1860 ms, with the black/white flash. Clears ghosting.
// Only for moments when nobody is waiting on the screen: power-off, sleep.
void epdForceFull(const uint8_t *mono5000);

// Housekeeping; call from loop() when no key press is waiting. Runs the settling
// pass shortly after an update, powers the drive voltages down after that, and
// runs the periodic cleaning refresh once the panel has been left alone for a
// couple of seconds.
void epdIdle();

// Runs the settling pass now, if the picture has changed since the last one:
// every pixel is driven once more toward the colour it already has, which
// removes the faint copy of the previous screen that a differential update
// leaves, without a flash (~460 ms). epdIdle() does this by itself once the
// panel has been quiet for a moment; call it directly only where loop() is not
// going to run for a while and the screen is about to be read.
void epdSettle();

// Leaves a clean image before an automatic sleep, if enough differential updates
// have piled up to be worth one full refresh.
void epdCleanForSleep();

// The frame currently on the glass (5000 bytes, 1 = white), or nullptr before
// the first update. Used by the console to dump the screen to a host.
const uint8_t *epdLastFrame();

// True while the panel is still repainting.
bool epdBusy();

// Hibernates the controller / cuts its power rail. The image survives, because
// e-paper is bistable.
void epdPowerOff();
void epdHibernate();
