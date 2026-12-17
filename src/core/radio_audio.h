#pragma once
// Radio audio hardware (Addendum section 14; Phase 4 sections 3, 9):
// INMP441 microphone capture on I2S port 0; speaker playback is handed to
// sound_i2s.cpp's audio task, the single owner of I2S port 1. This module
// owns only the hardware I/O — session lifecycle,
// transport (UDP/MQTT), jitter buffering and mute/priority policy belong to
// radio_transport.cpp and race.cpp, which are the two callers.
//
// Fixed voice format everywhere in Phase 4: 16kHz, 16-bit signed mono PCM,
// 20ms frames (320 samples = 640 bytes).
//
// playFrame() never writes to I2S itself: it queues the frame for
// sound_i2s.cpp's audio task, which plays voice ahead of any tone (a tone is
// cancelled by voice and not started while voice plays -- Addendum: Radio >
// Notification > Game tone). A transmitting caller still brackets its
// session with setRadioAudioActive() (sound_facade.h): that blocks new tones
// and holds off deep sleep.

#include <stddef.h>
#include <stdint.h>

#include "core/sound_i2s.h"

namespace RadioAudio {

constexpr uint32_t kSampleRate = 16000;
constexpr size_t kFrameSamples = 320;              // 20ms @ 16kHz
constexpr size_t kFrameBytes = kFrameSamples * 2;  // 640 bytes, 16-bit mono

// Called once per completed ~20ms frame while capture is active.
using CaptureFrameFn = void (*)(const int16_t* samples, size_t sampleCount);

// Only one capture consumer at a time — Radio Talk and Race Room voice are
// mutually exclusive screens, so this is never contended. Installs the
// INMP441 I2S driver on first use.
void startCapture(CaptureFrameFn fn);
void stopCapture();

// Playback sessions (local only; the wire format is unchanged). A receive
// path opens one at its first frame, passes it with every frame, and ends it
// on its own authoritative event: kDrain = normal end (queued final audio
// plays out), kCancel = leave / switch / teardown (queued audio flushed,
// speaker silenced). See sound_i2s.h.
using PlaybackSource = SoundI2s::VoiceSource;
using PlaybackEnd = SoundI2s::VoiceEnd;
uint32_t beginPlayback(PlaybackSource source, const char* label);
void endPlayback(uint32_t session, PlaybackEnd how, const char* reason);

// Queues one decoded frame of `session` for playback (non-blocking,
// volume-scaled by Settings::getSpeakerVolume(); dropped if the session is
// no longer open or the small playback queue is full). The caller owns any
// jitter buffering.
void playFrame(uint32_t session, const int16_t* samples, size_t sampleCount);

}  // namespace RadioAudio
