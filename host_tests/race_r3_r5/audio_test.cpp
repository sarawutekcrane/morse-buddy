// HOST TEST (not production): the single-owner I2S TX audio engine.
//
// Unit under test: the ACTUAL src/core/sound_i2s.cpp (included into this
// translation unit so the test can drive its task loop and observe its
// state), with the ACTUAL sound_facade.cpp (priority/arbitration) and
// radio_audio.cpp (beginPlayback / playFrame / endPlayback -> the engine's
// voice sessions) linked in.
//
// The legacy ESP-IDF 4.4 TX driver is modelled after the shipped
// libdriver.a (see fake_audio/README.md): continuously cycling DMA ring,
// (count - 1)-entry free queue, i2s_write() copying into curr_ptr/rw_pos and
// blocking per buffer, EOF ISR memsetting each finished buffer when
// tx_desc_auto_clear is set, i2s_zero_dma_buffer() memsetting every buffer.
// The "speaker" is what the DMA actually clocks out.
//
// Modes:
//   manual            deterministic virtual clock; the test runs the real
//                     taskIteration() and schedules producer events (tone,
//                     stop, voice) at exact times, including inside blocked
//                     writes and between the task's decisions.
//   initfail=<step>   one init step fails (queue | install | pin | zero | task).
//   threads <ms>      real threads: the real audioTaskMain() on its own
//                     thread, a DMA thread, random producers on main (TSan).
//
// HOST ONLY: proves ordering, arbitration, blocking bounds, wake-up and
// silence logic against the driver model -- not ESP32 timing, real DMA
// behaviour, heap or stack figures (those are measured on Device A).

#include "core/sound_i2s.cpp"

#include <math.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/radio_audio.h"
#include "core/sleep.h"
#include "core/sound_facade.h"

// =============================================================================
// Test plumbing
// =============================================================================
static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond, ...)                                  \
  do {                                                    \
    g_checks++;                                           \
    if (!(cond)) {                                        \
      g_failures++;                                       \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);         \
      printf(__VA_ARGS__);                                \
      printf("\n");                                       \
    }                                                     \
  } while (0)

static bool g_threads = false;
static std::mutex g_logMutex;
static std::vector<std::string> g_log;
HostSerial Serial;
void hostSerialLine(const char* line) {
  std::lock_guard<std::mutex> lk(g_logMutex);
  g_log.push_back(line);
}
static size_t logMark() {
  std::lock_guard<std::mutex> lk(g_logMutex);
  return g_log.size();
}
// First log line after `from` containing every needle, or "" if none.
static std::string findLog(size_t from, std::initializer_list<const char*> needles) {
  std::lock_guard<std::mutex> lk(g_logMutex);
  for (size_t i = from; i < g_log.size(); i++) {
    bool all = true;
    for (const char* n : needles) all = all && g_log[i].find(n) != std::string::npos;
    if (all) return g_log[i];
  }
  return "";
}
static int countLog(size_t from, const char* needle) {
  std::lock_guard<std::mutex> lk(g_logMutex);
  int n = 0;
  for (size_t i = from; i < g_log.size(); i++) n += g_log[i].find(needle) != std::string::npos;
  return n;
}

// ---- Firmware collaborators ---------------------------------------------------
// Function-local: the registrars in sound_i2s.cpp (included above) and
// radio_audio.cpp run during static initialisation.
static std::vector<AppService>& services() {
  static std::vector<AppService> s;
  return s;
}
bool registerAppService(const AppService& service) {
  services().push_back(service);
  return true;
}
static void loopTicks() {
  for (auto& s : services()) if (s.tick) s.tick();
}
static std::atomic<uint8_t> g_volume{100};
namespace Settings {
uint8_t getSpeakerVolume() { return g_volume.load(); }
}  // namespace Settings
namespace Sleep {
void setInhibited(InhibitReason, bool) {}
}  // namespace Sleep
size_t heap_caps_get_free_size(uint32_t) { return 150000; }
size_t heap_caps_get_minimum_free_size(uint32_t) { return 120000; }
static size_t g_fakeLargest = 90000;  // resume tests shrink it
size_t heap_caps_get_largest_free_block(uint32_t) { return g_fakeLargest; }

// =============================================================================
// Clock, events (manual mode)
// =============================================================================
static uint64_t g_nowUs = 1000000;  // virtual; starts at t = 1 s
static std::chrono::steady_clock::time_point g_realStart = std::chrono::steady_clock::now();
uint32_t millis() {
  if (g_threads) {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - g_realStart)
                                     .count()) +
           1000;
  }
  return static_cast<uint32_t>(g_nowUs / 1000);
}
void delay(uint32_t) {}

static std::multimap<uint64_t, std::function<void()>> g_events;
// Lifecycle modelling (manual mode). The audio task outranks the Arduino loop:
// while the loop sleeps in vTaskDelay(), the task runs ("nested"); during that
// sleep no producer event or loop tick may run (the loop is busy waiting).
static bool g_inLoopWait = false;
static int g_taskOnStack = 0;     // the task's code is on the call stack (cannot be re-entered)
static bool g_taskFrozen = false;  // test: the task gets no CPU (starved / never reaches a check point)
static bool g_pauseTask = false;   // test: hand control back to the test after the current pass
static bool g_freezeOnZero = false;  // test: freeze the task inside its post-commit DMA zero
struct Blocked {};       // manual: the task blocks (unwinds to its runner)
static bool liveTask();  // an audio task exists (created, not deleted)
// The Arduino loop: every registered service tick runs every 2 ms of
// virtual time (manual mode) or every producer pass (threads mode).
static constexpr uint64_t kLoopPeriodUs = 2000;
static uint64_t g_nextLoopUs = 0;
static void loopTicks();
static bool g_inTask = false;       // manual: the audio task's code is running
static uint64_t g_spinWithoutTime = 0;
static void at(uint32_t msFromNow, std::function<void()> fn) { g_events.emplace(g_nowUs + msFromNow * 1000ull, fn); }

// =============================================================================
// Legacy I2S TX driver model
// =============================================================================
struct TxModel {
  bool installed = false;
  i2s_config_t cfg = {};
  i2s_pin_config_t pins = {};
  int count = 0;
  size_t bufBytes = 0;
  size_t frameBytes = 4;
  uint64_t periodUs = 16000;
  std::vector<std::vector<uint8_t>> bufs;
  std::deque<int> freeQ;
  int curr = -1;
  size_t rwPos = 0;
  int playing = 0;
  std::vector<uint8_t> snap;  // what the DMA clocks out for the buffer now playing
  uint64_t playStartUs = 0;
  bool dmaStalled = false;
  bool frozen = false;  // a scripted zero write pauses the DMA clock for its timeout
  size_t stallCursor = 0;  // play position inside the current buffer when the DMA stalled
  std::vector<int16_t> out;  // interleaved L,R as clocked out
  std::vector<uint64_t> outBufAtUs;  // start time of each clocked-out buffer
  // statistics / fault injection
  uint64_t writeCalls = 0, bytesAccepted = 0, zeroCalls = 0, maxDelayRemainderWrites = 0;
  uint64_t writesOutsideTask = 0, blockingInCritical = 0;
  int forceZero = 0, failNext = 0;
  size_t capPerCall = 0;  // 0 = none; else max bytes accepted per call (multiple of 4)
  std::mt19937 rng{12345};
  bool randomCap = false;
  int zeroDmaCalls = 0;
  int installs = 0;
  uint64_t writesWhileUninstalled = 0;
  int uninstallWithLiveTask = 0;
  uint64_t lastZeroDmaUs = 0;
  uint64_t lastDataWriteUs = 0;  // last accepted write with a timeout (audio data; pads use timeout 0)
  uint64_t dataBytes = 0;        // bytes accepted by writes with a timeout (audio data, not pads)
  int uninstalls = 0;
};
static TxModel g_tx;
static std::mutex g_txMutex;  // threads mode
static std::condition_variable g_txCv;
static bool g_rxInstalled = false;
static std::atomic<bool> g_shutdown{false};
struct TaskExit {};
static std::thread::id g_taskThread;
static bool g_taskCreated = false;
static thread_local int g_critDepth = 0;  // per thread: "this thread is inside a critical section"

static size_t playCursorBytes() {
  if (g_tx.periodUs == 0) return 0;
  if (g_tx.dmaStalled) return g_tx.stallCursor;
  uint64_t now = g_threads ? static_cast<uint64_t>(millis()) * 1000 : g_nowUs;
  uint64_t into = now > g_tx.playStartUs ? now - g_tx.playStartUs : 0;
  size_t frames = static_cast<size_t>(into * g_tx.bufBytes / g_tx.frameBytes / g_tx.periodUs);
  size_t b = frames * g_tx.frameBytes;
  return b > g_tx.bufBytes ? g_tx.bufBytes : b;
}

// Clock the DMA forward to time t (caller holds g_txMutex in threads mode).
static void dmaProcess(uint64_t t) {
  if (!g_tx.installed) return;
  while (!g_tx.dmaStalled && !g_tx.frozen && g_tx.playStartUs + g_tx.periodUs <= t) {
    const int16_t* s = reinterpret_cast<const int16_t*>(g_tx.snap.data());
    g_tx.out.insert(g_tx.out.end(), s, s + g_tx.bufBytes / 2);
    g_tx.outBufAtUs.push_back(g_tx.playStartUs);
    // EOF ISR (i2s_intr_handler_default): drop the oldest free buffer when
    // the queue is full, zero the finished buffer if auto-clear, queue it.
    int idx = g_tx.playing;
    if (static_cast<int>(g_tx.freeQ.size()) == g_tx.count - 1) g_tx.freeQ.pop_front();
    if (g_tx.cfg.tx_desc_auto_clear) std::fill(g_tx.bufs[idx].begin(), g_tx.bufs[idx].end(), 0);
    g_tx.freeQ.push_back(idx);
    g_tx.playing = (g_tx.playing + 1) % g_tx.count;
    g_tx.snap = g_tx.bufs[g_tx.playing];
    g_tx.playStartUs += g_tx.periodUs;
  }
}

// Manual mode: advance the virtual clock to t, running due events in order.
static void advanceTo(uint64_t t) {
  if (t > 900ull * 1000000ull) {  // far beyond any scripted test: the engine never settled
    printf("FAIL: virtual clock ran past 900 s -- the audio task never went idle\n");
    fflush(stdout);
    _exit(3);
  }
  if (g_inLoopWait) {  // the loop is inside vTaskDelay(): only the DMA clock moves
    dmaProcess(t);
    if (t > g_nowUs) {
      g_nowUs = t;
      g_spinWithoutTime = 0;
    }
    return;
  }
  for (;;) {
    uint64_t next = g_events.empty() ? UINT64_MAX : g_events.begin()->first;
    if (g_nextLoopUs != 0 && g_nextLoopUs <= t && g_nextLoopUs <= next) {
      dmaProcess(g_nextLoopUs);
      if (g_nextLoopUs > g_nowUs) {
        g_nowUs = g_nextLoopUs;
        g_spinWithoutTime = 0;
      }
      g_nextLoopUs += kLoopPeriodUs;
      bool saved = g_inTask;
      g_inTask = false;
      loopTicks();
      g_inTask = saved;
      continue;
    }
    if (next > t) {
      dmaProcess(t);
      if (t > g_nowUs) {
        g_nowUs = t;
        g_spinWithoutTime = 0;
      }
      return;
    }
    dmaProcess(next);
    if (next > g_nowUs) {
      g_nowUs = next;
      g_spinWithoutTime = 0;
    }
    auto fn = g_events.begin()->second;
    g_events.erase(g_events.begin());
    bool saved = g_inTask;
    g_inTask = false;  // producer code runs on the "Arduino loop"
    fn();
    g_inTask = saved;
  }
}

// Scripted DMA stall/resume (hypothetical hardware fault): the play
// position freezes inside the current buffer and continues from there.
static void stallDma() {
  g_tx.stallCursor = playCursorBytes();
  g_tx.dmaStalled = true;
}
static void resumeDma() {
  g_tx.dmaStalled = false;
  g_tx.playStartUs = g_nowUs - static_cast<uint64_t>(g_tx.stallCursor / g_tx.frameBytes) * 1000000ull / 16000;
}
static thread_local bool t_onAudioTask = false;
static bool onAudioTask() { return g_threads ? t_onAudioTask : g_inTask; }

