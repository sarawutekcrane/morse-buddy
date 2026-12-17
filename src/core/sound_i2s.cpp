#include "core/sound_i2s.h"

#include <Arduino.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <math.h>
#include <string.h>

#include "core/hooks.h"
#include "core/pins.h"
#include "core/settings.h"
#include "core/sound_facade.h"

// Single-owner I2S TX audio engine (see sound_i2s.h for the contract).
//
// Threads:
//   * Arduino loop task (producer): toneBackend / toneSequenceBackend /
//     stopBackend (called by sound_facade.cpp) and submitVoiceFrame()
//     (called by RadioAudio::playFrame()). Each records its request and
//     then explicitly wakes the audio task with xTaskNotifyGive() -- a
//     queue send alone would not wake a task blocked on its notification.
//   * "audio_tx" task (sole consumer and sole I2S_NUM_1 writer): blocks in
//     ulTaskNotifyTake() while idle, otherwise inside i2s_write() (paced by
//     the DMA). After every wake it re-reads ALL shared state, so the
//     notification is only a doorbell: a give that arrives while the task
//     is busy leaves the count non-zero and the next take returns at once
//     (no lost wake-up); a give whose work was already picked up costs one
//     empty pass (stale notifications are harmless). The task never waits
//     on anything the loop holds, and the loop never waits on the task.
//
// Shared state (all under g_mux unless noted):
//   * g_req: latest tone/stop command + generation counter.
//   * g_volumePercent: the speaker volume, published by the loop (the
//     service tick and every request) whenever Settings changes; the task
//     reads it once per generated tone block, so a volume change -- muting
//     included -- reaches a tone that is already playing (as the old
//     main-loop generator did), without restarting it or touching the DMA.
//     Voice is NOT scaled here: RadioAudio::playFrame() scales each frame
//     once, at submit time, exactly as before.
//   * g_report: end-of-source statistics the task leaves for the loop. All
//     Serial output and heap queries run on the loop (service tick), never
//     on the audio task, which keeps the task's stack small.
//   * g_sessions[]: Radio receive sessions (one slot per source), see
//     "Voice sessions" below, plus g_cancelGen and g_lateDrops.
//   * g_voiceQueue (FreeRTOS queue; frames are copied in and out) and
//     g_queueFullDrops.
//
// Voice sessions. Every Radio receive path (private call, Everyone
// broadcast, Race Room) opens a local playback session at its first frame
// (beginVoiceSession) and closes it on that path's own authoritative event
// (endVoiceSession): kDrain for a normal end (the session's frames already
// queued still play, then silence) or kCancel for leave/switch/teardown
// (its queued frames are flushed and, if it is playing, the DMA is zeroed
// and its pending PCM discarded -- by the audio task, the only writer).
// Tokens are local only (the Radio wire format is unchanged): sequence << 2
// | source, so a later session of a source always has a larger token and a
// cancelled one can never match again. One session holds the speaker at a
// time: frames of another session are dropped ("contended") until it ends.
//   Everything else the task touches lives in its own Engine object.
//
// Legacy driver facts this relies on (espressif32@6.13.0 = Arduino-ESP32
// 2.0.17 / ESP-IDF 4.4.7, verified by disassembling i2s.c.obj in the
// shipped libdriver.a, not assumed from documentation):
//   * The TX EOF interrupt memsets EVERY finished DMA buffer to zero when
//     tx_desc_auto_clear is set (not only on underflow) before returning it
//     to the free queue: each written sample is played once, and a buffer
//     nobody refills plays silence. Without it (the old config) the ring
//     replayed stale audio.
//   * The DMA ring runs continuously; i2s_write() only copies into the
//     buffer it holds (curr_ptr, rw_pos) and blocks (up to ticks_to_wait per
//     buffer) only when it needs a new free buffer. It takes the TX mutex
//     with portMAX_DELAY (no other task ever holds it here).
//   * i2s_zero_dma_buffer() memsets every TX buffer without taking that
//     mutex (hence: only this task may call it once the task runs), keeps
//     rw_pos, and calls i2s_write(portMAX_DELAY) only for a
//     (buf_size - rw_pos) % 4 remainder, which is always 0 here because
//     only whole 4-byte frames are ever written.
//   * DMA buffers are heap_caps_calloc'd by i2s_driver_install().
//   The writer position inside the current DMA buffer is tracked
//   (Engine::dmaPos) so that every source ends on a DMA-buffer boundary:
//   the next source then starts in a fresh buffer instead of continuing one
//   the DMA may already have played and recycled meanwhile.

