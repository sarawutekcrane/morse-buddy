#pragma once
// Real I2S speaker tone backend (Addendum section 14.1 pins; Phase 3
// section 1). Entirely self-registering: a static registrar calls
// registerSoundBackend(...) and registers its own AppService — Phase 1's
// sound_facade.cpp and every existing playTone()/playToneSequence() call
// site need no changes; Phase 2 notifications become audible automatically.
//
// Single-owner audio engine (Owner-approved architecture): one dedicated
// FreeRTOS task ("audio_tx") is the ONLY code that writes to or controls
// the I2S_NUM_1 transmit DMA after serviceInit() has installed the driver.
// Tone requests (through sound_facade.h) and Radio voice frames (through
// submitVoiceFrame(), called by RadioAudio::playFrame()) are only handed to
// that task; nothing on the Arduino loop blocks on I2S.
//
// Output format: 16 kHz, 16-bit, stereo frames with L == R (the MAX98357A
// picks its channel by its SD strapping), STAND_I2S, DMA 4 x 256 frames
// with tx_desc_auto_clear (every DMA buffer is zeroed by the driver's ISR
// once it has been played, so audio is never repeated from stale DMA).
//
// Policy: Radio voice > Notification tone > Game tone. A voice frame
// cancels (does not resume) a playing tone; a tone request is dropped while
// voice is playing (or within its short hangover); stopCurrentToneSound()
// cancels a tone only, never voice. Voice sessions (below) end only through
// their own Radio receive path's events.

#include <stddef.h>
#include <stdint.h>

namespace SoundI2s {

// Radio receive paths that hand voice to the speaker (local identification
// only; nothing here is sent on the wire).
enum class VoiceSource : uint8_t { kPrivate = 1, kBroadcast = 2, kRaceRoom = 3 };

// How a playback session ends:
//   kDrain  -- normal end: frames already queued still play, then silence;
//              frames submitted afterwards are refused (counted as late).
//   kCancel -- leave / switch / teardown: the session's queued frames are
//              flushed and, if it is playing, the speaker is silenced at once
//              (DMA zeroed, pending PCM discarded) by the audio task.
enum class VoiceEnd : uint8_t { kDrain, kCancel };

// Opens a local playback session (call at a receive path's first frame) and
// returns its token (never 0). `label` (session id, speaker or room key; up
// to 23 chars kept) is for logs only. All of these: Arduino loop task only,
// never block.
uint32_t beginVoiceSession(VoiceSource source, const char* label);

// Ends `session` (0 is ignored). `reason` must be a string literal; it is
// logged at once and again in the session's end report.
void endVoiceSession(uint32_t session, VoiceEnd how, const char* reason);

// Hands one mono 16 kHz PCM frame (at most 320 samples; extra samples are
// ignored) of an open session to the audio task, scaled by volumeScale
// (0.0-1.0). Returns false (and counts a drop) when the engine is
// unavailable, the session is not open (late frame), or the small voice
// queue is full.
bool submitVoiceFrame(uint32_t session, const int16_t* mono, size_t sampleCount, float volumeScale);

// ---- Release / resume around OTA/TLS (heap: the TLS handshake is the device's
// low point; the engine's ~11 KB of task, queue and DMA is handed back for it).
// Arduino loop task only. Lifecycle (owned by the loop):
//   RUNNING --release--> STOPPING --task parked--> RELEASED --resume--> RUNNING
//   STOPPING --timeout, request not yet taken--> RUNNING (cancelled)
//   STOPPING --taken but not parked in time--> STUCK (nothing is freed)
//   resume failure --> RETRY (every 10 s from the service tick)
// The audio task takes a shutdown request under the engine lock, silences the
// output, then parks; only then does the loop delete it, uninstall the driver
// and delete the queue. While released, tones and voice frames are dropped.
enum class ReleaseOwner : uint8_t { kNone, kBackgroundCheck, kManualCheck, kInstall };

// True when the engine holds no task, queue or driver afterwards (released
// now, already released, or never allocated). False: the release was
// cancelled or the task is stuck -- the caller must treat the engine as still
// holding its memory. One owner at a time; a second release is refused.
bool release(ReleaseOwner owner, const char* reason);

// Re-allocates the engine if `owner` holds the release (otherwise ignored and
// logged). On failure everything allocated is rolled back and retried later.
void resume(ReleaseOwner owner, const char* reason);

// A voice frame was handed over within the last `windowMs` (loop-side clock):
// used to defer the non-urgent background OTA check while Radio is heard.
bool voiceRecentlyActive(uint32_t windowMs);

}  // namespace SoundI2s