esp_err_t i2s_driver_install(i2s_port_t port, const i2s_config_t* config, int, void*) {
  if (port == I2S_NUM_0) {
    g_rxInstalled = true;
    return ESP_OK;
  }
  extern bool g_failInstall;
  if (g_failInstall) return ESP_ERR_NO_MEM;
  std::unique_lock<std::mutex> lk(g_txMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (g_tx.installed) {
    printf("FAIL: TX driver installed twice\n");
    g_failures++;
  }
  // A fresh driver (DMA ring, queue, writer position); the test's speaker
  // output, statistics and fault settings carry over a release/resume.
  TxModel keep = std::move(g_tx);
  g_tx = TxModel{};
  g_tx.out = std::move(keep.out);
  g_tx.outBufAtUs = std::move(keep.outBufAtUs);
  g_tx.writeCalls = keep.writeCalls;
  g_tx.bytesAccepted = keep.bytesAccepted;
  g_tx.zeroCalls = keep.zeroCalls;
  g_tx.maxDelayRemainderWrites = keep.maxDelayRemainderWrites;
  g_tx.writesOutsideTask = keep.writesOutsideTask;
  g_tx.blockingInCritical = keep.blockingInCritical;
  g_tx.forceZero = keep.forceZero;
  g_tx.failNext = keep.failNext;
  g_tx.capPerCall = keep.capPerCall;
  g_tx.randomCap = keep.randomCap;
  g_tx.zeroDmaCalls = keep.zeroDmaCalls;
  g_tx.lastZeroDmaUs = keep.lastZeroDmaUs;
  g_tx.lastDataWriteUs = keep.lastDataWriteUs;
  g_tx.dataBytes = keep.dataBytes;
  g_tx.uninstalls = keep.uninstalls;
  g_tx.installs = keep.installs + 1;
  g_tx.uninstallWithLiveTask = keep.uninstallWithLiveTask;
  g_tx.installed = true;
  g_tx.cfg = *config;
  g_tx.count = config->dma_buf_count;
  g_tx.frameBytes = config->channel_format == I2S_CHANNEL_FMT_RIGHT_LEFT ? 4 : 2;
  g_tx.bufBytes = static_cast<size_t>(config->dma_buf_len) * g_tx.frameBytes;
  g_tx.periodUs = static_cast<uint64_t>(config->dma_buf_len) * 1000000ull / config->sample_rate;
  g_tx.bufs.assign(g_tx.count, std::vector<uint8_t>(g_tx.bufBytes, 0));  // heap_caps_calloc
  g_tx.snap = g_tx.bufs[0];
  g_tx.playStartUs = g_threads ? static_cast<uint64_t>(millis()) * 1000 : g_nowUs;
  return ESP_OK;
}
esp_err_t i2s_driver_uninstall(i2s_port_t port) {
  std::unique_lock<std::mutex> lk(g_txMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (port == I2S_NUM_1) {
    if (liveTask()) g_tx.uninstallWithLiveTask++;
    g_tx.installed = false;
    g_tx.uninstalls++;
  }
  return ESP_OK;
}
bool g_failPin = false, g_failZero = false, g_failInstall = false, g_failQueue = false, g_failTask = false;
esp_err_t i2s_set_pin(i2s_port_t port, const i2s_pin_config_t* pins) {
  if (port == I2S_NUM_1) {
    if (g_failPin) return ESP_FAIL;
    g_tx.pins = *pins;
  }
  return ESP_OK;
}
esp_err_t i2s_read(i2s_port_t, void*, size_t, size_t* bytesRead, TickType_t) {
  *bytesRead = 0;
  return ESP_OK;
}

static void copyIntoCurr(const uint8_t* src, size_t n) {
  memcpy(g_tx.bufs[g_tx.curr].data() + g_tx.rwPos, src, n);
  if (g_tx.curr == g_tx.playing) {  // the DMA is clocking this buffer out: bytes past its cursor still play
    size_t cursor = playCursorBytes();
    for (size_t i = 0; i < n; i++) {
      if (g_tx.rwPos + i >= cursor) g_tx.snap[g_tx.rwPos + i] = src[i];
    }
  }
  g_tx.rwPos += n;
}

static std::function<void(size_t, TickType_t)> g_onWrite;  // manual: called (as loop code) at each i2s_write
static std::function<void()> g_onBlock;                   // manual: called (as loop code) when a write starts waiting
static std::function<void()> g_onFreeze;                  // manual: called (as loop code) inside a scripted zero write

esp_err_t i2s_write(i2s_port_t port, const void* srcv, size_t size, size_t* written, TickType_t ticks) {
  *written = 0;
  if (port != I2S_NUM_1) return ESP_ERR_INVALID_ARG;
  if (g_threads) {
    std::unique_lock<std::mutex> lk(g_txMutex);
    if (g_shutdown) throw TaskExit{};
    if (!g_tx.installed) return ESP_ERR_INVALID_ARG;
    g_tx.writeCalls++;
    if (!onAudioTask()) g_tx.writesOutsideTask++;
    const uint8_t* src = static_cast<const uint8_t*>(srcv);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ticks == portMAX_DELAY ? 100000 : ticks);
    size_t done = 0;
    while (done < size) {
      if (g_tx.curr < 0 || g_tx.rwPos == g_tx.bufBytes) {
        while (g_tx.freeQ.empty()) {
          if (g_shutdown) throw TaskExit{};
          if (ticks == 0 || g_txCv.wait_until(lk, deadline) == std::cv_status::timeout) {
            if (g_tx.freeQ.empty()) goto out_t;
          }
        }
        g_tx.curr = g_tx.freeQ.front();
        g_tx.freeQ.pop_front();
        g_tx.rwPos = 0;
      }
      size_t n = std::min(size - done, g_tx.bufBytes - g_tx.rwPos);
      copyIntoCurr(src + done, n);
      done += n;
    }
  out_t:
    *written = done;
    g_tx.bytesAccepted += done;
    if (done == 0) g_tx.zeroCalls++;
    return ESP_OK;
  }

  // ---- manual (virtual clock) ----
  if (g_onWrite) {
    auto hook = g_onWrite;
    bool saved = g_inTask;
    g_inTask = false;
    hook(size, ticks);
    g_inTask = saved;
  }
  if (!g_tx.installed) {
    g_tx.writesWhileUninstalled++;
    return ESP_ERR_INVALID_ARG;
  }
  g_tx.writeCalls++;
  if (++g_spinWithoutTime > 20000) {
    printf("FAIL: i2s_write called in a loop without time passing (spin)\n");
    fflush(stdout);
    _exit(3);
  }
  if (liveTask() && !onAudioTask()) g_tx.writesOutsideTask++;
  if (g_critDepth != 0) g_tx.blockingInCritical++;
  if (g_tx.failNext > 0) {
    g_tx.failNext--;
    return ESP_FAIL;
  }
  uint64_t deadline = (ticks == portMAX_DELAY) ? UINT64_MAX : g_nowUs + static_cast<uint64_t>(ticks) * 1000;
  bool needsBuffer = g_tx.curr < 0 || g_tx.rwPos == g_tx.bufBytes;
  if (g_tx.forceZero > 0 && needsBuffer && g_tx.freeQ.empty() && ticks != 0 && ticks != portMAX_DELAY) {
    // Scripted: the ring is full and no buffer comes free within the timeout
    // (the only way the real driver returns zero bytes with a timeout).
    // Modelled as the DMA clock pausing for the timeout: the output stream
    // stays continuous, the writer just makes no progress.
    g_tx.forceZero--;
    if (g_onFreeze) {
      auto hook = g_onFreeze;
      g_onFreeze = nullptr;
      bool saved = g_inTask;
      g_inTask = false;
      hook();
      g_inTask = saved;
    }
    uint64_t frozenAt = g_nowUs;
    g_tx.frozen = true;
    advanceTo(deadline);
    g_tx.frozen = false;
    g_tx.playStartUs += g_nowUs - frozenAt;
    g_tx.zeroCalls++;
    return ESP_OK;
  }
  size_t cap = size;
  if (g_tx.randomCap && size > 4) {
    cap = 4 * (1 + g_tx.rng() % (size / 4));
  } else if (g_tx.capPerCall != 0 && g_tx.capPerCall < size) {
    cap = g_tx.capPerCall;
  }
  const uint8_t* src = static_cast<const uint8_t*>(srcv);
  size_t done = 0;
  while (done < cap) {
    if (g_tx.curr < 0 || g_tx.rwPos == g_tx.bufBytes) {
      while (g_tx.freeQ.empty()) {
        if (ticks == 0 || g_nowUs >= deadline) goto out;
        if (g_onBlock) {
          auto hook = g_onBlock;
          bool saved = g_inTask;
          g_inTask = false;
          hook();
          g_inTask = saved;
        }
        if (ticks == portMAX_DELAY && g_tx.dmaStalled && g_events.empty()) {
          printf("FAIL: i2s_write(portMAX_DELAY) would block forever on a stalled DMA\n");
          g_failures++;
          goto out;
        }
        advanceTo(std::min(deadline, g_nowUs + 1000));
      }
      g_tx.curr = g_tx.freeQ.front();
      g_tx.freeQ.pop_front();
      g_tx.rwPos = 0;
    }
    size_t n = std::min(cap - done, g_tx.bufBytes - g_tx.rwPos);
    copyIntoCurr(src + done, n);
    done += n;
  }
out:
  *written = done;
  g_tx.bytesAccepted += done;
  if (done == 0) g_tx.zeroCalls++;
  if (done > 0 && ticks != 0) {
    g_tx.lastDataWriteUs = g_nowUs;
    g_tx.dataBytes += done;
  }
  return ESP_OK;
}

esp_err_t i2s_zero_dma_buffer(i2s_port_t port) {
  if (port != I2S_NUM_1) return ESP_OK;
  std::unique_lock<std::mutex> lk(g_txMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (g_failZero) return ESP_FAIL;
  if (g_freezeOnZero && g_inTask && !g_threads) {  // test: the task never gets past its post-commit zero
    g_freezeOnZero = false;
    g_taskFrozen = true;
    throw Blocked{};
  }
  if (liveTask() && !onAudioTask()) g_tx.writesOutsideTask++;
  g_tx.zeroDmaCalls++;
  g_tx.lastZeroDmaUs = g_nowUs;
  if (g_tx.curr >= 0 && (g_tx.bufBytes - g_tx.rwPos) % 4 != 0) g_tx.maxDelayRemainderWrites++;
  for (auto& b : g_tx.bufs) std::fill(b.begin(), b.end(), 0);
  size_t cursor = playCursorBytes();  // the rest of the buffer being clocked out is now silent
  for (size_t i = cursor; i < g_tx.snap.size(); i++) g_tx.snap[i] = 0;
  return ESP_OK;
}

// =============================================================================
// FreeRTOS model
// =============================================================================
struct HostQueue {
  UBaseType_t length;
  UBaseType_t itemSize;
  std::deque<std::vector<uint8_t>> items;
};
struct HostTask {
  TaskFunction_t fn;
  void* arg;
  uint32_t stackBytes;
  UBaseType_t priority;
  BaseType_t core;
  uint32_t count = 0;
  bool deleted = false;
  std::thread thread;
};
static std::vector<HostTask*> g_allTasks;
static int g_liveTasks = 0;
static bool g_newTask = false;  // manual: a task was created; the runner starts a fresh engine for it
static thread_local HostTask* t_self = nullptr;  // threads: the task this thread runs
static std::mutex g_rtosMutex;  // threads mode: queues + notification
static std::condition_variable g_notifyCv;
static std::recursive_mutex g_critMutex;
static int g_liveQueues = 0;
static HostTask* g_hostTask = nullptr;
static uint64_t g_takeCalls = 0, g_blockForever = 0, g_gives = 0;

void hostEnterCritical(portMUX_TYPE*) {
  if (g_threads) g_critMutex.lock();
  g_critDepth++;
}
void hostExitCritical(portMUX_TYPE*) {
  g_critDepth--;
  if (g_threads) g_critMutex.unlock();
}

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t itemSize) {
  if (g_failQueue) return nullptr;
  g_liveQueues++;
  return new HostQueue{length, itemSize, {}};
}
void vQueueDelete(QueueHandle_t q) {
  g_liveQueues--;
  delete q;
}
static uint64_t g_sendWithTimeout = 0;
BaseType_t xQueueSend(QueueHandle_t q, const void* item, TickType_t ticks) {
  std::unique_lock<std::mutex> lk(g_rtosMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (ticks != 0) g_sendWithTimeout++;
  if (g_critDepth != 0) g_tx.blockingInCritical++;
  if (q->items.size() >= q->length) return pdFALSE;
  const uint8_t* p = static_cast<const uint8_t*>(item);
  q->items.emplace_back(p, p + q->itemSize);
  return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void* item, TickType_t) {
  std::unique_lock<std::mutex> lk(g_rtosMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (q->items.empty()) return pdFALSE;
  memcpy(item, q->items.front().data(), q->itemSize);
  q->items.pop_front();
  return pdTRUE;
}
BaseType_t xQueuePeek(QueueHandle_t q, void* item, TickType_t) {
  std::unique_lock<std::mutex> lk(g_rtosMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (q->items.empty()) return pdFALSE;
  memcpy(item, q->items.front().data(), q->itemSize);
  return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) {
  std::unique_lock<std::mutex> lk(g_rtosMutex, std::defer_lock);
  if (g_threads) lk.lock();
  return static_cast<UBaseType_t>(q->items.size());
}

static void taskThreadMain(HostTask* t) {
  t_self = t;
  t_onAudioTask = true;
  g_taskThread = std::this_thread::get_id();
  try {
    t->fn(t->arg);
  } catch (TaskExit&) {
  }
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char*, uint32_t stackBytes, void* arg,
                                   UBaseType_t priority, TaskHandle_t* handle, BaseType_t core) {
  if (g_failTask) return pdFALSE;
  HostTask* t = new HostTask();
  t->fn = fn;
  t->arg = arg;
  t->stackBytes = stackBytes;
  t->priority = priority;
  t->core = core;
  g_hostTask = t;
  *handle = t;
  g_taskCreated = true;
  g_allTasks.push_back(t);
  g_liveTasks++;
  g_newTask = true;
  if (g_threads) {
    std::lock_guard<std::mutex> lk(g_rtosMutex);  // publish g_taskThread before any check uses it
    t->thread = std::thread(taskThreadMain, t);
  }
  return pdPASS;
}
BaseType_t xTaskNotifyGive(TaskHandle_t task) {
  if (task == nullptr) {
    printf("FAIL: xTaskNotifyGive(nullptr)\n");
    g_failures++;
    return pdFALSE;
  }
  std::unique_lock<std::mutex> lk(g_rtosMutex, std::defer_lock);
  if (g_threads) lk.lock();
  task->count++;
  g_gives++;
  if (g_threads) g_notifyCv.notify_all();
  return pdPASS;
}

// Manual mode: the engine under test (the real audioTaskMain() owns one in
// threads mode; manual mode drives taskIteration() on this one).
static Engine g_E;
static bool liveTask() { return g_hostTask != nullptr && !g_hostTask->deleted; }

static bool pendingWork() {
  return g_req.gen != g_E.seenGen || (g_voiceQueue != nullptr && !g_voiceQueue->items.empty());
}

void vTaskDelete(TaskHandle_t t) {
  if (t == nullptr) return;  // self-deletion is not used by the engine
  std::unique_lock<std::mutex> lk(g_rtosMutex, std::defer_lock);
  if (g_threads) lk.lock();
  if (t->deleted) {
    printf("FAIL: task deleted twice\n");
    g_failures++;
    return;
  }
  t->deleted = true;
  g_liveTasks--;
  if (g_threads) g_notifyCv.notify_all();
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks) {
  HostTask* t = g_threads ? t_self : g_hostTask;
  if (g_threads) {
    std::unique_lock<std::mutex> lk(g_rtosMutex);
    g_takeCalls++;
    auto ready = [&] { return t->count > 0 || g_shutdown || t->deleted; };
    if (ticks == portMAX_DELAY) {
      g_blockForever++;
      g_notifyCv.wait(lk, ready);
    } else if (ticks > 0) {
      g_notifyCv.wait_for(lk, std::chrono::milliseconds(ticks), ready);
    }
    if (g_shutdown || t->deleted) throw TaskExit{};
    uint32_t c = t->count;
    if (clear) t->count = 0;
    else if (c) t->count--;
    return c;
  }
  g_takeCalls++;
  if (++g_spinWithoutTime > 20000) {
    printf("FAIL: audio task spins without time passing (busy polling)\n");
    g_failures++;
    throw Blocked{};
  }
  auto take = [&] {
    uint32_t c = t->count;
    if (clear) t->count = 0;
    else if (c) t->count--;
    return c;
  };
  if (t->count) return take();
  if (ticks == 0) return 0;
  if (g_inLoopWait) throw Blocked{};  // nested run: the task blocks; the loop's sleep goes on
  if (ticks == portMAX_DELAY) {
    while (t->count == 0) {
      if (g_events.empty()) {
        g_blockForever++;
        if (pendingWork()) {
          printf("FAIL: lost wake-up -- audio task blocked forever with pending work (gen %u seen %u, queued %zu)\n",
                 static_cast<unsigned>(g_req.gen), static_cast<unsigned>(g_E.seenGen),
                 g_voiceQueue ? g_voiceQueue->items.size() : static_cast<size_t>(0));
          g_failures++;
        }
        throw Blocked{};
      }
      advanceTo(g_events.begin()->first);
    }
    return take();
  }
  uint64_t deadline = g_nowUs + static_cast<uint64_t>(ticks) * 1000;
  while (t->count == 0 && g_nowUs < deadline) advanceTo(std::min(deadline, g_nowUs + 1000));
  return t->count ? take() : 0;
}
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t) { return 4321; }

static bool taskRunnable() {
  return g_hostTask != nullptr && !g_hostTask->deleted && !g_taskFrozen && !g_parked;
}
static void startNewTaskIfNeeded() {  // what audioTaskMain() does before its loop
  if (!g_newTask) return;
  g_newTask = false;
  g_E = Engine{};
  engineStart(g_E);
}
// The loop sleeps (vTaskDelay): the higher-priority task runs until it blocks.
static void runTaskNested() {
  if (!taskRunnable() || g_taskOnStack > 0) return;  // no task, or it is mid-call further up the stack
  startNewTaskIfNeeded();
  bool saved = g_inTask;
  g_taskOnStack++;
  try {
    for (int i = 0; i < 1000 && taskRunnable(); i++) {
      g_inTask = true;
      taskIteration(g_E);
    }
  } catch (Blocked&) {
  }
  g_taskOnStack--;
  g_inTask = saved;
}
// manual: called after each loop vTaskDelay() step -- something the audio task
// (another core) does while the loop waits, e.g. finishing a late park.
static std::function<void()> g_duringLoopDelay;
void vTaskDelay(TickType_t ticks) {
  if (g_threads) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ticks));
    return;
  }
  bool saved = g_inLoopWait;
  g_inLoopWait = true;
  runTaskNested();
  advanceTo(g_nowUs + static_cast<uint64_t>(ticks) * 1000);
  g_inLoopWait = saved;
  if (g_duringLoopDelay) g_duringLoopDelay();
}