namespace {

constexpr uint32_t kSampleRate = 16000;
constexpr int kDmaBufCount = 4;
constexpr int kDmaBufLen = 256;                         // frames per DMA buffer (16 ms)
constexpr size_t kBytesPerFrame = 4;                    // 16-bit L + 16-bit R
constexpr size_t kDmaBufBytes = kDmaBufLen * kBytesPerFrame;
constexpr size_t kBlockFrames = 128;                    // 8 ms per generated/converted block
constexpr size_t kMaxSeqLen = 128;
constexpr int16_t kAmplitude = 3000;                    // unchanged: headroom below int16 full scale
constexpr float kTwoPi = 6.2831853f;

constexpr size_t kVoiceFrameSamples = 320;              // RadioAudio::kFrameSamples (20 ms)
constexpr UBaseType_t kVoiceQueueDepth = 3;             // 60 ms of voice on top of the DMA ring
constexpr uint32_t kVoiceHangoverMs = 60;               // a voice stream ends after this much quiet
constexpr uint32_t kVoiceMaxAgeMs = 120;                // older queued frames are dropped, never played

constexpr uint32_t kWriteTimeoutMs = 20;                // per i2s_write() call (one DMA buffer is 16 ms)
constexpr uint32_t kStallMs = 300;                      // no DMA progress this long: abandon the source
// Audio task stack. Derived from the linked firmware, not guessed: the
// worst call chain from audioTaskMain() (sum of Xtensa `entry` frames,
// indirect calls resolved) is 3,120 B including i2s_write()'s never-taken
// error-logging path (1,984 B without it), plus the interrupt context frame
// (XT_STK_FRMSZ 192 B), the coprocessor save area (XT_CP_SIZE 96 B), the
// task wrapper, ROM leaf calls and the 32 B end-of-stack watchpoint: about
// 3.56 KB worst case. 4,096 B leaves ~540 B over that. No Serial or heap
// calls run on this task (the loop prints its reports). The high-water mark
// is logged on every report; see the Device A stop conditions.
constexpr uint32_t kTaskStackBytes = 4096;
constexpr UBaseType_t kTaskPriority = 2;                // above the Arduino loop (1)
constexpr BaseType_t kTaskCore = 1;                     // the Arduino loop's core; Wi-Fi runs on core 0
constexpr uint32_t kHeapCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint32_t kToneLogIntervalMs = 10000;
constexpr uint32_t kFaultLogIntervalMs = 5000;
constexpr uint32_t kMemLogIntervalMs = 60000;  // periodic [AUDIO][MEM] line from the loop

// ---- Shared with the Arduino loop (g_mux) -----------------------------------
enum class ReqKind : uint8_t { kNone, kTone, kStop };

struct ToneRequest {
  uint32_t gen;        // bumped on every request; the task compares it with what it has seen
  ReqKind kind;
  uint16_t frequencyHz;
  size_t count;        // durations alternate TONE, GAP, TONE, ... (a single tone is count 1)
  uint16_t durationsMs[kMaxSeqLen];
};

portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;
ToneRequest g_req = {};
uint32_t g_queueFullDrops = 0;
uint8_t g_volumePercent = 100;  // shared copy of Settings::getSpeakerVolume()

struct VoiceItem {
  uint32_t enqueuedMs;
  uint32_t session;  // the local playback session token the frame belongs to
  uint16_t count;
  int16_t samples[kVoiceFrameSamples];
};

// One slot per SoundI2s::VoiceSource (1..3; index 0 unused).
constexpr size_t kSessionLabelLen = 24;
struct SessionSlot {
  uint32_t open;          // token currently open for this source (0: none)
  uint32_t minValid;      // tokens below this were cancelled: their frames never play
  uint32_t lastEnded;     // last token ended, and how/why (for the end report)
  bool lastCancelled;
  const char* lastReason; // a string literal from the caller
  uint32_t labelToken;
  char label[kSessionLabelLen];  // session id / speaker / room key, for logs only
};
SessionSlot g_sessions[4] = {};
uint32_t g_nextSessionSeq = 1;
uint32_t g_cancelGen = 0;  // bumped by every cancel: the task re-checks its session
uint32_t g_lateDrops = 0;  // frames submitted for a session that is no longer open

uint32_t sessionIndex(uint32_t token) { return token & 3u; }
const char* sourceName(uint32_t token) {
  switch (sessionIndex(token)) {
    case 1: return "private";
    case 2: return "broadcast";
    case 3: return "race-room";
  }
  return "?";
}

QueueHandle_t g_voiceQueue = nullptr;
TaskHandle_t g_task = nullptr;
bool g_ready = false;  // producers may post (RUNNING); written and read only on the Arduino loop

// ---- Engine lifecycle (see sound_i2s.h). State is owned by the Arduino loop;
// the audio task only takes and acknowledges a shutdown request (g_mux).
enum class Life : uint8_t { kDisabled, kRunning, kStopping, kReleased, kRetry, kStuck };
Life g_life = Life::kDisabled;  // kDisabled: never allocated (init failed) -- nothing to free
SoundI2s::ReleaseOwner g_owner = SoundI2s::ReleaseOwner::kNone;
bool g_driverInstalled = false;  // loop-only: i2s_driver_install() succeeded and was not undone
uint32_t g_retryAtMs = 0;
uint32_t g_lastVoiceSubmitMs = 0;
unsigned g_lastStackFree = 0;    // the audio task's high-water mark, kept when it is deleted
// Shutdown handshake (g_mux): requested by the loop; committed by the task
// (from then on it cannot be cancelled); parked once the task is silent and
// will touch nothing again.
bool g_shutdownRequested = false;
bool g_shutdownCommitted = false;
bool g_parked = false;
// Generations a new task starts from (g_mux), so it never replays a tone
// request or cancel the previous task already acted on.
uint32_t g_seedGen = 0;
uint32_t g_seedCancelGen = 0;
constexpr uint32_t kShutdownWaitMs = 200;   // the task reaches a check point within one write (<= ~40 ms)
constexpr uint32_t kStuckWaitMs = 1000;     // after commit: nothing blocks, parking takes microseconds
constexpr uint32_t kRetryIntervalMs = 10000;

// ---- Audio task state (only the audio task touches an Engine) ---------------
enum class Src : uint8_t { kNone, kTone, kVoice };
enum class End : uint8_t { kNatural, kStopped, kReplaced, kPreempted, kStalled, kCancelled, kReleased };
enum class WriteResult : uint8_t { kDone, kInterrupted, kStalled };
// What may interrupt a write between i2s_write() calls.
enum class Interrupt : uint8_t { kTone, kVoice };  // tone: any request/voice; voice: its own session cancelled

struct Stats {
  uint32_t startMs;
  uint32_t voiceFrames;
  uint32_t staleFrames;
  uint32_t partialWrites;
  uint32_t zeroWrites;
  uint32_t writeErrors;
  uint32_t tonesDropped;
  uint32_t flushed;    // queued frames of a cancelled session, dropped
  uint32_t contended;  // frames of another session while this one held the speaker
};

// End-of-source report, handed from the task to the loop (g_mux).
struct Report {
  bool pending;
  bool voice;
  End why;
  uint32_t session;     // voice: the session token
  bool drained;         // voice, natural end: its session was closed with kDrain
  const char* reason;   // voice: the session's end reason, or "hangover"
  char label[kSessionLabelLen];
  uint32_t ms;
  uint32_t overwritten;  // reports the loop had not printed yet when a newer one replaced them
  Stats stats;
};
Report g_report = {};

struct Engine {
  Src src = Src::kNone;
  uint32_t seenGen = 0;

  // Current tone (valid while src == kTone).
  uint32_t toneGen = 0;
  uint16_t frequencyHz = 0;
  size_t count = 0;
  size_t nextSeg = 0;
  bool segIsGap = false;
  uint32_t segRemaining = 0;  // samples left in the current segment
  float phase = 0.0f;         // advanced only for samples actually generated

  // PCM generated or converted but not yet accepted by i2s_write(): kept
  // (block[pendOff..pendBytes)) until accepted, or explicitly discarded when
  // its source is cancelled or abandoned.
  int16_t block[kBlockFrames * 2];
  size_t pendBytes = 0;
  size_t pendOff = 0;