// Runs the audio task (manual) until it would block forever with no producer
// event left; then all scheduled time has elapsed. With no runnable task
// (released, parked, frozen) the scheduled events still run.
static void runAll() {
  for (;;) {
    if (!taskRunnable()) {
      while (!g_events.empty() && !taskRunnable()) advanceTo(g_events.begin()->first);
      if (!taskRunnable()) return;
    }
    startNewTaskIfNeeded();
    g_taskOnStack++;
    try {
      for (;;) {
        g_inTask = true;
        taskIteration(g_E);
        g_inTask = false;
        if (g_pauseTask) {
          g_pauseTask = false;
          g_taskOnStack--;
          return;
        }
        if (!taskRunnable()) break;
      }
    } catch (Blocked&) {
      g_inTask = false;
      if (taskRunnable()) {
        g_taskOnStack--;
        return;
      }
    }
    g_taskOnStack--;
  }
}
// Lets scheduled events run and the DMA clock out until `ms` from now.
static void runFor(uint32_t ms) {
  at(ms, [] {});
  runAll();
}

// =============================================================================
// Signal helpers
// =============================================================================
static std::vector<int16_t> monoOut(bool* lrEqual) {
  std::vector<int16_t> m;
  *lrEqual = true;
  for (size_t i = 0; i + 1 < g_tx.out.size(); i += 2) {
    if (g_tx.out[i] != g_tx.out[i + 1]) *lrEqual = false;
    m.push_back(g_tx.out[i]);
  }
  return m;
}
static void resetSpeaker() {
  g_tx.out.clear();
  g_tx.outBufAtUs.clear();
  g_tx.forceZero = 0;  // unused scripted faults never leak into the next test
  g_tx.failNext = 0;
  g_tx.randomCap = false;
  g_pauseTask = false;  // a pause scheduled by an earlier test never leaks into this one
}
// Bit-exact reference for the engine's tone generator.
static std::vector<int16_t> refTone(uint16_t f, std::vector<uint16_t> durs, uint8_t volPercent) {
  std::vector<int16_t> r;
  float volume = volPercent / 100.0f;
  float phase = 0.0f;
  float inc = kTwoPi * static_cast<float>(f) / static_cast<float>(kSampleRate);
  for (size_t seg = 0; seg < durs.size(); seg++) {
    bool gap = seg % 2 == 1;
    uint32_t n = static_cast<uint32_t>(durs[seg]) * kSampleRate / 1000;
    for (uint32_t i = 0; i < n; i++) {
      int16_t s = 0;
      if (!gap && f != 0) {
        s = static_cast<int16_t>(sinf(phase) * kAmplitude * volume);
        phase += inc;
        if (phase >= kTwoPi) phase -= kTwoPi;
      }
      r.push_back(s);
    }
  }
  return r;
}
static long firstNonZero(const std::vector<int16_t>& v, size_t from = 0) {
  for (size_t i = from; i < v.size(); i++) if (v[i] != 0) return static_cast<long>(i);
  return -1;
}
static long lastNonZero(const std::vector<int16_t>& v) {
  for (size_t i = v.size(); i-- > 0;) if (v[i] != 0) return static_cast<long>(i);
  return -1;
}
// The speaker played exactly `ref` once (contiguously), and silence elsewhere.
static bool playedExactly(const std::vector<int16_t>& out, const std::vector<int16_t>& ref, long* startOut = nullptr) {
  long f = firstNonZero(out), rf = firstNonZero(ref);
  if (f < 0 || rf < 0 || f < rf) return false;
  size_t start = static_cast<size_t>(f - rf);
  if (start + ref.size() > out.size()) return false;
  for (size_t i = 0; i < ref.size(); i++) if (out[start + i] != ref[i]) return false;
  for (size_t i = start + ref.size(); i < out.size(); i++) if (out[i] != 0) return false;
  if (startOut) *startOut = static_cast<long>(start);
  return true;
}
// out[0..end) is (silence +) a prefix of ref (+ silence): nothing but ref's
// own samples, in order, from its first sample.
static bool prefixOf(const std::vector<int16_t>& out, size_t end, const std::vector<int16_t>& ref, size_t* playedLen) {
  long f = firstNonZero(out);
  if (f < 0 || static_cast<size_t>(f) >= end) {
    *playedLen = 0;
    return true;
  }
  long rf = firstNonZero(ref);
  if (f < rf) return false;
  size_t start = static_cast<size_t>(f - rf);
  size_t last = start;
  for (size_t i = start; i < end; i++) if (out[i] != 0) last = i;
  for (size_t i = start; i <= last; i++) {
    if (i - start >= ref.size() || out[i] != ref[i - start]) return false;
  }
  *playedLen = last - start + 1;
  return true;
}

static constexpr int16_t kVoiceBase = 5000;  // voice test samples: 5000.., tones stay within +-3000
// The playback session the generic voice tests use (opened on first use;
// tests that exercise session lifecycles manage their own).
static uint32_t g_sess = 0;
static uint32_t curSession() {
  if (g_sess == 0) g_sess = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "TEST-SESSION");
  return g_sess;
}
static void voiceFrame(int k, int16_t* s, size_t n = 320) {
  for (size_t i = 0; i < n; i++) s[i] = static_cast<int16_t>(kVoiceBase + k * 320 + static_cast<int>(i));
}
static void submitFrameAt(uint32_t ms, int k) {
  at(ms, [k] {
    int16_t s[320];
    voiceFrame(k, s);
    RadioAudio::playFrame(curSession(), s, 320);
  });
}
// Voice samples in the output: strictly consecutive within frames; returns
// the list of frame numbers heard, in order (each must be complete).
static bool voiceFramesHeard(const std::vector<int16_t>& out, std::vector<int>* frames, std::string* why) {
  long prev = -1;
  size_t run = 0;
  for (size_t i = 0; i < out.size(); i++) {
    int v = out[i];
    if (v < kVoiceBase) continue;
    long idx = v - kVoiceBase;
    if (prev >= 0 && idx <= prev) {
      *why = "voice sample repeated or reordered at " + std::to_string(i);
      return false;
    }
    if (idx % 320 == 0) {
      if (run != 0) {
        *why = "frame cut short before " + std::to_string(i);
        return false;
      }
      frames->push_back(static_cast<int>(idx / 320));
    } else if (prev < 0 || idx != prev + 1) {
      *why = "voice frame entered mid-way or skipped samples at " + std::to_string(i);
      return false;
    }
    run = (idx % 320 == 319) ? 0 : run + 1;
    prev = idx;
  }
  if (run != 0) {
    *why = "last voice frame incomplete";
    return false;
  }
  return true;
}

// Frame k of a session whose token is read when the event fires.
static void sessionFrameAt(uint32_t ms, const uint32_t* token, int k) {
  at(ms, [token, k] {
    int16_t s[320];
    voiceFrame(k, s);
    RadioAudio::playFrame(*token, s, 320);
  });
}
// Like voiceFramesHeard(), but the last frame heard may be cut short (a
// cancel silences mid-frame); everything heard is still in order.
static bool voiceFramesHeardCut(const std::vector<int16_t>& out, std::vector<int>* frames, long* lastIdx,
                                std::string* why) {
  long prev = -1;
  for (size_t i = 0; i < out.size(); i++) {
    int v = out[i];
    if (v < kVoiceBase) continue;
    long idx = v - kVoiceBase;
    if (prev >= 0 && idx <= prev) {
      *why = "voice sample repeated or reordered at " + std::to_string(i);
      return false;
    }
    if (idx % 320 == 0) frames->push_back(static_cast<int>(idx / 320));
    else if (prev < 0 || idx != prev + 1) {
      if (prev < 0 || idx / 320 == prev / 320) {
        *why = "voice frame entered mid-way at " + std::to_string(i);
        return false;
      }
    }
    prev = idx;
  }
  *lastIdx = prev;
  return true;
}
static long lastVoiceSample(const std::vector<int16_t>& out) {
  for (size_t i = out.size(); i-- > 0;) if (out[i] >= kVoiceBase) return static_cast<long>(i);
  return -1;
}

static void expectQuiescent(const char* name) {
  CHECK(g_E.src == Src::kNone, "%s: engine idle at the end", name);
  CHECK(g_E.pendBytes == 0, "%s: no pending PCM left", name);
  CHECK(g_E.dmaPos == 0, "%s: writer left on a DMA-buffer boundary (dmaPos=%zu)", name, g_E.dmaPos);
  CHECK(g_tx.rwPos == g_tx.bufBytes || g_tx.curr < 0, "%s: driver rw_pos at the buffer end (%zu)", name, g_tx.rwPos);
  CHECK(g_tx.writesOutsideTask == 0, "%s: every TX write/zero came from the audio task", name);
  CHECK(g_tx.blockingInCritical == 0, "%s: nothing blocking inside a critical section", name);
  CHECK(g_tx.maxDelayRemainderWrites == 0, "%s: i2s_zero_dma_buffer never needed its portMAX_DELAY write", name);
  CHECK(g_sendWithTimeout == 0, "%s: producers never block on the voice queue", name);
}

// =============================================================================
// Manual-mode tests
// =============================================================================
static void testInit() {
  size_t m = logMark();
  g_fakeLargest = 2000;  // boot init keeps Round 3's behaviour: no largest-block pre-check (resume only)
  for (auto& s : services()) if (s.init) s.init();
  g_fakeLargest = 90000;
  g_nextLoopUs = g_nowUs + kLoopPeriodUs;
  CHECK(g_ready, "init: engine ready");
  CHECK(findLog(m, {"largest_block"}) == "", "init: boot init not gated by the resume-only largest-block check");
  CHECK(g_tx.installed, "init: TX driver installed");
  CHECK(g_tx.cfg.mode == static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX), "init: master TX");
  CHECK(g_tx.cfg.sample_rate == 16000 && g_tx.cfg.bits_per_sample == I2S_BITS_PER_SAMPLE_16BIT, "init: 16 kHz 16-bit");
  CHECK(g_tx.cfg.channel_format == I2S_CHANNEL_FMT_RIGHT_LEFT, "init: stereo RIGHT_LEFT");
  CHECK(g_tx.cfg.communication_format == I2S_COMM_FORMAT_STAND_I2S, "init: STAND_I2S");
  CHECK(g_tx.cfg.tx_desc_auto_clear, "init: tx_desc_auto_clear");
  CHECK(g_tx.cfg.dma_buf_count == 4 && g_tx.cfg.dma_buf_len == 256, "init: DMA 4 x 256");
  CHECK(g_tx.pins.bck_io_num == 19 && g_tx.pins.ws_io_num == 22 && g_tx.pins.data_out_num == 5 &&
            g_tx.pins.data_in_num == I2S_PIN_NO_CHANGE,
        "init: MAX98357A pins 19/22/5 unchanged");
  CHECK(g_tx.zeroDmaCalls == 1, "init: DMA zeroed once at init");
  CHECK(g_hostTask && g_hostTask->priority == 2 && g_hostTask->core == 1 && g_hostTask->stackBytes == 4096,
        "init: audio task prio 2, core 1, 4096 B stack");
  CHECK(!g_rxInstalled, "init: the INMP441 port (I2S_NUM_0) is not touched by the speaker engine");
  CHECK(findLog(m, {"[AUDIO][INIT] OK", "stereo(L=R)", "pins=19/22/5", "dma=4x256", "autoclear=1", "heap: queue="}) != "",
        "init: OK log line with pins and per-allocation heap figures");
  bool found = false;
  for (auto& s : services()) found = found || (s.init == serviceInit && s.tick == serviceTick);
  CHECK(found, "init: the speaker engine's loop tick is registered");
  // The loop tick is bookkeeping only: no I2S work, no wake-ups, no waiting.
  uint64_t w0 = g_tx.writeCalls, g0 = g_gives;
  int z0 = g_tx.zeroDmaCalls;
  for (int i = 0; i < 1000; i++) serviceTick();
  g_volume = 40;
  serviceTick();
  g_volume = 100;
  serviceTick();
  CHECK(g_tx.writeCalls == w0 && g_tx.zeroDmaCalls == z0 && g_gives == g0,
        "init: the loop tick never touches I2S or wakes the task (volume changes included)");
  runFor(50);  // idle: the task blocks forever, no writes
  CHECK(g_tx.writeCalls == 0, "init: no write while idle (%llu)", static_cast<unsigned long long>(g_tx.writeCalls));
  CHECK(firstNonZero([] { bool lr; return monoOut(&lr); }()) < 0, "init: idle output silent");
  expectQuiescent("init");
}

static void testSingleTone() {
  resetSpeaker();
  size_t m = logMark();
  uint64_t calls0 = g_tx.writeCalls, bytes0 = g_tx.bytesAccepted;
  at(5, [] { playTone(1000, 150, SOUND_NOTIFICATION); });
  runFor(500);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(lr, "tone: every frame L == R");
  CHECK(playedExactly(out, refTone(1000, {150}, 100)),
        "tone: the speaker played the 150 ms tone exactly once, phase-continuous, then silence");
  uint64_t bytes = g_tx.bytesAccepted - bytes0;
  CHECK(bytes == 2400 * 4 || bytes == 2400 * 4 + (1024 - (2400 * 4) % 1024),
        "tone: wrote the tone + one pad only (%llu bytes)", static_cast<unsigned long long>(bytes));
  uint64_t calls = g_tx.writeCalls - calls0;
  uint64_t takes0 = g_takeCalls;
  runFor(1000);
  CHECK(g_tx.writeCalls - calls0 == calls, "tone: no writes at all once idle");
  CHECK(g_takeCalls - takes0 <= 2, "tone: no polling while idle (%llu wake-ups in 1 s)",
        static_cast<unsigned long long>(g_takeCalls - takes0));
  CHECK(findLog(m, {"[AUDIO][TONE] end=done"}) != "", "tone: completion logged (first tone log of the window)");
  expectQuiescent("tone");
}

static void testSequence() {
  resetSpeaker();
  static const uint16_t durs[] = {100, 50, 300, 50, 100, 60, 7};
  at(3, [] { playToneSequence(600, durs, 7, SOUND_GAME); });
  runFor(1200);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(lr, "sequence: L == R");
  CHECK(playedExactly(out, refTone(600, {100, 50, 300, 50, 100, 60, 7}, 100)),
        "sequence: tone/gap segments exact, phase continues across segments, then silence");
  expectQuiescent("sequence");
}

static void testVolume() {
  resetSpeaker();
  g_volume = 35;
  at(1, [] { playTone(700, 40, SOUND_NOTIFICATION); });
  runFor(300);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(playedExactly(out, refTone(700, {40}, 35)), "volume: tone scaled by the volume captured at request time");
  resetSpeaker();
  g_volume = 50;
  at(1, [] {
    int16_t s[320];
    voiceFrame(0, s);
    s[0] = 20000;
    s[1] = -20001;
    RadioAudio::playFrame(curSession(), s, 320);
  });
  runFor(300);
  out = monoOut(&lr);
  long f = firstNonZero(out);
  CHECK(f >= 0 && out[f] == 10000 && out[f + 1] == static_cast<int16_t>(-20001 * 0.5f) &&
            out[f + 2] == static_cast<int16_t>((kVoiceBase + 2) * 0.5f),
        "volume: voice scaled exactly as the old playFrame() did");
  g_volume = 100;
  expectQuiescent("volume");
}

// Splits the output into the tone's 128-sample blocks (from its first
// sample) and finds, for each block, which of `vols` reproduces it exactly
// with the continuing phase: -1 if none.
static std::vector<int> blockVolumes(const std::vector<int16_t>& out, long start, uint16_t f, size_t samples,
                                     const std::vector<uint8_t>& vols) {
  std::vector<int> res;
  float phase = 0.0f, inc = kTwoPi * static_cast<float>(f) / static_cast<float>(kSampleRate);
  for (size_t b = 0; b * kBlockFrames < samples; b++) {
    size_t n = std::min(kBlockFrames, samples - b * kBlockFrames);
    std::vector<float> unit(n);
    for (size_t i = 0; i < n; i++) {
      unit[i] = sinf(phase);
      phase += inc;
      if (phase >= kTwoPi) phase -= kTwoPi;
    }
    int which = -1;
    for (size_t v = 0; v < vols.size() && which < 0; v++) {
      float volume = vols[v] / 100.0f;
      bool ok = true;
      for (size_t i = 0; i < n && ok; i++) {
        size_t at = static_cast<size_t>(start) + b * kBlockFrames + i;
        ok = at < out.size() && out[at] == static_cast<int16_t>(unit[i] * kAmplitude * volume);
      }
      if (ok) which = static_cast<int>(v);
    }
    res.push_back(which);
  }
  return res;
}
static uint64_t outTimeUs(size_t sample) { return g_tx.outBufAtUs[sample / 256] + (sample % 256) * 1000000ull / 16000; }

static void testVolumeDuringTone() {
  // The Owner's regression: a volume change must reach a tone that is
  // already playing (old behaviour), muting included, without restarting
  // it, cutting it or touching the DMA.
  resetSpeaker();
  g_volume = 100;
  int z0 = g_tx.zeroDmaCalls;
  uint64_t bytes0 = g_tx.bytesAccepted;
  uint64_t t0 = g_nowUs;
  at(2, [] { playTone(800, 900, SOUND_GAME); });
  at(200, [] { g_volume = 30; });   // turned down mid-tone
  at(400, [] { g_volume = 0; });    // muted mid-tone
  at(600, [] { g_volume = 100; });  // restored mid-tone
  runFor(1400);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(lr, "volume-live: L == R");
  long start = firstNonZero(out) - 1;  // the tone's first sample is sin(0) = 0
  size_t samples = 900 * 16;
  auto bv = blockVolumes(out, start, 800, samples, {100, 30, 0});
  bool allMatched = true;
  for (int v : bv) allMatched = allMatched && v >= 0;
  CHECK(start >= 0 && allMatched,
        "volume-live: every block is the continuing sine at one of the volumes (no restart, no phase jump)");
  // Stages appear in order 100 -> 30 -> 0 -> 100, each at least once.
  std::vector<int> stages;
  for (int v : bv) if (stages.empty() || stages.back() != v) stages.push_back(v);
  CHECK(stages == std::vector<int>({0, 1, 2, 0}), "volume-live: 100%% -> 30%% -> 0%% -> 100%%, in order (%zu stages)",
        stages.size());
  // Each change is heard within one loop pass + one block + the DMA ring after it was made.
  const uint64_t changes[3] = {t0 + 200000, t0 + 400000, t0 + 600000};
  size_t stage = 0;
  for (size_t b = 1; b < bv.size() && stage < 3; b++) {
    if (bv[b] != bv[b - 1]) {
      uint64_t heard = outTimeUs(static_cast<size_t>(start) + b * kBlockFrames);
      double after = (static_cast<double>(heard) - static_cast<double>(changes[stage])) / 1000.0;
      CHECK(after > -8.5 && after < 80.0, "volume-live: change %zu heard %.1f ms after it was made", stage + 1, after);
      if (stage == 0) printf("MEASURE volume change to sound (host DMA model): %.1f ms\n", after);
      stage++;
    }
  }
  for (size_t i = static_cast<size_t>(start) + samples; i < out.size(); i++) {
    if (out[i] != 0) {
      CHECK(false, "volume-live: silence after the tone");
      break;
    }
  }
  CHECK(g_tx.zeroDmaCalls == z0, "volume-live: no DMA clearing for a volume change");
  uint64_t bytes = g_tx.bytesAccepted - bytes0;
  CHECK(bytes == samples * 4 || bytes == samples * 4 + (1024 - (samples * 4) % 1024),
        "volume-live: no extra writes (%llu bytes)", static_cast<unsigned long long>(bytes));

  // Muted from the start: the whole tone is silent, then a later tone at 100% is exact.
  resetSpeaker();
  g_volume = 0;
  at(2, [] { playTone(1000, 100, SOUND_NOTIFICATION); });
  runFor(400);
  out = monoOut(&lr);
  CHECK(firstNonZero(out) < 0, "volume-live: a tone at 0%% is silent");
  g_volume = 100;
  resetSpeaker();
  at(2, [] { playTone(1000, 100, SOUND_NOTIFICATION); });
  runFor(400);
  out = monoOut(&lr);
  CHECK(playedExactly(out, refTone(1000, {100}, 100)), "volume-live: back at 100%% the next tone is exact");

  // Voice is scaled once, at submit time, by RadioAudio::playFrame(): a
  // volume change after submission does not rescale it (no double scaling).
  resetSpeaker();
  at(2, [] {
    g_volume = 50;
    int16_t s[320];
    voiceFrame(0, s);
    RadioAudio::playFrame(curSession(), s, 320);
    g_volume = 20;  // published by the next loop pass, before the task plays the frame
  });
  runFor(300);
  out = monoOut(&lr);
  long f = firstNonZero(out);
  CHECK(f >= 0 && out[f] == static_cast<int16_t>(kVoiceBase * 0.5f) &&
            out[f + 100] == static_cast<int16_t>((kVoiceBase + 100) * 0.5f),
        "volume-live: voice keeps its single submit-time scaling");
  g_volume = 100;
  expectQuiescent("volume-live");
}

static void testPartialAndZeroWrites() {
  resetSpeaker();
  size_t m = logMark();
  g_tx.randomCap = true;  // every call accepts a random whole-frame prefix
  at(2, [] { playTone(600, 400, SOUND_GAME); });
  // two back-to-back 20 ms timeouts every 100 ms (the virtual clock runs on through them)
  for (int t = 20; t < 400; t += 100) at(t, [] { g_tx.forceZero = 2; });
  runFor(900);
  g_tx.randomCap = false;
  bool lr;
  auto out = monoOut(&lr);
  CHECK(lr, "partial: L == R");
  CHECK(playedExactly(out, refTone(600, {400}, 100)),
        "partial: random partial and zero writes lose, repeat or reorder nothing (phase continuous)");
  std::string l = findLog(m, {"[AUDIO][TONE]"});
  CHECK(l == "" || l.find("partial=0 ") == std::string::npos, "partial: partial writes counted (%s)", l.c_str());
  CHECK(l == "" || l.find("end=done") != std::string::npos, "partial: completed, not abandoned (%s)", l.c_str());
  CHECK(g_tx.zeroCalls > 0, "partial: zero-byte writes were exercised");
  expectQuiescent("partial");

  resetSpeaker();
  g_tx.randomCap = true;
  for (int k = 0; k < 6; k++) submitFrameAt(1 + 20 * k, k);
  for (int t = 5; t < 120; t += 23) at(t, [] { g_tx.forceZero += 1; });
  runFor(500);
  g_tx.randomCap = false;
  out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why), "partial voice: %s", why.c_str());
  CHECK(heard == std::vector<int>({0, 1, 2, 3, 4, 5}), "partial voice: all 6 frames once, in order (%zu)", heard.size());
  expectQuiescent("partial voice");
}

static void testStall() {
  resetSpeaker();
  size_t m = logMark();
  uint64_t calls0 = g_tx.writeCalls;
  at(2, [] { playTone(1000, 3000, SOUND_GAME); });
  at(200, [] { stallDma(); });
  if (getenv("AUDIO_DEBUG")) {
    for (int t = 0; t < 1500; t += 50)
      at(t, [] {
        printf("DBG t=%llu src=%d calls=%llu freeQ=%zu stalled=%d seen=%u gen=%u kind=%d\n",
               (unsigned long long)(g_nowUs / 1000), (int)g_E.src, (unsigned long long)g_tx.writeCalls,
               g_tx.freeQ.size(), (int)g_tx.dmaStalled, g_E.seenGen, g_req.gen, (int)g_req.kind);
      });
  }
  runFor(1500);
  if (getenv("AUDIO_DEBUG")) {
    for (size_t i = m; i < g_log.size(); i++) printf("LOG %s", g_log[i].c_str());
  }
  CHECK(g_E.src == Src::kNone, "stall: tone abandoned when the DMA made no progress");
  CHECK(findLog(m, {"[AUDIO][TONE] end=stalled"}) != "", "stall: logged");
  uint64_t calls = g_tx.writeCalls - calls0;
  CHECK(calls < 120, "stall: bounded writes while stalled, no spinning (%llu calls)", static_cast<unsigned long long>(calls));
  resumeDma();
  runFor(40);  // the model emits whole buffers: let the one that was playing at the stall finish
  bool lr;
  auto out = monoOut(&lr);
  size_t played = 0;
  CHECK(prefixOf(out, out.size(), refTone(1000, {3000}, 100), &played) && played > 0,
        "stall: only a clean prefix of the tone was heard");
  resetSpeaker();
  at(5, [] { playTone(800, 100, SOUND_NOTIFICATION); });
  runFor(500);
  out = monoOut(&lr);
  CHECK(playedExactly(out, refTone(800, {100}, 100)), "stall: the next tone after recovery plays exactly");
  if (getenv("AUDIO_DEBUG")) {
    auto r = refTone(800, {100}, 100);
    long f = firstNonZero(out), l = lastNonZero(out);
    printf("DBG out=%zu first=%ld last=%ld span=%ld ref=%zu\n", out.size(), f, l, l - f + 1, r.size());
    long st = f - firstNonZero(r);
    for (size_t i = 0; i < r.size() && st >= 0; i++)
      if (out[st + i] != r[i]) { printf("DBG mismatch at %zu: %d vs %d\n", i, out[st + i], r[i]); break; }
    for (long i = f; i < f + 5; i++) printf("DBG out[%ld]=%d\n", i, out[i]);
  }
  expectQuiescent("stall");

  // A driver error is not retried (it would return at once and spin).
  runFor(kFaultLogIntervalMs + 100);  // fault lines are rate-limited
  resetSpeaker();
  m = logMark();
  calls0 = g_tx.writeCalls;
  at(2, [] { playTone(1000, 500, SOUND_GAME); });
  at(100, [] { g_tx.failNext = 1000000; });  // the driver keeps failing
  at(400, [] { g_tx.failNext = 0; });
  runFor(800);
  CHECK(g_tx.writeCalls - calls0 < 200, "write error: no retry storm (%llu calls)",
        static_cast<unsigned long long>(g_tx.writeCalls - calls0));
  CHECK(findLog(m, {"[AUDIO][TONE] end=stalled", "err=1"}) != "", "write error: logged");
  CHECK(g_E.src == Src::kNone, "write error: source abandoned");
  // Its completion pad failed too (the driver was still failing): the next
  // source must still start on a fresh DMA buffer and play exactly.
  resetSpeaker();
  CHECK(g_E.dmaPos != 0, "write error: precondition -- the failed pad left the writer mid-buffer");
  bool checked = false, fresh = false;
  at(5, [&] {
    playTone(700, 120, SOUND_NOTIFICATION);
    g_onWrite = [&](size_t, TickType_t ticks) {
      if (ticks == 0) return;  // the alignment pad itself
      g_onWrite = nullptr;
      checked = true;
      fresh = g_tx.curr < 0 || g_tx.rwPos == g_tx.bufBytes;
    };
  });
  runFor(500);
  CHECK(checked && fresh, "write error: the next source's first sample goes into a fresh DMA buffer");
  bool lr2;
  auto out2 = monoOut(&lr2);
  CHECK(playedExactly(out2, refTone(700, {120}, 100)), "write error: the next tone after recovery plays exactly");
  expectQuiescent("write error");
}

static void testStopDuringBlockedWrite() {
  resetSpeaker();
  size_t m = logMark();
  uint64_t stopAt = 0;
  at(2, [] { playTone(1000, 3000, SOUND_GAME); });
  // Fire the stop from inside a write that is waiting for a DMA buffer.
  at(500, [&] {
    g_onBlock = [&] {
      g_onBlock = nullptr;
      stopAt = g_nowUs;
      stopCurrentToneSound();
    };
  });
  runFor(1500);
  bool lr;
  auto out = monoOut(&lr);
  size_t played = 0;
  CHECK(prefixOf(out, out.size(), refTone(1000, {3000}, 100), &played) && played > 0,
        "stop: everything heard is a clean prefix of the tone");
  long last = lastNonZero(out);
  // Map the last audible sample back to time: each clocked-out buffer has a start time.
  uint64_t lastUs = 0;
  if (last >= 0) {
    size_t buf = static_cast<size_t>(last) / 256;
    lastUs = g_tx.outBufAtUs[buf] + (static_cast<size_t>(last) % 256) * 1000000ull / 16000;
  }
  CHECK(stopAt != 0, "stop: issued while a write was blocked");
  double latencyMs = (static_cast<double>(lastUs) - static_cast<double>(stopAt)) / 1000.0;
  CHECK(latencyMs < 45.0, "stop: silence within one write timeout + one DMA buffer (%.1f ms)", latencyMs);
  printf("MEASURE stop-to-silence (host DMA model, not device time): %.1f ms\n", latencyMs);
  CHECK(findLog(m, {"[AUDIO][TONE] end=stopped"}) != "" || g_E.lastToneLogMs != 0, "stop: ended as stopped");
  expectQuiescent("stop");
}

static void testStopDuringDeadDma() {
  // With the DMA not draining at all, a stop must still act within about one
  // write timeout -- not when the 300 ms stall limit gives up on the tone.
  resetSpeaker();
  int z0 = g_tx.zeroDmaCalls;
  uint64_t stopUs = g_nowUs + 250000;
  at(2, [] { playTone(1000, 2000, SOUND_GAME); });
  at(200, [] { stallDma(); });
  at(250, [] { stopCurrentToneSound(); });
  runFor(800);
  CHECK(g_tx.zeroDmaCalls > z0, "dead DMA: the stop silenced the DMA");
  double ms = (static_cast<double>(g_tx.lastZeroDmaUs) - static_cast<double>(stopUs)) / 1000.0;
  CHECK(g_tx.zeroDmaCalls == z0 + 1 && ms >= 0 && ms <= 25.0,
        "dead DMA: stop handled within one write timeout (%.1f ms after the stop)", ms);
  resumeDma();
  runFor(60);
  expectQuiescent("dead DMA stop");
}

static void testReplaceTone() {
  resetSpeaker();
  at(2, [] { playTone(1000, 1000, SOUND_GAME); });
  at(300, [] { playTone(600, 200, SOUND_NOTIFICATION); });
  runFor(1500);
  bool lr;
  auto out = monoOut(&lr);
  auto b = refTone(600, {200}, 100);
  long lastNz = lastNonZero(out), lastRefNz = lastNonZero(b);
  long startB = lastNz - lastRefNz;
  bool bExact = startB > 0;
  for (size_t i = 0; bExact && i < b.size(); i++) bExact = out[startB + i] == b[i];
  CHECK(bExact, "replace: the new tone plays completely and exactly at the end");
  size_t played = 0;
  CHECK(prefixOf(out, static_cast<size_t>(startB), refTone(1000, {1000}, 100), &played) && played > 0 &&
            played < 16000,
        "replace: before it, only a clean (cut) prefix of the old tone");
  expectQuiescent("replace");
}