  size_t dmaPos = 0;  // bytes written into the driver's current DMA buffer (its rw_pos)
  uint32_t lastVoiceMs = 0;
  uint32_t voiceToken = 0;    // session being played (valid while src == kVoice)
  uint32_t seenCancelGen = 0;
  char voiceLabel[kSessionLabelLen] = {0};  // copied when the session starts playing
  VoiceItem scratch;          // dequeue/peek buffer (kept here, not on a nested frame)
  Stats stats = {};
  uint32_t lastToneLogMs = 0;
  uint32_t lastFaultLogMs = 0;
};

const char* endName(End why) {
  switch (why) {
    case End::kNatural: return "done";
    case End::kStopped: return "stopped";
    case End::kReplaced: return "replaced";
    case End::kPreempted: return "preempted";
    case End::kStalled: return "stalled";
    case End::kCancelled: return "cancelled";
    case End::kReleased: return "released";
  }
  return "?";
}

// ---- Producer side (Arduino loop) -------------------------------------------
void wakeAudioTask() { xTaskNotifyGive(g_task); }

// Loop side: copies the speaker volume into g_volumePercent when it has
// changed (one compare per call otherwise). No wake-up is needed: an idle
// task has nothing to scale, and a playing tone reads it every block.
uint8_t g_publishedVolume = 0xFF;  // loop-only: last value published (0xFF: none yet)
void publishVolume() {
  uint8_t v = Settings::getSpeakerVolume();
  if (v == g_publishedVolume) return;
  portENTER_CRITICAL(&g_mux);
  g_volumePercent = v;
  portEXIT_CRITICAL(&g_mux);
  g_publishedVolume = v;
}

void postRequest(ReqKind kind, uint16_t frequencyHz, const uint16_t* durationsMs, size_t count) {
  if (!g_ready) return;
  publishVolume();  // a tone started right after a change uses the new value
  if (count > kMaxSeqLen) count = kMaxSeqLen;
  portENTER_CRITICAL(&g_mux);
  g_req.kind = kind;
  g_req.frequencyHz = frequencyHz;
  g_req.count = count;
  for (size_t i = 0; i < count; i++) g_req.durationsMs[i] = durationsMs[i];
  g_req.gen++;
  portEXIT_CRITICAL(&g_mux);
  wakeAudioTask();
}

void toneBackend(uint16_t frequencyHz, uint16_t durationMs, SoundClass soundClass) {
  (void)soundClass;  // priority/arbitration between tone classes: sound_facade.cpp
  postRequest(ReqKind::kTone, frequencyHz, &durationMs, 1);
}

void toneSequenceBackend(uint16_t frequencyHz, const uint16_t* durationsMs, size_t count, SoundClass soundClass) {
  (void)soundClass;
  if (count == 0) return;
  postRequest(ReqKind::kTone, frequencyHz, durationsMs, count);
}

// Cancels a tone only; voice is never stopped by the tone facade.
void stopBackend() { postRequest(ReqKind::kStop, 0, nullptr, 0); }

// ---- Audio task ---------------------------------------------------------------
bool controlPending(const Engine& e) {
  portENTER_CRITICAL(&g_mux);
  bool fresh = g_req.gen != e.seenGen;
  portEXIT_CRITICAL(&g_mux);
  return fresh || uxQueueMessagesWaiting(g_voiceQueue) > 0;
}

// Duration of segment `index` of the tone the engine is playing; false when
// that tone has been superseded by a newer request (handled next pass).
bool segmentMs(const Engine& e, size_t index, uint16_t* ms) {
  portENTER_CRITICAL(&g_mux);
  bool ok = g_req.gen == e.toneGen && g_req.kind == ReqKind::kTone && index < g_req.count;
  if (ok) *ms = g_req.durationsMs[index];
  portEXIT_CRITICAL(&g_mux);
  return ok;
}

// Task side: leaves the statistics for the loop to print (no Serial, no
// heap queries on the audio task). A report the loop has not printed yet
// is replaced and counted.
bool shutdownRequested() {
  portENTER_CRITICAL(&g_mux);
  bool r = g_shutdownRequested;
  portEXIT_CRITICAL(&g_mux);
  return r;
}

bool sessionCancelled(uint32_t token) {
  portENTER_CRITICAL(&g_mux);
  bool cancelled = token < g_sessions[sessionIndex(token)].minValid;
  portEXIT_CRITICAL(&g_mux);
  return cancelled;
}
bool sessionOpen(uint32_t token) {
  portENTER_CRITICAL(&g_mux);
  bool open = g_sessions[sessionIndex(token)].open == token;
  portEXIT_CRITICAL(&g_mux);
  return open;
}

void postReport(const Engine& e, bool voice, End why) {
  portENTER_CRITICAL(&g_mux);
  uint32_t overwritten = g_report.overwritten + (g_report.pending ? 1 : 0);
  g_report.pending = true;
  g_report.voice = voice;
  g_report.why = why;
  g_report.session = voice ? e.voiceToken : 0;
  g_report.drained = false;
  g_report.reason = "hangover";  // no end event: the stream simply went quiet
  g_report.label[0] = '\0';
  if (voice) {
    const SessionSlot& slot = g_sessions[sessionIndex(e.voiceToken)];
    if (slot.lastEnded == e.voiceToken && slot.open != e.voiceToken) {
      g_report.reason = slot.lastReason;
      g_report.drained = !slot.lastCancelled;
    }
    memcpy(g_report.label, e.voiceLabel, kSessionLabelLen);
  }
  g_report.ms = millis() - e.stats.startMs;
  g_report.overwritten = overwritten;
  g_report.stats = e.stats;
  portEXIT_CRITICAL(&g_mux);
}

// Writes block[pendOff..pendBytes). Each i2s_write() waits at most
// kWriteTimeoutMs per DMA buffer it needs, so between calls the task can see
// a stop/replace/voice request (interruptible: the unaccepted rest stays
// pending, to be resumed or discarded by the caller) and give up on a DMA
// that makes no progress for kStallMs. A driver error is not retried (it
// returns immediately, so retrying would spin).
WriteResult writePending(Engine& e, Interrupt by) {
  uint32_t lastProgressMs = millis();
  while (e.pendOff < e.pendBytes) {
    // A write stops before each call on a shutdown request, and a voice write
    // once its own session is cancelled (each call may wait up to one buffer).
    if (shutdownRequested() || (by == Interrupt::kVoice && sessionCancelled(e.voiceToken))) {
      return WriteResult::kInterrupted;
    }
    size_t want = e.pendBytes - e.pendOff;
    size_t got = 0;
    esp_err_t err = i2s_write(I2S_NUM_1, reinterpret_cast<const uint8_t*>(e.block) + e.pendOff, want, &got,
                              pdMS_TO_TICKS(kWriteTimeoutMs));
    if (got > want) got = want;
    if (got > 0) {
      e.pendOff += got;
      e.dmaPos = (e.dmaPos + got) % kDmaBufBytes;
      lastProgressMs = millis();
      if (got < want) e.stats.partialWrites++;
    } else {
      e.stats.zeroWrites++;
    }
    if (err != ESP_OK) {
      e.stats.writeErrors++;
      return WriteResult::kStalled;
    }
    if (e.pendOff >= e.pendBytes) break;
    if (shutdownRequested() || (by == Interrupt::kTone ? controlPending(e) : sessionCancelled(e.voiceToken))) {
      return WriteResult::kInterrupted;
    }
    if (millis() - lastProgressMs >= kStallMs) return WriteResult::kStalled;
  }
  e.pendBytes = 0;
  e.pendOff = 0;
  return WriteResult::kDone;
}

// Completes the driver's current DMA buffer with silence. That buffer
// already has room for it, so i2s_write() copies without waiting for a free
// buffer (timeout 0 -- never blocks).
void padToDmaBoundary(Engine& e) {
  memset(e.block, 0, sizeof(e.block));
  while (e.dmaPos != 0) {
    size_t want = kDmaBufBytes - e.dmaPos;
    if (want > sizeof(e.block)) want = sizeof(e.block);
    size_t got = 0;
    i2s_write(I2S_NUM_1, e.block, want, &got, 0);
    if (got == 0) break;
    if (got > want) got = want;
    e.dmaPos = (e.dmaPos + got) % kDmaBufBytes;
  }
}

void beginSource(Engine& e, Src src) {
  // Normally a no-op (every end pads); it matters when the last end's pad
  // could not complete (a driver error): never start mid-buffer.
  padToDmaBoundary(e);
  uint32_t stale = e.stats.staleFrames;  // dropped while idle: reported with this source
  e.src = src;
  e.stats = {};
  e.stats.staleFrames = stale;
  e.stats.startMs = millis();
}

// Ends the current source. Natural completion lets the queued tail play
// (each DMA buffer is played once, then zeroed by the driver); every other
// end silences the queued DMA audio at once. Unaccepted PCM is discarded.
// Either way the writer is left on a DMA-buffer boundary, and nothing more
// is written until the next source.
void finishSource(Engine& e, End why) {
  Src was = e.src;
  e.pendBytes = 0;
  e.pendOff = 0;
  if (why != End::kNatural) i2s_zero_dma_buffer(I2S_NUM_1);
  padToDmaBoundary(e);
  e.src = Src::kNone;

  uint32_t now = millis();
  bool fault = why == End::kStalled || e.stats.writeErrors != 0;
  bool log = false;
  if (fault) {
    log = e.lastFaultLogMs == 0 || now - e.lastFaultLogMs >= kFaultLogIntervalMs;
    if (log) e.lastFaultLogMs = now == 0 ? 1 : now;
  } else if (was == Src::kVoice) {
    log = true;  // one line per voice stream: memory/stack evidence during Radio and Race
  } else {
    log = e.lastToneLogMs == 0 || now - e.lastToneLogMs >= kToneLogIntervalMs;
    if (log) e.lastToneLogMs = now == 0 ? 1 : now;
  }
  if (log) postReport(e, was == Src::kVoice, why);
  e.stats = {};
}

// The session being played was cancelled: drop its frames still queued (the
// next live frame, if any, stays), then silence it (DMA zeroed, pending PCM
// and the rest of its current frame discarded).
void cancelPlayingSession(Engine& e) {
  while (xQueuePeek(g_voiceQueue, &e.scratch, 0) == pdTRUE && sessionCancelled(e.scratch.session)) {
    xQueueReceive(g_voiceQueue, &e.scratch, 0);
    e.stats.flushed++;
  }
  finishSource(e, End::kCancelled);
}

// Picks up the latest tone/stop command (older unseen ones were superseded).
void applyControl(Engine& e) {
  ReqKind kind;
  uint32_t gen;
  uint16_t frequencyHz;
  size_t count;
  portENTER_CRITICAL(&g_mux);
  gen = g_req.gen;
  kind = g_req.kind;
  frequencyHz = g_req.frequencyHz;
  count = g_req.count;
  uint32_t cancelGen = g_cancelGen;
  portEXIT_CRITICAL(&g_mux);
  if (cancelGen != e.seenCancelGen) {
    e.seenCancelGen = cancelGen;
    // A session was cancelled: silence it at once if it is the one playing,
    // and drop its frames still queued (the next live frame, if any, stays).
    if (e.src == Src::kVoice && sessionCancelled(e.voiceToken)) cancelPlayingSession(e);
  }
  if (gen == e.seenGen) return;
  e.seenGen = gen;

  if (kind == ReqKind::kStop) {
    if (e.src == Src::kTone) finishSource(e, End::kStopped);
    return;
  }
  if (kind != ReqKind::kTone) return;
  if (e.src == Src::kVoice) {  // Radio > Notification > Game: never interrupt voice
    e.stats.tonesDropped++;
    return;
  }
  if (e.src == Src::kTone) finishSource(e, End::kReplaced);
  beginSource(e, Src::kTone);
  e.toneGen = gen;
  e.frequencyHz = frequencyHz;
  e.count = count;
  e.nextSeg = 0;
  e.segIsGap = false;
  e.segRemaining = 0;
  e.phase = 0.0f;
}

void generate(Engine& e, size_t frames) {
  portENTER_CRITICAL(&g_mux);
  uint8_t percent = g_volumePercent;
  portEXIT_CRITICAL(&g_mux);
  float volume = percent / 100.0f;  // same scale as the old per-chunk Settings read
  float increment = kTwoPi * static_cast<float>(e.frequencyHz) / static_cast<float>(kSampleRate);
  for (size_t i = 0; i < frames; i++) {
    int16_t s = 0;
    if (!e.segIsGap && e.frequencyHz != 0) {
      s = static_cast<int16_t>(sinf(e.phase) * kAmplitude * volume);
      e.phase += increment;
      if (e.phase >= kTwoPi) e.phase -= kTwoPi;
    }
    e.block[2 * i] = s;
    e.block[2 * i + 1] = s;
  }
}

void serviceTone(Engine& e) {
  if (e.pendOff < e.pendBytes) {  // resume a block a request interrupted but did not cancel
    if (writePending(e, Interrupt::kTone) == WriteResult::kStalled) finishSource(e, End::kStalled);
    return;
  }
  while (e.segRemaining == 0) {
    if (e.nextSeg >= e.count) {
      finishSource(e, End::kNatural);
      return;
    }
    uint16_t ms = 0;
    if (!segmentMs(e, e.nextSeg, &ms)) return;  // superseded: applyControl() takes the new request
    e.segIsGap = (e.nextSeg % 2) == 1;
    e.segRemaining = static_cast<uint32_t>(ms) * kSampleRate / 1000;
    e.nextSeg++;
  }
  size_t frames = e.segRemaining < kBlockFrames ? e.segRemaining : kBlockFrames;
  generate(e, frames);
  e.segRemaining -= static_cast<uint32_t>(frames);
  e.pendBytes = frames * kBytesPerFrame;
  e.pendOff = 0;
  if (writePending(e, Interrupt::kTone) == WriteResult::kStalled) finishSource(e, End::kStalled);
}

// Plays the next fresh queued voice frame, if any; true when one was played.
bool serviceVoice(Engine& e) {
  VoiceItem& item = e.scratch;
  while (xQueueReceive(g_voiceQueue, &item, 0) == pdTRUE) {
    if (sessionCancelled(item.session)) {  // a cancelled session's frame: never played
      e.stats.flushed++;
      continue;
    }
    if (millis() - item.enqueuedMs > kVoiceMaxAgeMs) {
      e.stats.staleFrames++;
      continue;
    }
    if (e.src == Src::kVoice && item.session != e.voiceToken) {
      if (sessionOpen(e.voiceToken)) {  // the current session still holds the speaker
        e.stats.contended++;
        continue;
      }
      finishSource(e, End::kNatural);  // it ended and its queued frames are done: hand over
    }
    if (e.src == Src::kTone) finishSource(e, End::kPreempted);  // the tone is cancelled, not resumed
    if (e.src != Src::kVoice) {
      beginSource(e, Src::kVoice);
      e.voiceToken = item.session;
      portENTER_CRITICAL(&g_mux);
      const SessionSlot& slot = g_sessions[sessionIndex(item.session)];
      if (slot.labelToken == item.session) memcpy(e.voiceLabel, slot.label, kSessionLabelLen);
      else e.voiceLabel[0] = '\0';
      portEXIT_CRITICAL(&g_mux);
    }
    size_t count = item.count <= kVoiceFrameSamples ? item.count : kVoiceFrameSamples;
    for (size_t off = 0; off < count; off += kBlockFrames) {
      size_t frames = count - off < kBlockFrames ? count - off : kBlockFrames;
      for (size_t i = 0; i < frames; i++) {
        e.block[2 * i] = item.samples[off + i];
        e.block[2 * i + 1] = item.samples[off + i];
      }
      e.pendBytes = frames * kBytesPerFrame;
      e.pendOff = 0;
      WriteResult w = writePending(e, Interrupt::kVoice);
      if (w == WriteResult::kInterrupted) {
        // Its own session was cancelled mid-frame, or a shutdown is pending
        // (the rest of this frame is dropped; the next pass parks the task).
        if (sessionCancelled(e.voiceToken)) cancelPlayingSession(e);
        return true;
      }
      if (w != WriteResult::kDone) {
        finishSource(e, End::kStalled);
        return true;
      }
    }
    e.stats.voiceFrames++;
    e.lastVoiceMs = millis();
    return true;
  }
  return false;
}

TickType_t waitTicks(const Engine& e) {
  if (e.src == Src::kNone) return portMAX_DELAY;
  if (e.src == Src::kTone) return 0;
  if (uxQueueMessagesWaiting(g_voiceQueue) > 0) return 0;
  if (!sessionOpen(e.voiceToken)) return 0;  // closed and nothing queued: finish now
  uint32_t quiet = millis() - e.lastVoiceMs;
  if (quiet >= kVoiceHangoverMs) return 0;
  TickType_t t = pdMS_TO_TICKS(kVoiceHangoverMs - quiet);
  return t == 0 ? 1 : t;
}

// Takes a pending shutdown request (task side). Under the lock, so the loop
// can cancel it only while it has not been taken.
bool takeShutdown() {
  portENTER_CRITICAL(&g_mux);
  bool take = g_shutdownRequested && !g_shutdownCommitted;
  if (take) g_shutdownCommitted = true;
  portEXIT_CRITICAL(&g_mux);
  return take;
}

// After the commit: silence and park. Nothing here blocks -- the DMA zero is a
// memset (no lock taken), the pad is a timeout-0 write into the DMA buffer the
// writer already holds (the port's TX mutex is only ever taken by this task),
// the report is a short critical section. Parked, the task touches nothing
// again; the loop then deletes it.
void parkTask(Engine& e) {
  if (e.src != Src::kNone) finishSource(e, End::kReleased);
  else padToDmaBoundary(e);
  portENTER_CRITICAL(&g_mux);
  g_parked = true;
  portEXIT_CRITICAL(&g_mux);
  for (;;) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

// Seeds a new task's engine with the generations already acted on.
void engineStart(Engine& e) {
  portENTER_CRITICAL(&g_mux);
  e.seenGen = g_seedGen;
  e.seenCancelGen = g_seedCancelGen;
  portEXIT_CRITICAL(&g_mux);
}

// One pass of the audio task: sleep until there is work (or the voice
// hangover ends), then act on the newest state.
void taskIteration(Engine& e) {
  ulTaskNotifyTake(pdTRUE, waitTicks(e));
  if (takeShutdown()) {
    parkTask(e);
    return;
  }
  applyControl(e);
  if (serviceVoice(e)) return;
  if (e.src == Src::kTone) {
    serviceTone(e);
    return;
  }
  if (e.src == Src::kVoice &&
      (!sessionOpen(e.voiceToken) || millis() - e.lastVoiceMs >= kVoiceHangoverMs)) {
    finishSource(e, End::kNatural);  // closed (kDrain) and drained, or quiet for the hangover
  }
}

void audioTaskMain(void*) {
  Engine engine;
  engineStart(engine);
  for (;;) taskIteration(engine);
}

// ---- Setup (Arduino loop, before the task exists) -------------------------------
void initFailed(const char* step, int err) {
  Serial.printf("[AUDIO][INIT] FAILED step=%s err=%d -- speaker disabled (tones and Radio playback are dropped)\n",
                step, err);
}

// Result of one allocation attempt: the failed step (nullptr: success) and
// what each permanent allocation cost (free-heap deltas; approximate if
// another task allocates meanwhile).
struct AllocResult {
  const char* step;
  int err;
  int queueBytes;
  int driverBytes;
  int taskBytes;
};

// Allocates queue, driver and task as one transaction (loop, no task alive).
// On any failure everything this call allocated is undone in reverse order and
// its handle/flag reset, so a later attempt (or release) never frees twice.
// `resuming`: a resume first checks that the largest block can hold the task
// stack (heap may be fragmented after the TLS session); the boot-time init
// keeps Round 3's behaviour and has no such pre-check.
bool allocateEngine(AllocResult* r, bool resuming) {
  *r = AllocResult{};
  if (resuming && heap_caps_get_largest_free_block(kHeapCaps) < kTaskStackBytes + 1024) {  // the stack is the largest block
    r->step = "largest_block";
    return false;
  }
  size_t h0 = heap_caps_get_free_size(kHeapCaps);
  g_voiceQueue = xQueueCreate(kVoiceQueueDepth, sizeof(VoiceItem));
  if (g_voiceQueue == nullptr) {
    r->step = "voice_queue";
    return false;
  }
  size_t h1 = heap_caps_get_free_size(kHeapCaps);

  i2s_config_t config = {};
  config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX);
  config.sample_rate = kSampleRate;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  // Stereo frames with identical L and R: the MAX98357A plays whichever
  // channel its SD-pin strapping selects (or their mix), so no wiring
  // assumption is needed. Proven by the Device A standalone audio test.
  config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  config.communication_format = static_cast<i2s_comm_format_t>(I2S_COMM_FORMAT_STAND_I2S);
  config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  config.dma_buf_count = kDmaBufCount;
  config.dma_buf_len = kDmaBufLen;
  config.use_apll = false;
  config.tx_desc_auto_clear = true;

  i2s_pin_config_t pinConfig = {};
  pinConfig.bck_io_num = Pins::kMax98357Bclk;
  pinConfig.ws_io_num = Pins::kMax98357Ws;
  pinConfig.data_out_num = Pins::kMax98357Din;
  pinConfig.data_in_num = I2S_PIN_NO_CHANGE;

  esp_err_t err = i2s_driver_install(I2S_NUM_1, &config, 0, nullptr);
  if (err != ESP_OK) {
    vQueueDelete(g_voiceQueue);
    g_voiceQueue = nullptr;
    r->step = "i2s_driver_install";
    r->err = err;
    return false;
  }
  g_driverInstalled = true;
  const char* step = "i2s_set_pin";
  err = i2s_set_pin(I2S_NUM_1, &pinConfig);
  if (err == ESP_OK) {
    step = "i2s_zero_dma_buffer";
    err = i2s_zero_dma_buffer(I2S_NUM_1);  // the ring starts silent (no audio task exists yet)
  }
  if (err != ESP_OK) {
    i2s_driver_uninstall(I2S_NUM_1);
    g_driverInstalled = false;
    vQueueDelete(g_voiceQueue);
    g_voiceQueue = nullptr;
    r->step = step;
    r->err = err;
    return false;
  }
  size_t h2 = heap_caps_get_free_size(kHeapCaps);

  portENTER_CRITICAL(&g_mux);
  g_seedGen = g_req.gen;  // what the previous task (if any) already acted on
  g_seedCancelGen = g_cancelGen;
  g_shutdownRequested = false;
  g_shutdownCommitted = false;
  g_parked = false;
  portEXIT_CRITICAL(&g_mux);
  if (xTaskCreatePinnedToCore(audioTaskMain, "audio_tx", kTaskStackBytes, nullptr, kTaskPriority, &g_task,
                              kTaskCore) != pdPASS) {
    g_task = nullptr;
    i2s_driver_uninstall(I2S_NUM_1);
    g_driverInstalled = false;
    vQueueDelete(g_voiceQueue);
    g_voiceQueue = nullptr;
    r->step = "audio_task";
    return false;
  }
  size_t h3 = heap_caps_get_free_size(kHeapCaps);
  r->queueBytes = static_cast<int>(h0 - h1);
  r->driverBytes = static_cast<int>(h1 - h2);
  r->taskBytes = static_cast<int>(h2 - h3);
  return true;
}

// Frees the engine after its task parked (loop). Order: task (parked, outside
// the driver), then the driver (i2s_stop, interrupt freed, DMA freed), then
// the queue (no task and no producer can touch it any more).
uint32_t freeEngine() {
  g_lastStackFree = static_cast<unsigned>(uxTaskGetStackHighWaterMark(g_task));
  vTaskDelete(g_task);
  g_task = nullptr;
  if (g_driverInstalled) {
    i2s_driver_uninstall(I2S_NUM_1);
    g_driverInstalled = false;
  }
  uint32_t dropped = 0;
  if (g_voiceQueue != nullptr) {
    dropped = static_cast<uint32_t>(uxQueueMessagesWaiting(g_voiceQueue));
    vQueueDelete(g_voiceQueue);
    g_voiceQueue = nullptr;
  }
  return dropped;
}

bool parkedNow() {
  portENTER_CRITICAL(&g_mux);
  bool p = g_parked;
  portEXIT_CRITICAL(&g_mux);
  return p;
}

// Bounded wait (loop) for the task to park; the higher-priority task runs
// whenever the loop sleeps.
bool waitParked(uint32_t ms) {
  uint32_t start = millis();
  for (;;) {
    if (parkedNow()) return true;
    if (millis() - start >= ms) return false;
    vTaskDelay(1);
  }
}

const char* ownerName(SoundI2s::ReleaseOwner o) {
  switch (o) {
    case SoundI2s::ReleaseOwner::kNone: return "none";
    case SoundI2s::ReleaseOwner::kBackgroundCheck: return "bg-check";
    case SoundI2s::ReleaseOwner::kManualCheck: return "manual-check";
    case SoundI2s::ReleaseOwner::kInstall: return "install";
  }
  return "?";
}

void tryAllocate(const char* reason) {
  AllocResult r;
  if (allocateEngine(&r, true)) {
    g_life = Life::kRunning;
    g_ready = true;
    publishVolume();
    Serial.printf("[AUDIO][RESUME] ok reason=%s heap: total=%d free=%u min=%u largest=%u\n", reason,
                  r.queueBytes + r.driverBytes + r.taskBytes, static_cast<unsigned>(heap_caps_get_free_size(kHeapCaps)),
                  static_cast<unsigned>(heap_caps_get_minimum_free_size(kHeapCaps)),
                  static_cast<unsigned>(heap_caps_get_largest_free_block(kHeapCaps)));
    return;
  }
  g_life = Life::kRetry;
  uint32_t now = millis();
  g_retryAtMs = now + kRetryIntervalMs;
  Serial.printf("[AUDIO][RESUME] FAILED reason=%s step=%s err=%d free=%u largest=%u retry_in=%lus (speaker off meanwhile)\n",
                reason, r.step, r.err, static_cast<unsigned>(heap_caps_get_free_size(kHeapCaps)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(kHeapCaps)),
                static_cast<unsigned long>(kRetryIntervalMs / 1000));
}

void serviceInit() {
  registerSoundBackend(toneBackend, toneSequenceBackend, stopBackend);
  AllocResult r;
  if (!allocateEngine(&r, false)) {
    initFailed(r.step, r.err);
    return;  // stays kDisabled: nothing allocated
  }
  g_life = Life::kRunning;
  g_ready = true;
  publishVolume();
  Serial.printf(
      "[AUDIO][INIT] OK single-owner TX rate=%lu bits=16 stereo(L=R) pins=%d/%d/%d dma=%dx%d autoclear=1 "
      "voiceQueue=%ux%u task=%luB core=%d prio=%u heap: queue=%d driver=%d task=%d total=%d free=%u min=%u "
      "largest=%u\n",
      static_cast<unsigned long>(kSampleRate), Pins::kMax98357Bclk, Pins::kMax98357Ws, Pins::kMax98357Din,
      kDmaBufCount, kDmaBufLen, static_cast<unsigned>(kVoiceQueueDepth), static_cast<unsigned>(sizeof(VoiceItem)),
      static_cast<unsigned long>(kTaskStackBytes), static_cast<int>(kTaskCore), static_cast<unsigned>(kTaskPriority),
      r.queueBytes, r.driverBytes, r.taskBytes, r.queueBytes + r.driverBytes + r.taskBytes,
      static_cast<unsigned>(heap_caps_get_free_size(kHeapCaps)),
      static_cast<unsigned>(heap_caps_get_minimum_free_size(kHeapCaps)),
      static_cast<unsigned>(heap_caps_get_largest_free_block(kHeapCaps)));
}

// Loop-side lifecycle work: retry a failed resume, and finish a release whose
// task parked only after the loop had given up waiting (STUCK).
void lifecycleTick(uint32_t now) {
  if (g_life == Life::kStuck && parkedNow()) {
    uint32_t dropped = freeEngine();
    g_life = Life::kRetry;
    g_retryAtMs = now;
    Serial.printf("[AUDIO][RELEASE] stuck task parked late: engine freed (dropped=%lu); re-allocating\n",
                  static_cast<unsigned long>(dropped));
  }
  if (g_life == Life::kRetry && g_owner == SoundI2s::ReleaseOwner::kNone &&
      static_cast<int32_t>(now - g_retryAtMs) >= 0) {
    tryAllocate("retry");
  }
}

// Arduino loop, every pass: publishes a volume change (one compare when
// unchanged), prints the audio task's end-of-source report if one is
// waiting, and a periodic memory line. Never touches I2S, never waits on
// the audio task, never wakes it.
uint32_t g_lastMemLogMs = 0;

void serviceTick() {
  lifecycleTick(millis());
  if (g_life == Life::kDisabled) return;
  if (g_ready) publishVolume();

  Report r;
  uint32_t queueFull, late;
  portENTER_CRITICAL(&g_mux);
  r = g_report;
  queueFull = g_queueFullDrops;
  late = g_lateDrops;
  if (r.pending) {
    g_report = {};
    g_queueFullDrops = 0;
    g_lateDrops = 0;
  }
  portEXIT_CRITICAL(&g_mux);
  uint32_t now = millis();
  bool memDue = g_lastMemLogMs == 0 || now - g_lastMemLogMs >= kMemLogIntervalMs;
  if (!r.pending && !memDue) return;
  g_lastMemLogMs = now == 0 ? 1 : now;
  unsigned stackFree =  // bytes on ESP-IDF; the last task's when released
      g_task != nullptr ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(g_task)) : g_lastStackFree;
  unsigned heapFree = static_cast<unsigned>(heap_caps_get_free_size(kHeapCaps));
  unsigned heapMin = static_cast<unsigned>(heap_caps_get_minimum_free_size(kHeapCaps));
  unsigned heapLargest = static_cast<unsigned>(heap_caps_get_largest_free_block(kHeapCaps));
  if (r.pending) {
    if (r.voice) {
      const char* end = r.why == End::kNatural ? (r.drained ? "drained" : "idle") : endName(r.why);
      Serial.printf(
          "[AUDIO][VOICE] src=%s sess=%lu id=%s end=%s reason=%s ms=%lu frames=%lu stale=%lu flushed=%lu "
          "contended=%lu late=%lu queueFull=%lu tonesDropped=%lu partial=%lu zero=%lu err=%lu unprinted=%lu "
          "stackFreeMin=%u heapFree=%u heapMin=%u heapLargest=%u\n",
          sourceName(r.session), static_cast<unsigned long>(r.session >> 2), r.label[0] ? r.label : "-", end, r.reason,
          static_cast<unsigned long>(r.ms), static_cast<unsigned long>(r.stats.voiceFrames),
          static_cast<unsigned long>(r.stats.staleFrames), static_cast<unsigned long>(r.stats.flushed),
          static_cast<unsigned long>(r.stats.contended), static_cast<unsigned long>(late),
          static_cast<unsigned long>(queueFull), static_cast<unsigned long>(r.stats.tonesDropped),
          static_cast<unsigned long>(r.stats.partialWrites), static_cast<unsigned long>(r.stats.zeroWrites),
          static_cast<unsigned long>(r.stats.writeErrors), static_cast<unsigned long>(r.overwritten), stackFree, heapFree,
          heapMin, heapLargest);
    } else {
      Serial.printf(
          "[AUDIO][TONE] end=%s ms=%lu stale=%lu late=%lu queueFull=%lu partial=%lu zero=%lu err=%lu unprinted=%lu "
          "stackFreeMin=%u heapFree=%u heapMin=%u heapLargest=%u\n",
          endName(r.why), static_cast<unsigned long>(r.ms), static_cast<unsigned long>(r.stats.staleFrames),
          static_cast<unsigned long>(late), static_cast<unsigned long>(queueFull),
          static_cast<unsigned long>(r.stats.partialWrites), static_cast<unsigned long>(r.stats.zeroWrites),
          static_cast<unsigned long>(r.stats.writeErrors), static_cast<unsigned long>(r.overwritten), stackFree, heapFree,
          heapMin, heapLargest);
    }
  } else {
    Serial.printf("[AUDIO][MEM] late=%lu stackFreeMin=%u heapFree=%u heapMin=%u heapLargest=%u\n",
                  static_cast<unsigned long>(late), stackFree, heapFree, heapMin, heapLargest);
  }
}