static void testVoice() {
  resetSpeaker();
  size_t m = logMark();
  for (int k = 0; k < 10; k++) submitFrameAt(10 + 20 * k, k);
  runFor(800);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(lr, "voice: L == R (mono duplicated)");
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why), "voice: %s", why.c_str());
  CHECK(heard.size() == 10, "voice: all 10 frames heard once, in order (%zu)", heard.size());
  long last = lastNonZero(out);
  CHECK(last >= 0 && out[last] == kVoiceBase + 10 * 320 - 1, "voice: nothing after the last frame (no stale replay)");
  std::string l = findLog(m, {"[AUDIO][VOICE]", "end=idle", "frames=10 "});
  CHECK(l != "", "voice: one end-of-stream line with memory/stack figures");
  CHECK(l.find("stackFreeMin=") != std::string::npos && l.find("heapLargest=") != std::string::npos,
        "voice: log carries stack high-water mark and heap figures");
  expectQuiescent("voice");
}

static void testVoicePreemptsTone() {
  resetSpeaker();
  size_t m = logMark();
  uint64_t preemptSubmitUs = g_nowUs + 300000;
  at(2, [] { playTone(600, 2000, SOUND_GAME); });
  for (int k = 0; k < 5; k++) submitFrameAt(300 + 20 * k, k);
  runFor(2500);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why), "preempt: %s", why.c_str());
  CHECK(heard.size() == 5, "preempt: all voice frames heard (%zu)", heard.size());
  long firstVoice = -1;
  for (size_t i = 0; i < out.size(); i++) if (out[i] >= kVoiceBase) { firstVoice = static_cast<long>(i); break; }
  size_t played = 0;
  CHECK(firstVoice > 0 && prefixOf(out, static_cast<size_t>(firstVoice), refTone(600, {2000}, 100), &played),
        "preempt: the tone before the voice is a clean prefix");
  bool toneAfter = false;
  for (size_t i = static_cast<size_t>(firstVoice < 0 ? 0 : firstVoice); i < out.size(); i++) {
    if (out[i] != 0 && out[i] < kVoiceBase) toneAfter = true;
  }
  CHECK(!toneAfter, "preempt: the tone is cancelled, not resumed after the voice");
  long lastTone = -1;
  for (long i = 0; i < firstVoice; i++) if (out[i] != 0) lastTone = i;
  if (lastTone >= 0) {
    uint64_t lastToneUs = g_tx.outBufAtUs[lastTone / 256] + (lastTone % 256) * 1000000ull / 16000;
    double afterSubmitMs = (static_cast<double>(lastToneUs) - static_cast<double>(preemptSubmitUs)) / 1000.0;
    CHECK(afterSubmitMs < 30.0, "preempt: the queued tone audio is silenced at once, not played out (%.1f ms)",
          afterSubmitMs);
  }
  CHECK(findLog(m, {"[AUDIO][TONE] end=preempted"}) != "" || g_E.lastToneLogMs != 0, "preempt: tone ended as preempted");
  expectQuiescent("preempt");
}

static void testToneDuringVoice() {
  resetSpeaker();
  size_t m = logMark();
  for (int k = 0; k < 10; k++) submitFrameAt(2 + 20 * k, k);
  at(100, [] { playTone(1000, 150, SOUND_NOTIFICATION); });  // incoming Radio: no setRadioAudioActive
  at(150, [] { setRadioAudioActive(true); });                 // local PTT starts: stops tones only
  at(170, [] { setRadioAudioActive(false); });
  runFor(700);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why), "tone-during-voice: %s", why.c_str());
  CHECK(heard.size() == 10, "tone-during-voice: voice uninterrupted by the tone or the PTT stop (%zu)", heard.size());
  bool toneHeard = false;
  for (int16_t s : out) toneHeard = toneHeard || (s != 0 && s < kVoiceBase);
  CHECK(!toneHeard, "tone-during-voice: the tone was dropped (Radio > Notification)");
  CHECK(findLog(m, {"[AUDIO][VOICE]", "end=idle", "tonesDropped=1"}) != "", "tone-during-voice: drop counted");
  resetSpeaker();
  at(10, [] { playTone(1000, 150, SOUND_NOTIFICATION); });
  runFor(500);
  out = monoOut(&lr);
  CHECK(playedExactly(out, refTone(1000, {150}, 100)), "tone-during-voice: tones play normally once voice has ended");
  expectQuiescent("tone-during-voice");
}

static void testQueueSaturationAndStale() {
  resetSpeaker();
  size_t m = logMark();
  int accepted = 0;
  at(2, [&] {
    for (int k = 0; k < 8; k++) {
      int16_t s[320];
      voiceFrame(k, s);
      accepted += SoundI2s::submitVoiceFrame(curSession(), s, 320, 1.0f) ? 1 : 0;
    }
  });
  runFor(600);
  CHECK(accepted == 3, "saturation: queue holds 3, the rest are refused without blocking (%d)", accepted);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why), "saturation: %s", why.c_str());
  CHECK(heard == std::vector<int>({0, 1, 2}), "saturation: the queued frames, once, in order");
  CHECK(findLog(m, {"[AUDIO][VOICE]", "end=idle", "queueFull=5 "}) != "", "saturation: drops counted");
  expectQuiescent("saturation");

  // Stale: the DMA stalls (short of the abandon limit) while frames queue
  // up; frames older than 120 ms when dequeued are dropped, never played.
  // The task is held inside a write (DMA ring full and not draining) while
  // frames keep arriving: those still QUEUED when it resumes are > 120 ms
  // old and are dropped; audio the driver had already accepted still plays.
  resetSpeaker();
  m = logMark();
  submitFrameAt(2, 0);
  submitFrameAt(22, 1);
  at(30, [] { stallDma(); });
  for (int k = 2; k < 10; k++) submitFrameAt(40 + 10 * (k - 2), k);
  std::vector<int> queuedAtResume;
  at(250, [&] {
    for (auto& it : g_voiceQueue->items) {
      int16_t first;
      memcpy(&first, it.data() + offsetof(VoiceItem, samples), sizeof(first));
      queuedAtResume.push_back((first - kVoiceBase) / 320);
    }
    resumeDma();
  });
  submitFrameAt(300, 10);
  runFor(800);
  out = monoOut(&lr);
  heard.clear();
  CHECK(voiceFramesHeard(out, &heard, &why), "stale: %s", why.c_str());
  CHECK(!queuedAtResume.empty(), "stale: frames were waiting in the queue when the task resumed");
  bool staleHeard = false;
  for (int k : heard) for (int q : queuedAtResume) staleHeard = staleHeard || k == q;
  CHECK(!staleHeard, "stale: frames that waited > 120 ms in the queue were not played");
  CHECK(!heard.empty() && heard.back() == 10, "stale: fresh audio after the stall plays");
  CHECK(findLog(m, {"[AUDIO][VOICE]", "end=idle", "stale="}) != "" && countLog(m, "stale=0 ") == 0,
        "stale: stale drops counted");
  expectQuiescent("stale");
}

static void testWakeups() {
  // A request posted while the task is busy finishing the previous source
  // (inside its padding write) must not be lost.
  resetSpeaker();
  bool fired = false;
  at(2, [&] {
    playTone(1000, 50, SOUND_NOTIFICATION);
    g_onWrite = [&](size_t, TickType_t ticks) {
      if (fired || ticks != 0) return;  // the timeout-0 padding write at completion
      fired = true;
      g_onWrite = nullptr;
      playTone(600, 60, SOUND_NOTIFICATION);
    };
  });
  runFor(600);
  CHECK(fired, "wake-up: request injected during the completion write");
  bool lr;
  auto out = monoOut(&lr);
  auto b = refTone(600, {60}, 100);
  long lastNz = lastNonZero(out);
  long startB = lastNz - lastNonZero(b);
  bool ok = startB > 0;
  for (size_t i = 0; ok && i < b.size(); i++) ok = out[startB + i] == b[i];
  CHECK(ok, "wake-up: the request posted mid-completion played (no lost wake-up)");
  expectQuiescent("wake-up mid-completion");

  // A request between the task's decision to sleep and the sleep itself:
  // the give lands in the notification count, so the take returns at once.
  resetSpeaker();
  int injected = 0;
  uint64_t take0 = g_takeCalls;
  at(5, [&] {
    playTone(1000, 30, SOUND_GAME);
    injected++;
    playTone(1200, 30, SOUND_NOTIFICATION);  // supersedes before the task saw the first
    injected++;
  });
  runFor(300);
  out = monoOut(&lr);
  CHECK(playedExactly(out, refTone(1200, {30}, 100)), "wake-up: latest request wins when two arrive together");
  CHECK(g_takeCalls > take0, "wake-up: task woke");

  // Stale notifications: gives with no work cause empty passes, no writes.
  resetSpeaker();
  uint64_t calls0 = g_tx.writeCalls;
  at(5, [] {
    for (int i = 0; i < 5; i++) xTaskNotifyGive(g_task);
  });
  runFor(100);
  CHECK(g_tx.writeCalls == calls0, "wake-up: stale notifications write nothing");
  expectQuiescent("stale notifications");
}

static void testStaleFrameDoesNotDisturbTone() {
  // A frame that is already too old when the task sees it interrupts the
  // tone's write (a voice frame is pending), is dropped, and the tone
  // resumes from the exact sample it stopped at.
  resetSpeaker();
  int midBlock = 0;
  at(2, [] { playTone(900, 400, SOUND_GAME); });
  for (int t = 50; t < 350; t += 60) {
    at(t, [&] {
      // The next write that needs a DMA buffer times out; while it waits,
      // an already-stale frame arrives -- the block is interrupted with
      // part of it unaccepted.
      g_tx.forceZero = 1;
      g_onFreeze = [&] {
        if (g_E.src == Src::kTone && g_E.pendOff < g_E.pendBytes) midBlock++;  // unaccepted PCM is pending
        VoiceItem item = {};
        item.enqueuedMs = millis() - 500;
        item.session = curSession();
        item.count = 320;
        voiceFrame(0, item.samples);
        xQueueSend(g_voiceQueue, &item, 0);
        xTaskNotifyGive(g_task);
      };
    });
  }
  runFor(900);
  g_onFreeze = nullptr;
  CHECK(midBlock > 0, "stale frame: tone writes really were interrupted with PCM pending (%d)", midBlock);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(playedExactly(out, refTone(900, {400}, 100)),
        "stale frame: the interrupted tone resumed seamlessly (unaccepted PCM kept, phase continuous)");
  expectQuiescent("stale frame vs tone");
}

static void testRequestDuringStopProcessing() {
  // The loop posts a new tone while the task is still handling the stop it
  // already picked up (inside that stop's padding write): its doorbell must
  // survive into the next pass.
  resetSpeaker();
  bool fired = false;
  at(2, [] { playTone(1000, 1000, SOUND_GAME); });
  at(200, [&] {
    stopCurrentToneSound();
    g_onWrite = [&](size_t, TickType_t ticks) {
      if (fired || ticks != 0 || g_E.src != Src::kTone) return;
      fired = true;
      g_onWrite = nullptr;
      playTone(600, 80, SOUND_NOTIFICATION);
    };
  });
  runFor(800);
  CHECK(fired, "stop+request: injected during the stop's own completion");
  bool lr;
  auto out = monoOut(&lr);
  auto b = refTone(600, {80}, 100);
  long startB = lastNonZero(out) - lastNonZero(b);
  bool ok = startB > 0;
  for (size_t i = 0; ok && i < b.size(); i++) ok = out[startB + i] == b[i];
  CHECK(ok, "stop+request: the tone requested during stop processing played");
  expectQuiescent("stop+request");
}


// =============================================================================
// Radio session lifecycle in the engine (normal end, cancel, late frames,
// replacement, Radio -> Race switching, no lingering audio)
// =============================================================================
static void testSessionDrain() {
  // Normal end: the session is closed (kDrain) while its last frames are
  // still queued: they all play, then silence -- without waiting for the
  // 60 ms hangover. A frame submitted after the end is refused (late).
  resetSpeaker();
  size_t m = logMark();
  static uint32_t tok = 0;
  tok = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "S-DRAIN");
  for (int k = 0; k < 5; k++) sessionFrameAt(10 + 20 * k, &tok, k);
  bool lateRefused = false;
  uint64_t endUs = g_nowUs + 92000;
  at(92, [&] {  // frame 4 (queued at 90 ms) is still waiting for the DMA
    RadioAudio::endPlayback(tok, RadioAudio::PlaybackEnd::kDrain, "release");
    int16_t f[320];
    voiceFrame(9, f);
    lateRefused = !SoundI2s::submitVoiceFrame(tok, f, 320, 1.0f);
  });
  int idleAtProbe = -1;
  at(92 + 45, [&] { idleAtProbe = g_E.src == Src::kNone ? 1 : 0; });  // well inside the hangover
  runFor(700);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why) && heard == std::vector<int>({0, 1, 2, 3, 4}),
        "drain: all 5 frames of the ended session played, in order (%s, %zu)", why.c_str(), heard.size());
  CHECK(lateRefused, "drain: a frame submitted after the end is refused");
  CHECK(idleAtProbe == 1, "drain: finished as soon as its queued frames were written, not after the hangover");
  CHECK(findLog(m, {"[AUDIO][SESSION] begin", "src=private", "id=S-DRAIN"}) != "" &&
            findLog(m, {"[AUDIO][SESSION] end", "src=private", "reason=release"}) != "",
        "drain: begin/end events logged with source and session id");
  CHECK(findLog(m, {"[AUDIO][VOICE]", "src=private", "id=S-DRAIN", "end=drained", "reason=release", "frames=5 ",
                    "late=1 "}) != "",
        "drain: end report names source, session, reason and the late drop");
  (void)endUs;
  expectQuiescent("session drain");

  // Ended while a backlog is still queued (an MQTT burst): the backlog plays
  // out, and the session finishes right after its last frame is written.
  resetSpeaker();
  static uint32_t tok2 = 0;
  tok2 = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kBroadcast, "S-BACKLOG");
  for (int k = 0; k < 4; k++) sessionFrameAt(5 + 5 * k, &tok2, k);
  at(22, [] {
    for (int k = 4; k < 7; k++) {  // queued behind the full DMA ring
      int16_t f[320];
      voiceFrame(k, f);
      RadioAudio::playFrame(tok2, f, 320);
    }
    RadioAudio::endPlayback(tok2, RadioAudio::PlaybackEnd::kDrain, "test-drain");
  });
  uint64_t idleUs = 0;
  for (int t = 23; t < 400; t++) at(t, [&] { if (idleUs == 0 && g_E.src == Src::kNone) idleUs = g_nowUs; });
  runFor(700);
  out = monoOut(&lr);
  heard.clear();
  CHECK(voiceFramesHeard(out, &heard, &why) && heard == std::vector<int>({0, 1, 2, 3, 4, 5, 6}),
        "drain backlog: every queued frame of the ended session played (%s, %zu)", why.c_str(), heard.size());
  double after = (static_cast<double>(idleUs) - static_cast<double>(g_tx.lastDataWriteUs)) / 1000.0;
  CHECK(idleUs != 0 && after >= 0 && after < 10.0,
        "drain backlog: finished %.1f ms after its last frame was written (no hangover wait)", after);
  expectQuiescent("session drain backlog");
}

static void testSessionCancel() {
  // Cancel (leave/switch): queued frames are flushed, the playing session is
  // silenced at once (DMA zeroed), nothing of it plays afterwards.
  resetSpeaker();
  size_t m = logMark();
  static uint32_t tok = 0;
  tok = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kRaceRoom, "ROOMKEY-A");
  // Frames arrive faster than they play (as an MQTT burst does): the DMA ring
  // fills, the task waits on it, and the next frames wait in the queue.
  for (int k = 0; k < 4; k++) sessionFrameAt(5 + 5 * k, &tok, k);
  at(22, [] {
    for (int k = 4; k < 10; k++) {  // 3 of these fit in the queue, the rest are refused
      int16_t f[320];
      voiceFrame(k, f);
      RadioAudio::playFrame(tok, f, 320);
    }
  });
  uint64_t cancelUs = g_nowUs + 24000;
  int z0 = g_tx.zeroDmaCalls;
  at(24, [] { RadioAudio::endPlayback(tok, RadioAudio::PlaybackEnd::kCancel, "room-leave"); });
  bool lateRefused = false;
  at(30, [&] {
    int16_t f[320];
    voiceFrame(7, f);
    lateRefused = !SoundI2s::submitVoiceFrame(tok, f, 320, 1.0f);
  });
  runFor(700);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  long lastIdx = -1;
  std::string why;
  CHECK(voiceFramesHeardCut(out, &heard, &lastIdx, &why), "cancel: what was heard is in order (%s)", why.c_str());
  bool noneAfter = lastIdx < 10 * 320;
  long last = lastVoiceSample(out);
  double ms = last >= 0 ? (static_cast<double>(outTimeUs(static_cast<size_t>(last))) - static_cast<double>(cancelUs)) / 1000.0
                        : -1;
  CHECK(noneAfter && last >= 0 && ms < 25.0, "cancel: silent within one frame write of the cancel (%.1f ms after it)", ms);
  bool flushedQueued = true;
  for (int k : heard) flushedQueued = flushedQueued && k < 4;
  CHECK(flushedQueued, "cancel: the frames queued behind the playing one were flushed, never played");
  CHECK(lateRefused, "cancel: a late frame of the cancelled session is refused");
  CHECK(g_tx.zeroDmaCalls > z0, "cancel: the queued DMA audio was silenced (zeroed by the audio task)");
  CHECK(findLog(m, {"[AUDIO][SESSION] cancel", "src=race-room", "reason=room-leave"}) != "", "cancel: event logged");
  std::string r = findLog(m, {"[AUDIO][VOICE]", "src=race-room", "id=ROOMKEY-A", "end=cancelled", "reason=room-leave"});
  CHECK(r != "" && r.find("flushed=0 ") == std::string::npos, "cancel: report names the flush (%s)", r.c_str());
  expectQuiescent("session cancel");
}

static void testCancelDuringBlockedVoiceWrite() {
  // The cancel lands while the task waits inside a voice frame's write: at
  // most the block already in that call is accepted afterwards; the frame's
  // remaining blocks are never written.
  resetSpeaker();
  static uint32_t tok = 0;
  tok = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "S-MIDFRAME");
  for (int k = 0; k < 4; k++) sessionFrameAt(5 + 5 * k, &tok, k);  // faster than real time: the ring fills
  static uint64_t atCancel = 0;
  static bool cancelled = false;
  atCancel = 0;
  cancelled = false;
  at(12, [] {
    g_onBlock = [] {
      if (g_E.src != Src::kVoice) return;
      g_onBlock = nullptr;
      atCancel = g_tx.dataBytes;
      cancelled = true;
      RadioAudio::endPlayback(tok, RadioAudio::PlaybackEnd::kCancel, "test-midframe");
    };
  });
  runFor(500);
  g_onBlock = nullptr;
  uint64_t after = g_tx.dataBytes - atCancel;
  CHECK(cancelled && after <= kBlockFrames * kBytesPerFrame,
        "mid-frame cancel: %llu data bytes accepted after the cancel (at most the one block in progress, %zu)",
        static_cast<unsigned long long>(after), kBlockFrames * kBytesPerFrame);
  expectQuiescent("mid-frame cancel");
}

static void testCancelBeforePlayback() {
  // Frames queued and their session cancelled before the task ran: none of
  // them ever plays (flushed when dequeued).
  resetSpeaker();
  size_t m = logMark();
  uint64_t w0 = g_tx.bytesAccepted;
  at(3, [] {
    uint32_t t = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kBroadcast, "SPEAKER-X");
    for (int k = 0; k < 3; k++) {
      int16_t f[320];
      voiceFrame(k, f);
      RadioAudio::playFrame(t, f, 320);
    }
    RadioAudio::endPlayback(t, RadioAudio::PlaybackEnd::kCancel, "speaker-switch");
  });
  runFor(300);
  bool lr;
  auto out = monoOut(&lr);
  CHECK(lastVoiceSample(out) < 0 && g_tx.bytesAccepted == w0, "cancel-before-play: nothing played, nothing written");
  CHECK(findLog(m, {"[AUDIO][VOICE]", "SPEAKER-X"}) == "" && findLog(m, {"[AUDIO][VOICE]", "end=cancelled"}) == "",
        "cancel-before-play: no playback was started, so no end report");
  expectQuiescent("cancel before playback");
}

static void testSessionReplacement() {
  // A private session is torn down (superseded) and the next one starts:
  // the old session's queued frames never play inside the new one.
  resetSpeaker();
  size_t m = logMark();
  static uint32_t a = 0, b = 0;
  a = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "S-OLD");
  for (int k = 0; k < 6; k++) sessionFrameAt(5 + 10 * k, &a, k);  // arrives faster than it plays: a backlog
  at(58, [] {
    RadioAudio::endPlayback(a, RadioAudio::PlaybackEnd::kCancel, "superseded");
    b = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "S-NEW");
  });
  for (int k = 20; k < 25; k++) sessionFrameAt(60 + 20 * (k - 20), &b, k);
  runFor(800);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  long lastIdx = -1;
  std::string why;
  CHECK(voiceFramesHeardCut(out, &heard, &lastIdx, &why), "replace: order (%s)", why.c_str());
  size_t firstNew = 0;
  while (firstNew < heard.size() && heard[firstNew] < 20) firstNew++;
  bool oldAfterNew = false;
  for (size_t i = firstNew; i < heard.size(); i++) oldAfterNew = oldAfterNew || heard[i] < 20;
  std::vector<int> newHeard(heard.begin() + static_cast<long>(firstNew), heard.end());
  CHECK(!oldAfterNew && newHeard == std::vector<int>({20, 21, 22, 23, 24}),
        "replace: the new session is complete and no old frame plays inside it (%zu new)", newHeard.size());
  CHECK(firstNew < 6, "replace: the old session's backlog was cut (heard %zu old frames of 6)", firstNew);
  if (getenv("AUDIO_DEBUG")) for (size_t i = m; i < g_log.size(); i++) printf("LOGR %s", g_log[i].c_str());
  CHECK(findLog(m, {"[AUDIO][VOICE]", "id=S-OLD", "end=cancelled", "reason=superseded"}) != "" &&
            findLog(m, {"[AUDIO][VOICE]", "id=S-NEW", "end=idle", "reason=hangover"}) != "",
        "replace: both sessions reported under their own identity");
  expectQuiescent("session replacement");
}

static void testRadioToRaceSwitch() {
  // Radio (broadcast) is heard; the user switches to the Race Room: the
  // broadcast session is cancelled by its leave event and the Room session
  // starts -- no broadcast audio after the Room's first sample.
  resetSpeaker();
  static uint32_t bc = 0, room = 0;
  bc = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kBroadcast, "SPEAKER-B");
  for (int k = 0; k < 8; k++) sessionFrameAt(5 + 20 * k, &bc, k);
  at(70, [] {
    RadioAudio::endPlayback(bc, RadioAudio::PlaybackEnd::kCancel, "ui-leave");
    room = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kRaceRoom, "ROOMKEY-B");
  });
  for (int k = 40; k < 44; k++) sessionFrameAt(72 + 20 * (k - 40), &room, k);
  runFor(800);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  long lastIdx = -1;
  std::string why;
  CHECK(voiceFramesHeardCut(out, &heard, &lastIdx, &why), "radio->race: order (%s)", why.c_str());
  size_t firstRoom = 0;
  while (firstRoom < heard.size() && heard[firstRoom] < 40) firstRoom++;
  bool radioAfter = false;
  for (size_t i = firstRoom; i < heard.size(); i++) radioAfter = radioAfter || heard[i] < 40;
  std::vector<int> roomHeard(heard.begin() + static_cast<long>(firstRoom), heard.end());
  CHECK(!radioAfter && roomHeard == std::vector<int>({40, 41, 42, 43}) && firstRoom < 8,
        "radio->race: broadcast cut at the switch, Room voice complete, no broadcast inside it");
  expectQuiescent("radio to race");
}

static void testSessionHoldsSpeaker() {
  // Two live sessions at once (an incoming private call while the Room
  // talks): the first holds the speaker; the other's frames are dropped
  // (counted) until the first ends -- never interleaved.
  resetSpeaker();
  size_t m = logMark();
  static uint32_t p = 0, r = 0;
  p = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "S-HOLD");
  r = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kRaceRoom, "ROOMKEY-C");
  for (int k = 0; k < 6; k++) sessionFrameAt(5 + 20 * k, &p, k);
  for (int k = 50; k < 53; k++) sessionFrameAt(15 + 20 * (k - 50), &r, k);  // contended
  // The waiting Room session is left (cancelled) while the private one plays:
  // only the Room's session ends; the holder plays on untouched.
  static uint32_t r2 = 0;
  int z0 = g_tx.zeroDmaCalls;
  at(70, [] { RadioAudio::endPlayback(r, RadioAudio::PlaybackEnd::kCancel, "room-leave"); });
  at(130, [] {
    RadioAudio::endPlayback(p, RadioAudio::PlaybackEnd::kDrain, "release");
    r2 = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kRaceRoom, "ROOMKEY-D");
  });
  for (int k = 60; k < 63; k++) sessionFrameAt(150 + 20 * (k - 60), &r2, k);  // after the hand-over
  runFor(800);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why) && heard == std::vector<int>({0, 1, 2, 3, 4, 5, 60, 61, 62}),
        "hold: the private session played whole, the Room's contended frames never, then the Room took over (%s, %zu)",
        why.c_str(), heard.size());
  CHECK(findLog(m, {"[AUDIO][VOICE]", "id=S-HOLD", "end=drained", "contended="}) != "" &&
            findLog(m, {"[AUDIO][VOICE]", "id=S-HOLD", "contended=0 "}) == "",
        "hold: contended frames counted against the holder");
  CHECK(g_tx.zeroDmaCalls == z0, "hold: cancelling the waiting session never silenced the one playing");
  expectQuiescent("session hold");
}

static void testStopIsToneOnly() {
  resetSpeaker();
  size_t m = logMark();
  for (int k = 0; k < 6; k++) submitFrameAt(2 + 20 * k, k);
  at(50, [] { stopCurrentToneSound(); });
  runFor(500);
  bool lr;
  auto out = monoOut(&lr);
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(out, &heard, &why) && heard.size() == 6, "stop: never stops voice (%zu)", heard.size());
  CHECK(findLog(m, {"[AUDIO][VOICE]", "end=idle", "frames=6 ", "queueFull=0 "}) != "",
        "stop: a stream without drops reports queueFull=0 (earlier drops were reset once printed)");
  expectQuiescent("stop voice");
}


// =============================================================================
// Release / resume around OTA/TLS (engine lifecycle)
// =============================================================================
using SoundI2s::ReleaseOwner;
static void pauseTaskAt(uint32_t ms) { at(ms, [] { g_pauseTask = true; }); }
static void expectReleased(const char* name) {
  CHECK(g_life == Life::kReleased && !g_ready, "%s: RELEASED, producers off", name);
  CHECK(!g_tx.installed && g_liveQueues == 0 && g_liveTasks == 0 && g_task == nullptr && g_voiceQueue == nullptr,
        "%s: no driver, queue or task left (installed %d, queues %d, tasks %d)", name, g_tx.installed, g_liveQueues,
        g_liveTasks);
}
static void expectRunning(const char* name) {
  CHECK(g_life == Life::kRunning && g_ready, "%s: RUNNING", name);
  CHECK(g_tx.installed && g_liveQueues == 1 && g_liveTasks == 1 && g_task != nullptr && g_voiceQueue != nullptr,
        "%s: exactly one driver, queue and task (installed %d, queues %d, tasks %d)", name, g_tx.installed,
        g_liveQueues, g_liveTasks);
}
static void expectNoOwnershipViolation(const char* name) {
  CHECK(g_tx.uninstallWithLiveTask == 0, "%s: the driver was never uninstalled while a task existed", name);
  CHECK(g_tx.writesWhileUninstalled == 0, "%s: nothing wrote to an uninstalled driver", name);
  CHECK(g_tx.writesOutsideTask == 0, "%s: every TX write/zero came from the live audio task", name);
}
static bool toneExactAfter(uint16_t f, uint16_t ms) {
  resetSpeaker();
  at(3, [f, ms] { playTone(f, ms, SOUND_NOTIFICATION); });
  runFor(ms + 400);
  bool lr;
  auto out = monoOut(&lr);
  return lr && playedExactly(out, refTone(f, {ms}, 100));
}

static void testReleaseIdle() {
  runFor(100);  // settle: idle
  size_t m = logMark();
  int inst0 = g_tx.installs, uninst0 = g_tx.uninstalls;
  bool ok = SoundI2s::release(ReleaseOwner::kManualCheck, "test-idle");
  CHECK(ok, "release idle: succeeds");
  expectReleased("release idle");
  CHECK(g_tx.uninstalls == uninst0 + 1, "release idle: driver uninstalled once");
  CHECK(findLog(m, {"[AUDIO][RELEASE] ok", "owner=manual-check", "freed="}) != "", "release idle: logged with freed bytes");
  // While released: producers are dropped, nothing touches the (absent) driver.
  resetSpeaker();
  uint64_t gives0 = g_gives;
  at(2, [] { playTone(1000, 100, SOUND_NOTIFICATION); });
  bool voiceRefused = false;
  uint32_t sess = 0;
  at(4, [&] {
    sess = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kBroadcast, "WHILE-RELEASED");
    int16_t f[320];
    voiceFrame(0, f);
    voiceRefused = !SoundI2s::submitVoiceFrame(sess, f, 320, 1.0f);
  });
  runFor(300);
  bool lr;
  CHECK(voiceRefused && lastVoiceSample(monoOut(&lr)) < 0 && g_gives == gives0,
        "while released: tone and voice dropped, task never poked");
  SoundI2s::resume(ReleaseOwner::kManualCheck, "test-idle");
  expectRunning("resume idle");
  CHECK(g_tx.installs == inst0 + 1, "resume idle: driver installed once");
  CHECK(findLog(m, {"[AUDIO][RESUME] ok", "reason=test-idle"}) != "", "resume idle: logged");
  runFor(300);
  CHECK(lastVoiceSample(monoOut(&lr)) < 0 && firstNonZero(monoOut(&lr)) < 0,
        "resume: nothing replayed (the dropped tone/voice never play)");
  CHECK(toneExactAfter(900, 120), "resume: the next tone plays exactly");
  RadioAudio::endPlayback(sess, RadioAudio::PlaybackEnd::kCancel, "test");
  expectNoOwnershipViolation("release idle");
  expectQuiescent("release idle");
}