struct Registrar {
  Registrar() {
    AppService svc;
    svc.init = serviceInit;
    svc.tick = serviceTick;  // loop-side bookkeeping only; all audio work runs on the audio task
    registerAppService(svc);
  }
};
Registrar g_registrar;

}  // namespace

namespace SoundI2s {

uint32_t beginVoiceSession(VoiceSource source, const char* label) {
  uint32_t idx = static_cast<uint32_t>(source) & 3u;
  if (idx == 0) return 0;
  portENTER_CRITICAL(&g_mux);
  uint32_t token = (g_nextSessionSeq++ << 2) | idx;
  SessionSlot& slot = g_sessions[idx];
  slot.open = token;
  slot.labelToken = token;
  size_t i = 0;
  for (; label != nullptr && label[i] != '\0' && i < kSessionLabelLen - 1; i++) slot.label[i] = label[i];
  slot.label[i] = '\0';
  portEXIT_CRITICAL(&g_mux);
  if (g_ready) {
    Serial.printf("[AUDIO][SESSION] begin src=%s sess=%lu id=%s\n", sourceName(token),
                  static_cast<unsigned long>(token >> 2), label != nullptr && label[0] ? label : "-");
  }
  return token;
}

void endVoiceSession(uint32_t session, VoiceEnd how, const char* reason) {
  if (session == 0) return;
  bool cancel = how == VoiceEnd::kCancel;
  portENTER_CRITICAL(&g_mux);
  SessionSlot& slot = g_sessions[sessionIndex(session)];
  if (slot.open == session) slot.open = 0;
  slot.lastEnded = session;
  slot.lastCancelled = cancel;
  slot.lastReason = reason != nullptr ? reason : "-";
  if (cancel) {
    if (slot.minValid <= session) slot.minValid = session + 1;
    g_cancelGen++;
  }
  portEXIT_CRITICAL(&g_mux);
  if (!g_ready) return;
  Serial.printf("[AUDIO][SESSION] %s src=%s sess=%lu reason=%s\n", cancel ? "cancel" : "end", sourceName(session),
                static_cast<unsigned long>(session >> 2), reason != nullptr ? reason : "-");
  wakeAudioTask();  // drain: finish without waiting the hangover; cancel: flush now
}

bool submitVoiceFrame(uint32_t session, const int16_t* mono, size_t sampleCount, float volumeScale) {
  if (mono == nullptr || sampleCount == 0 || session == 0) return false;
  g_lastVoiceSubmitMs = millis() | 1;  // Radio is being heard (even while released)
  if (!g_ready) return false;
  portENTER_CRITICAL(&g_mux);
  bool open = g_sessions[sessionIndex(session)].open == session;
  if (!open) g_lateDrops++;  // after its end or cancel: never queued
  portEXIT_CRITICAL(&g_mux);
  if (!open) return false;
  size_t n = sampleCount < kVoiceFrameSamples ? sampleCount : kVoiceFrameSamples;
  VoiceItem item;
  item.enqueuedMs = millis();
  item.session = session;
  item.count = static_cast<uint16_t>(n);
  for (size_t i = 0; i < n; i++) {
    item.samples[i] = static_cast<int16_t>(static_cast<float>(mono[i]) * volumeScale);
  }
  bool queued = xQueueSend(g_voiceQueue, &item, 0) == pdTRUE;
  if (!queued) {
    portENTER_CRITICAL(&g_mux);
    g_queueFullDrops++;
    portEXIT_CRITICAL(&g_mux);
  }
  wakeAudioTask();
  return queued;
}

bool voiceRecentlyActive(uint32_t windowMs) {
  return g_lastVoiceSubmitMs != 0 && millis() - g_lastVoiceSubmitMs < windowMs;
}

bool release(ReleaseOwner owner, const char* reason) {
  if (owner == ReleaseOwner::kNone) return false;
  if (g_owner != ReleaseOwner::kNone) {
    Serial.printf("[AUDIO][RELEASE] refused owner=%s reason=%s: already released by %s\n", ownerName(owner), reason,
                  ownerName(g_owner));
    return false;
  }
  switch (g_life) {
    case Life::kDisabled:
    case Life::kReleased:
    case Life::kRetry:
      g_owner = owner;  // nothing allocated; a pending retry waits for this owner's resume
      Serial.printf("[AUDIO][RELEASE] owner=%s reason=%s: engine holds no memory\n", ownerName(owner), reason);
      return true;
    case Life::kStopping:
    case Life::kStuck:
      Serial.printf("[AUDIO][RELEASE] refused owner=%s reason=%s: audio task stuck\n", ownerName(owner), reason);
      return false;
    case Life::kRunning:
      break;
  }
  size_t before = heap_caps_get_free_size(kHeapCaps);
  g_ready = false;  // producers drop from here on (all of them run on this loop)
  g_life = Life::kStopping;
  portENTER_CRITICAL(&g_mux);
  g_shutdownRequested = true;
  g_shutdownCommitted = false;
  g_parked = false;
  portEXIT_CRITICAL(&g_mux);
  xTaskNotifyGive(g_task);

  if (!waitParked(kShutdownWaitMs)) {
    portENTER_CRITICAL(&g_mux);
    bool cancelled = !g_shutdownCommitted;
    if (cancelled) g_shutdownRequested = false;  // the task can no longer take it
    portEXIT_CRITICAL(&g_mux);
    if (cancelled) {
      g_life = Life::kRunning;
      g_ready = true;
      Serial.printf("[AUDIO][RELEASE] cancelled owner=%s reason=%s: no answer in %lu ms; engine kept\n",
                    ownerName(owner), reason, static_cast<unsigned long>(kShutdownWaitMs));
      return false;
    }
    if (!waitParked(kStuckWaitMs)) {  // taken but not parked: nothing may be freed
      g_life = Life::kStuck;
      Serial.printf("[AUDIO][RELEASE] STUCK owner=%s reason=%s: task took the request but did not park in %lu ms; "
                    "nothing freed, speaker off\n",
                    ownerName(owner), reason, static_cast<unsigned long>(kShutdownWaitMs + kStuckWaitMs));
      return false;
    }
  }
  uint32_t dropped = freeEngine();
  g_life = Life::kReleased;
  g_owner = owner;
  size_t after = heap_caps_get_free_size(kHeapCaps);
  Serial.printf("[AUDIO][RELEASE] ok owner=%s reason=%s freed=%d dropped=%lu stackFreeMin=%u free=%u largest=%u\n",
                ownerName(owner), reason, static_cast<int>(after - before), static_cast<unsigned long>(dropped),
                g_lastStackFree, static_cast<unsigned>(after),
                static_cast<unsigned>(heap_caps_get_largest_free_block(kHeapCaps)));
  return true;
}

void resume(ReleaseOwner owner, const char* reason) {
  if (owner == ReleaseOwner::kNone || owner != g_owner) {
    Serial.printf("[AUDIO][RESUME] ignored owner=%s reason=%s: release held by %s\n", ownerName(owner), reason,
                  ownerName(g_owner));
    return;
  }
  g_owner = ReleaseOwner::kNone;
  if (g_life == Life::kReleased || g_life == Life::kRetry) tryAllocate(reason);
}

}  // namespace SoundI2s