static void testReleaseMidTone() {
  resetSpeaker();
  at(2, [] { playTone(1000, 3000, SOUND_GAME); });
  pauseTaskAt(400);
  runAll();
  CHECK(g_E.src == Src::kTone, "release mid-tone: the tone is playing");
  uint64_t relUs = g_nowUs;
  int z0 = g_tx.zeroDmaCalls;
  bool ok = SoundI2s::release(ReleaseOwner::kBackgroundCheck, "test-tone");
  CHECK(ok, "release mid-tone: succeeds");
  expectReleased("release mid-tone");
  CHECK(g_tx.zeroDmaCalls == z0 + 1, "release mid-tone: the task silenced the DMA before parking");
  bool lr;
  auto out = monoOut(&lr);
  long last = lastNonZero(out);
  double ms = last >= 0 ? (static_cast<double>(outTimeUs(static_cast<size_t>(last))) - static_cast<double>(relUs)) / 1000.0 : -1;
  CHECK(last >= 0 && ms < 20.0, "release mid-tone: silent right away (last sample %.1f ms after the request)", ms);
  size_t played = 0;
  CHECK(prefixOf(out, out.size(), refTone(1000, {3000}, 100), &played) && played > 0, "release mid-tone: a clean prefix only");
  runFor(200);  // the rest of the scheduled events
  SoundI2s::resume(ReleaseOwner::kBackgroundCheck, "test-tone");
  expectRunning("resume after tone");
  resetSpeaker();
  runFor(500);
  CHECK(firstNonZero(monoOut(&lr)) < 0, "resume after tone: the cut tone does not come back");
  CHECK(toneExactAfter(700, 100), "resume after tone: a new tone plays exactly");
  expectNoOwnershipViolation("release mid-tone");
  expectQuiescent("release mid-tone");
}

static void testReleaseMidVoice() {
  resetSpeaker();
  size_t m = logMark();
  static uint32_t tok = 0;
  tok = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kRaceRoom, "ROOM-OTA");
  for (int k = 0; k < 6; k++) sessionFrameAt(5 + 20 * k, &tok, k);
  pauseTaskAt(50);
  runAll();
  CHECK(g_E.src == Src::kVoice, "release mid-voice: the session is playing");
  bool ok = SoundI2s::release(ReleaseOwner::kInstall, "test-voice");
  CHECK(ok, "release mid-voice: succeeds");
  expectReleased("release mid-voice");
  runFor(20);  // loop ticks print the parked task's report
  CHECK(findLog(m, {"[AUDIO][VOICE]", "id=ROOM-OTA", "end=released"}) != "", "release mid-voice: the session's report says released");
  runFor(200);  // frames 3..5 arrive while released: dropped
  SoundI2s::resume(ReleaseOwner::kInstall, "test-voice");
  expectRunning("resume after voice");
  resetSpeaker();
  for (int k = 10; k < 13; k++) sessionFrameAt(5 + 20 * (k - 10), &tok, k);  // the same (still open) session goes on
  runFor(400);
  bool lr;
  std::vector<int> heard;
  std::string why;
  CHECK(voiceFramesHeard(monoOut(&lr), &heard, &why) && heard == std::vector<int>({10, 11, 12}),
        "resume: the open session continues; nothing from before the release replays (%s, %zu)", why.c_str(), heard.size());
  RadioAudio::endPlayback(tok, RadioAudio::PlaybackEnd::kDrain, "test");
  runFor(200);
  expectNoOwnershipViolation("release mid-voice");
  expectQuiescent("release mid-voice");
}

// With the DMA not draining at all, the task must still see a shutdown
// request within about one write timeout and park -- not only after the 300 ms
// stall limit (which would exceed the loop's 200 ms wait and cancel the
// release). Manual mode cannot run the loop's wait while the task is blocked
// further down the same stack, so the request is posted exactly as release()
// posts it, from the driver write the task is stuck in, and release()'s own
// loop-side steps finish it once the task has parked.
static void testReleaseDuringDeadDma() {
  resetSpeaker();
  uint64_t base = g_nowUs;
  bool stalled = false;
  at(2, [] { playTone(1000, 3000, SOUND_GAME); });
  at(200, [&] { stallDma(); stalled = true; });
  uint64_t reqUs = 0;
  bool tonePlaying = false;
  g_onWrite = [&](size_t, TickType_t) {
    if (g_nowUs < base + 260000ull || reqUs != 0) return;  // ~60 ms into the dead DMA
    tonePlaying = stalled && g_E.src == Src::kTone;
    g_ready = false;
    g_life = Life::kStopping;
    portENTER_CRITICAL(&g_mux);
    g_shutdownRequested = true;
    g_shutdownCommitted = false;
    g_parked = false;
    portEXIT_CRITICAL(&g_mux);
    reqUs = g_nowUs;
    g_onWrite = nullptr;
  };
  runFor(600);
  g_onWrite = nullptr;
  CHECK(reqUs != 0 && tonePlaying, "release dead DMA: requested while the tone was stuck in a write");
  double ms = (static_cast<double>(g_tx.lastZeroDmaUs) - static_cast<double>(reqUs)) / 1000.0;
  CHECK(g_parked && g_shutdownCommitted, "release dead DMA: the task took the request and parked");
  CHECK(ms >= 0 && ms <= 25.0, "release dead DMA: parked within one write timeout (%.1f ms; loop waits 200)", ms);
  if (g_parked) {  // release()'s loop-side steps
    freeEngine();
    g_life = Life::kReleased;
    g_owner = ReleaseOwner::kInstall;
  }
  expectReleased("release dead DMA");
  resumeDma();
  SoundI2s::resume(ReleaseOwner::kInstall, "test-dead-dma");
  expectRunning("resume after dead DMA");
  CHECK(toneExactAfter(600, 100), "resume after dead DMA: a new tone plays exactly");
  expectNoOwnershipViolation("release dead DMA");
  expectQuiescent("release dead DMA");
}

static void testReleaseTimeoutCancel() {
  // The task never gets the CPU: the request times out untaken and is
  // cancelled; the task must never act on it later (no late shutdown).
  resetSpeaker();
  runFor(50);
  size_t m = logMark();
  int uninst0 = g_tx.uninstalls;
  g_taskFrozen = true;
  bool ok = SoundI2s::release(ReleaseOwner::kBackgroundCheck, "test-timeout");
  g_taskFrozen = false;
  CHECK(!ok, "timeout: release reports failure");
  expectRunning("timeout");
  CHECK(g_tx.uninstalls == uninst0, "timeout: nothing freed");
  CHECK(findLog(m, {"[AUDIO][RELEASE] cancelled", "owner=bg-check"}) != "", "timeout: cancellation logged");
  CHECK(!g_shutdownRequested && !g_shutdownCommitted, "timeout: the request is withdrawn, untaken");
  CHECK(toneExactAfter(1000, 150), "timeout: the task keeps playing (it did not shut down late)");
  CHECK(!g_parked && g_life == Life::kRunning, "timeout: still running afterwards");
  CHECK(g_owner == ReleaseOwner::kNone, "timeout: no owner recorded");
  expectNoOwnershipViolation("timeout");
  expectQuiescent("timeout");
}

static void testReleaseCommitStuck() {
  // The task takes the request but never parks: bounded wait, then STUCK --
  // nothing is uninstalled or freed while it may still run.
  resetSpeaker();
  size_t m = logMark();
  at(2, [] { playTone(1000, 3000, SOUND_GAME); });
  pauseTaskAt(300);
  runAll();
  int uninst0 = g_tx.uninstalls;
  g_freezeOnZero = true;  // the task commits, then hangs inside its DMA zero
  uint64_t t0 = g_nowUs;
  bool ok = SoundI2s::release(ReleaseOwner::kBackgroundCheck, "test-stuck");
  double waited = (static_cast<double>(g_nowUs) - static_cast<double>(t0)) / 1000.0;
  CHECK(!ok && g_life == Life::kStuck, "stuck: release fails into STUCK");
  CHECK(g_shutdownCommitted && !g_parked, "stuck: committed, not parked");
  CHECK(g_tx.installed && g_liveQueues == 1 && g_liveTasks == 1 && g_tx.uninstalls == uninst0,
        "stuck: driver, queue and task all kept (nothing freed under a possibly running task)");
  CHECK(waited >= 1100 && waited < 1300, "stuck: bounded wait (%.0f ms)", waited);
  CHECK(findLog(m, {"[AUDIO][RELEASE] STUCK", "nothing freed"}) != "", "stuck: logged");
  CHECK(!SoundI2s::release(ReleaseOwner::kManualCheck, "test-stuck-2") && g_life == Life::kStuck,
        "stuck: a further release is refused");
  for (int i = 0; i < 5; i++) serviceTick();  // the loop keeps running while the task is stuck
  CHECK(g_life == Life::kStuck && g_tx.installed && g_liveQueues == 1 && g_liveTasks == 1 && g_tx.uninstalls == uninst0,
        "stuck: loop ticks free nothing while the task has not parked");
  // The task parks late: the loop then frees it and re-allocates.
  portENTER_CRITICAL(&g_mux);
  g_parked = true;
  portEXIT_CRITICAL(&g_mux);
  g_taskFrozen = false;
  serviceTick();
  expectRunning("stuck recovered");
  CHECK(findLog(m, {"[AUDIO][RELEASE] stuck task parked late"}) != "", "stuck: late park handled and logged");
  runFor(100);
  CHECK(toneExactAfter(800, 100), "stuck recovered: tones play exactly");
  expectNoOwnershipViolation("stuck");
  expectQuiescent("stuck");
}

// Commit race, the other order: the task takes the request just as the loop's
// 200 ms wait runs out, and parks within the bounded extra wait. The loop must
// not cancel (taken) and must free only once the task has parked.
static void testReleaseCommitParksLate() {
  resetSpeaker();
  size_t m = logMark();
  at(2, [] { playTone(1000, 3000, SOUND_GAME); });
  pauseTaskAt(300);
  runAll();
  int uninst0 = g_tx.uninstalls;
  g_freezeOnZero = true;  // commits, then is held inside its DMA zero...
  bool uninstalledEarly = false;
  uint64_t t0 = g_nowUs;
  g_duringLoopDelay = [&] {  // ...until 500 ms, then finishes and parks
    if (g_nowUs < t0 + 500000ull || g_parked) return;
    uninstalledEarly = g_tx.uninstalls != uninst0;
    portENTER_CRITICAL(&g_mux);
    g_parked = true;
    portEXIT_CRITICAL(&g_mux);
    g_taskFrozen = false;
  };
  bool ok = SoundI2s::release(ReleaseOwner::kManualCheck, "test-late-park");
  g_duringLoopDelay = nullptr;
  double waited = (static_cast<double>(g_nowUs) - static_cast<double>(t0)) / 1000.0;
  CHECK(ok, "late park: release succeeds (taken, so never cancelled)");
  CHECK(!uninstalledEarly, "late park: nothing freed before the task parked");
  CHECK(waited >= 500 && waited < 520, "late park: freed right after the park (%.0f ms)", waited);
  CHECK(findLog(m, {"[AUDIO][RELEASE] cancelled"}) == "" && findLog(m, {"STUCK"}) == "", "late park: neither cancelled nor STUCK");
  expectReleased("late park");
  runFor(100);
  SoundI2s::resume(ReleaseOwner::kManualCheck, "test-late-park");
  expectRunning("resume after late park");
  CHECK(toneExactAfter(750, 100), "late park: tones play exactly after resume");
  expectNoOwnershipViolation("late park");
  expectQuiescent("late park");
}

static void testResumeFailures() {
  struct Step { const char* name; bool* flag; };
  Step steps[] = {{"largest_block", nullptr}, {"voice_queue", &g_failQueue}, {"i2s_driver_install", &g_failInstall},
                  {"i2s_set_pin", &g_failPin}, {"i2s_zero_dma_buffer", &g_failZero}, {"audio_task", &g_failTask}};
  for (Step& st : steps) {
    runFor(50);
    size_t m = logMark();
    CHECK(SoundI2s::release(ReleaseOwner::kManualCheck, "test-fail"), "resume fail %s: released", st.name);
    if (st.flag) *st.flag = true;
    else g_fakeLargest = 2000;
    SoundI2s::resume(ReleaseOwner::kManualCheck, "test-fail");
    CHECK(g_life == Life::kRetry && !g_ready, "resume fail %s: RETRY", st.name);
    CHECK(!g_tx.installed && g_liveQueues == 0 && g_liveTasks == 0 && g_task == nullptr && g_voiceQueue == nullptr &&
              !g_driverInstalled,
          "resume fail %s: everything rolled back (installed %d, queues %d, tasks %d)", st.name, g_tx.installed,
          g_liveQueues, g_liveTasks);
    CHECK(findLog(m, {"[AUDIO][RESUME] FAILED", st.name, "retry_in=10s"}) != "", "resume fail %s: logged", st.name);
    runFor(3000);  // retried only after 10 s; still failing meanwhile is fine
    CHECK(g_life == Life::kRetry, "resume fail %s: no retry before 10 s", st.name);
    if (st.flag) *st.flag = false;
    else g_fakeLargest = 90000;
    runFor(8000);  // the service tick retries
    expectRunning(st.name);
    CHECK(findLog(m, {"[AUDIO][RESUME] ok", "reason=retry"}) != "", "resume fail %s: recovered by retry", st.name);
  }
  CHECK(toneExactAfter(1100, 100), "resume failures: tones play exactly afterwards");
  expectNoOwnershipViolation("resume failures");
  expectQuiescent("resume failures");
}

static void testReleaseOwnerTag() {
  runFor(50);
  CHECK(SoundI2s::release(ReleaseOwner::kInstall, "test-owner"), "owner: first release");
  CHECK(!SoundI2s::release(ReleaseOwner::kManualCheck, "test-owner"), "owner: a second owner is refused");
  CHECK(!SoundI2s::release(ReleaseOwner::kInstall, "test-owner"), "owner: the same owner twice is refused");
  SoundI2s::resume(ReleaseOwner::kManualCheck, "test-owner");
  CHECK(g_life == Life::kReleased, "owner: resume by the wrong owner is ignored");
  SoundI2s::resume(ReleaseOwner::kInstall, "test-owner");
  expectRunning("owner");
  SoundI2s::resume(ReleaseOwner::kInstall, "test-owner");
  expectRunning("owner (resume without release ignored)");
  // A release while a resume retry is pending holds the retry back until its own resume.
  CHECK(SoundI2s::release(ReleaseOwner::kManualCheck, "test-owner"), "owner: release for retry case");
  g_failTask = true;
  SoundI2s::resume(ReleaseOwner::kManualCheck, "test-owner");
  g_failTask = false;
  CHECK(g_life == Life::kRetry, "owner: retry pending");
  CHECK(SoundI2s::release(ReleaseOwner::kBackgroundCheck, "test-owner"), "owner: release during RETRY (nothing held)");
  runFor(11000);
  CHECK(g_life == Life::kRetry && !g_tx.installed, "owner: no retry while released by an owner");
  SoundI2s::resume(ReleaseOwner::kBackgroundCheck, "test-owner");
  expectRunning("owner after retry");
  expectNoOwnershipViolation("owner");
  expectQuiescent("owner");
}

static void testReleaseLeakCycles() {
  runFor(50);
  int inst0 = g_tx.installs, uninst0 = g_tx.uninstalls;
  size_t tasks0 = g_allTasks.size();
  bool allOk = true;
  for (int i = 0; i < 1000; i++) {
    if (i % 7 == 0) {
      at(2, [] { playTone(1000, 40, SOUND_NOTIFICATION); });
      pauseTaskAt(10);
      runAll();
      g_pauseTask = false;
    }
    allOk = allOk && SoundI2s::release(i % 2 ? ReleaseOwner::kManualCheck : ReleaseOwner::kBackgroundCheck, "cycle");
    allOk = allOk && !g_tx.installed && g_liveQueues == 0 && g_liveTasks == 0;
    SoundI2s::resume(i % 2 ? ReleaseOwner::kManualCheck : ReleaseOwner::kBackgroundCheck, "cycle");
    allOk = allOk && g_tx.installed && g_liveQueues == 1 && g_liveTasks == 1;
    runFor(60);
  }
  CHECK(allOk, "leak: 1000 release/resume cycles, each leaving exactly 0 then 1 of each resource");
  CHECK(g_tx.installs - inst0 == 1000 && g_tx.uninstalls - uninst0 == 1000 && g_allTasks.size() - tasks0 == 1000,
        "leak: installs %d / uninstalls %d / tasks created %zu all match 1000", g_tx.installs - inst0,
        g_tx.uninstalls - uninst0, g_allTasks.size() - tasks0);
  size_t deleted = 0;
  for (HostTask* t : g_allTasks) deleted += t->deleted ? 1 : 0;
  CHECK(deleted == g_allTasks.size() - 1, "leak: every task but the current one deleted exactly once");
  CHECK(toneExactAfter(600, 80), "leak: tones still exact");
  expectNoOwnershipViolation("leak");
  expectQuiescent("leak");
}

// The OTA background check defers its TLS fetch while Radio voice is heard:
// voiceRecentlyActive() follows the producer's last frame (also one dropped
// while released), for exactly the window asked.
static void testVoiceRecentlyActive() {
  runFor(3000);
  CHECK(!SoundI2s::voiceRecentlyActive(2000), "voice activity: quiet before any frame in the window");
  uint32_t sess = 0;
  at(2, [&] {
    sess = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kBroadcast, "ACT");
    int16_t f[320];
    voiceFrame(0, f);
    SoundI2s::submitVoiceFrame(sess, f, 320, 1.0f);
  });
  runFor(10);
  CHECK(SoundI2s::voiceRecentlyActive(2000), "voice activity: active right after a frame");
  runFor(1900);
  CHECK(SoundI2s::voiceRecentlyActive(2000), "voice activity: still active inside the window");
  runFor(200);
  CHECK(!SoundI2s::voiceRecentlyActive(2000), "voice activity: over once the window has passed");
  RadioAudio::endPlayback(sess, RadioAudio::PlaybackEnd::kCancel, "test");
  CHECK(SoundI2s::release(ReleaseOwner::kInstall, "test-activity"), "voice activity: released");
  at(2, [&] {
    int16_t f[320];
    voiceFrame(0, f);
    SoundI2s::submitVoiceFrame(sess, f, 320, 1.0f);  // dropped (released), but still Radio activity
  });
  runFor(10);
  CHECK(SoundI2s::voiceRecentlyActive(2000), "voice activity: a frame dropped while released still counts");
  SoundI2s::resume(ReleaseOwner::kInstall, "test-activity");
  expectRunning("voice activity");
  runFor(2500);
  expectQuiescent("voice activity");
}

static void testMemoryReport() {
  printf("MEASURE host sizes (x86-64; ESP32 target figures differ): VoiceItem=%zu Engine=%zu ToneRequest=%zu\n",
         sizeof(VoiceItem), sizeof(Engine), sizeof(ToneRequest));
  printf("MEASURE ESP32 allocations (by construction, not measured): DMA %d x %d x 4 B = %d B, voice queue %u x %u B "
         "= %u B + queue header, task stack %u B + TCB\n",
         kDmaBufCount, kDmaBufLen, kDmaBufCount * kDmaBufLen * 4, static_cast<unsigned>(kVoiceQueueDepth),
         static_cast<unsigned>(sizeof(VoiceItem)), static_cast<unsigned>(kVoiceQueueDepth * sizeof(VoiceItem)),
         static_cast<unsigned>(kTaskStackBytes));
  CHECK(sizeof(VoiceItem) == 652, "memory: VoiceItem is 652 B (same on ESP32: no pointers)");
}

static int runManual() {
  testInit();
  testSingleTone();
  testSequence();
  testVolume();
  testVolumeDuringTone();
  testPartialAndZeroWrites();
  testStall();
  testStopDuringBlockedWrite();
  testStopDuringDeadDma();
  testReplaceTone();
  testVoice();
  testVoicePreemptsTone();
  testToneDuringVoice();
  testQueueSaturationAndStale();
  testWakeups();
  testStopIsToneOnly();
  testStaleFrameDoesNotDisturbTone();
  testRequestDuringStopProcessing();
  testSessionDrain();
  testSessionCancel();
  testCancelDuringBlockedVoiceWrite();
  testCancelBeforePlayback();
  testSessionReplacement();
  testRadioToRaceSwitch();
  testSessionHoldsSpeaker();
  testReleaseIdle();
  testReleaseMidTone();
  testReleaseMidVoice();
  testReleaseDuringDeadDma();
  testReleaseTimeoutCancel();
  testReleaseCommitStuck();
  testReleaseCommitParksLate();
  testResumeFailures();
  testReleaseOwnerTag();
  testReleaseLeakCycles();
  testVoiceRecentlyActive();
  testMemoryReport();
  if (getenv("AUDIO_DEBUG")) for (auto& l : g_log) printf("LOG %s", l.c_str());
  for (HostTask* t : g_allTasks) delete t;  // the fake keeps every task record for auditing until here
  g_allTasks.clear();
  g_hostTask = nullptr;
  printf("audio manual: %d checks, %d failures -> %s\n", g_checks, g_failures, g_failures ? "FAILED" : "passed");
  return g_failures ? 1 : 0;
}

static int runInitFail(const std::string& step) {
  if (step == "queue") g_failQueue = true;
  else if (step == "install") g_failInstall = true;
  else if (step == "pin") g_failPin = true;
  else if (step == "zero") g_failZero = true;
  else if (step == "task") g_failTask = true;
  else return 2;
  size_t m = logMark();
  for (auto& s : services()) if (s.init) s.init();
  CHECK(!g_ready, "initfail %s: engine disabled", step.c_str());
  CHECK(findLog(m, {"[AUDIO][INIT] FAILED"}) != "", "initfail %s: failure logged", step.c_str());
  CHECK(g_liveQueues == 0, "initfail %s: voice queue freed", step.c_str());
  CHECK(!g_tx.installed, "initfail %s: TX driver not left installed", step.c_str());
  CHECK(g_hostTask == nullptr || step != "task", "initfail %s: no task", step.c_str());
  int16_t s[320] = {1};
  uint32_t sess = RadioAudio::beginPlayback(RadioAudio::PlaybackSource::kPrivate, "INITFAIL");
  CHECK(sess != 0 && !SoundI2s::submitVoiceFrame(sess, s, 320, 1.0f), "initfail %s: voice refused", step.c_str());
  RadioAudio::playFrame(sess, s, 320);
  RadioAudio::endPlayback(sess, RadioAudio::PlaybackEnd::kCancel, "initfail");
  playTone(1000, 100, SOUND_NOTIFICATION);
  static const uint16_t durs[] = {50, 20, 50};
  playToneSequence(600, durs, 3, SOUND_GAME);
  stopCurrentToneSound();
  CHECK(g_tx.writeCalls == 0 && g_gives == 0, "initfail %s: nothing written, no task poked", step.c_str());
  printf("audio initfail=%s: %d checks, %d failures -> %s\n", step.c_str(), g_checks, g_failures,
         g_failures ? "FAILED" : "passed");
  return g_failures ? 1 : 0;
}

// =============================================================================
// Threads mode (real concurrency; run under TSan)
// =============================================================================
static int runThreads(int ms) {
  g_threads = true;
  for (auto& s : services()) if (s.init) s.init();
  CHECK(g_ready, "threads: engine ready");
  std::atomic<bool> dmaRun{true};
  std::thread dma([&] {
    while (dmaRun) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      std::lock_guard<std::mutex> lk(g_txMutex);
      dmaProcess(static_cast<uint64_t>(millis()) * 1000);
      g_txCv.notify_all();
    }
  });
  std::mt19937 rng(777);
  int nextVoice = 0;
  uint32_t sess = SoundI2s::beginVoiceSession(SoundI2s::VoiceSource::kBroadcast, "THREADS");
  bool released = false;
  int releases = 0, releaseFailures = 0;
  uint32_t end = millis() + ms;
  static const uint16_t seq[] = {30, 20, 40, 20, 30};
  while (millis() < end) {
    int r = rng() % 100;
    if (r < 10) playTone(600 + rng() % 900, 20 + rng() % 200, (rng() & 1) ? SOUND_GAME : SOUND_NOTIFICATION);
    else if (r < 15) playToneSequence(600, seq, 5, SOUND_GAME);
    else if (r < 20) stopCurrentToneSound();
    else if (r < 23) setRadioAudioActive(rng() & 1);
    else if (r < 25) {
      if (g_ready) xTaskNotifyGive(g_task);  // a stale doorbell (only while a task exists)
    } else if (r < 31) {  // an OTA/TLS window: release, then resume on a later pass
      if (!released) {
        if (SoundI2s::release(SoundI2s::ReleaseOwner::kManualCheck, "threads")) {
          released = true;
          releases++;
        } else {
          releaseFailures++;
        }
      } else {
        SoundI2s::resume(SoundI2s::ReleaseOwner::kManualCheck, "threads");
        released = false;
      }
    } else if (r < 33) {  // the session ends (drain or cancel) and the next one opens
      SoundI2s::endVoiceSession(sess, (rng() & 1) ? SoundI2s::VoiceEnd::kDrain : SoundI2s::VoiceEnd::kCancel, "threads");
      sess = SoundI2s::beginVoiceSession(static_cast<SoundI2s::VoiceSource>(1 + rng() % 3), "THREADS");
    } else if (r < 37) std::this_thread::sleep_for(std::chrono::milliseconds(150 + rng() % 150));  // let it go idle
    else if (r < 60) {
      int burst = 1 + rng() % 4;
      for (int b = 0; b < burst; b++) {
        int16_t s[320];
        // Every sample of frame n carries the tag 10000 + n (n < 20000 in any run): a frame
        // heard again after another one, or an older frame after a newer, is a repeat/reorder.
        for (int i = 0; i < 320; i++) s[i] = static_cast<int16_t>(10000 + nextVoice % 20000);
        nextVoice++;
        // Unit scale keeps the sample tags intact while the volume changes at random
        // (playFrame()'s own scaling is covered in manual mode).
        SoundI2s::submitVoiceFrame(sess, s, 320, 1.0f);
      }
    }
    if (rng() % 4 == 0) g_volume = static_cast<uint8_t>(rng() % 101);
    loopTicks();
    std::this_thread::sleep_for(std::chrono::milliseconds(rng() % 25));
  }
  g_volume = 100;
  setRadioAudioActive(false);
  if (released) SoundI2s::resume(SoundI2s::ReleaseOwner::kManualCheck, "threads");
  CHECK(releases >= 3 && releaseFailures == 0 && g_life == Life::kRunning,
        "threads: %d releases under load, %d failed (the task always parked in time); running at the end", releases,
        releaseFailures);
  SoundI2s::endVoiceSession(sess, SoundI2s::VoiceEnd::kDrain, "threads-end");
  for (int i = 0; i < 40; i++) {  // drain (hangover + DMA ring) while the loop keeps ticking
    loopTicks();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  uint64_t callsAtRest;
  {
    std::lock_guard<std::mutex> lk(g_txMutex);
    callsAtRest = g_tx.writeCalls;
  }
  for (int i = 0; i < 30; i++) {
    loopTicks();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(findLog(0, {"[AUDIO][VOICE] src=", "end=", "stackFreeMin="}) != "", "threads: the loop printed the task's reports");
  {
    std::lock_guard<std::mutex> lk(g_txMutex);
    CHECK(g_tx.writeCalls == callsAtRest, "threads: no writes while idle (%llu -> %llu)",
          static_cast<unsigned long long>(callsAtRest), static_cast<unsigned long long>(g_tx.writeCalls));
    CHECK(g_tx.writesOutsideTask == 0, "threads: every TX write came from the audio task");
    CHECK(g_tx.uninstallWithLiveTask == 0 && g_tx.writesWhileUninstalled == 0,
          "threads: never uninstalled under a live task, never written while uninstalled");
    bool lr = true, ordered = true;
    long prev = -1, run = 0;
    std::set<long> seenFrames;
    size_t tailStart = g_tx.out.size() > 2 * 16 * 200 ? g_tx.out.size() - 2 * 16 * 200 : 0;  // last 200 ms
    bool tailSilent = true;
    for (size_t i = 0; i + 1 < g_tx.out.size(); i += 2) {
      if (g_tx.out[i] != g_tx.out[i + 1]) lr = false;
      int v = g_tx.out[i];
      if (i >= tailStart && v != 0) tailSilent = false;
      if (v >= 10000) {
        long frame = v - 10000;
        if (prev >= 0 && frame < prev) ordered = false;  // an older frame after a newer one
        if (frame != prev && seenFrames.count(frame)) ordered = false;  // a frame heard again later
        run = frame == prev ? run + 1 : 1;
        if (run > 320) ordered = false;  // a frame replayed back to back, or samples duplicated within it
        seenFrames.insert(frame);
        prev = frame;
      }
    }
    CHECK(lr, "threads: L == R throughout");
    CHECK(ordered, "threads: voice samples never repeated or reordered");
    CHECK(tailSilent, "threads: silent at rest");
    uint64_t takes, forever, gives;
    {
      std::lock_guard<std::mutex> rl(g_rtosMutex);
      takes = g_takeCalls;
      forever = g_blockForever;
      gives = g_gives;
    }
    CHECK(forever >= static_cast<uint64_t>(std::max(3, ms / 500)), "threads: the task went idle (blocked without timeout) between bursts (%llu)",
          static_cast<unsigned long long>(forever));
    printf("MEASURE threads: %llu write calls, %llu zero, %zu frames clocked out, %llu takes (%llu blocking forever), "
           "%llu gives\n",
           static_cast<unsigned long long>(g_tx.writeCalls), static_cast<unsigned long long>(g_tx.zeroCalls),
           g_tx.out.size() / 2, static_cast<unsigned long long>(takes), static_cast<unsigned long long>(forever),
           static_cast<unsigned long long>(gives));
  }
  g_shutdown = true;
  {
    std::lock_guard<std::mutex> lk(g_rtosMutex);
    g_notifyCv.notify_all();
  }
  g_txCv.notify_all();
  for (HostTask* t : g_allTasks) if (t->thread.joinable()) t->thread.join();
  for (HostTask* t : g_allTasks) delete t;
  g_allTasks.clear();
  dmaRun = false;
  dma.join();
  printf("audio threads: %d checks, %d failures -> %s\n", g_checks, g_failures, g_failures ? "FAILED" : "passed");
  return g_failures ? 1 : 0;
}

int main(int argc, char** argv) {
  std::string mode = argc > 1 ? argv[1] : "manual";
  if (mode == "manual") return runManual();
  if (mode.rfind("initfail=", 0) == 0) return runInitFail(mode.substr(9));
  if (mode == "threads") return runThreads(argc > 2 ? atoi(argv[2]) : 3000);
  printf("usage: %s manual | initfail=<queue|install|pin|zero|task> | threads [ms]\n", argv[0]);
  return 2;
}
