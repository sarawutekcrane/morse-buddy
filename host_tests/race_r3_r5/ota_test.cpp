// HOST TEST (not firmware): the audio-engine hand-back around every TLS entry
// point of the ACTUAL src/ota/ota_manager.cpp (included below), against a
// recording SoundI2s fake. Checks, per path, that the audio engine is released
// while OtaHttps::fetchManifest()/downloadAndInstall() run, that it is resumed
// afterwards exactly once by the same owner, and that the background check
// NEVER runs its TLS fetch while the engine holds its memory: it defers while
// voice is active or the release is refused, and is skipped for the boot
// after 60 s. The lifecycle of the engine itself (release/resume, STUCK,
// rollback) is covered by audio_test.cpp against the ACTUAL sound_i2s.cpp.
//
// Build: g++ -std=gnu++17 -I fake_ota -I fake -I ../../src ota_test.cpp
#include <functional>
#include <string>
#include <vector>

#include "ota/ota_manager.cpp"

// ---------------------------------------------------------------- harness --
std::string g_otaLog;
HostSerial Serial;
HostEsp ESP;
HostLittleFS LittleFS;
HostUpdate Update;
static uint32_t g_now = 1000;
uint32_t millis() { return g_now; }
void delay(uint32_t ms) { g_now += ms; }
void yield() {}
static uint32_t g_freeHeap = 120000;
static int g_guardReadsWithAudioHeld = 0, g_guardReads = 0;
static bool audioHeld();
uint32_t HostEsp::getFreeHeap() {
  g_guardReads++;
  if (audioHeld()) g_guardReadsWithAudioHeld++;  // only the install's heap guard reads this
  return g_freeHeap;
}
size_t heap_caps_get_free_size(uint32_t) { return g_freeHeap; }
size_t heap_caps_get_minimum_free_size(uint32_t) { return g_freeHeap; }
size_t heap_caps_get_largest_free_block(uint32_t) { return g_freeHeap / 2; }

static int g_failures = 0, g_checks = 0;
#define CHECK(cond, msg)                                                   \
  do {                                                                     \
    g_checks++;                                                            \
    if (!(cond)) {                                                         \
      g_failures++;                                                        \
      printf("FAIL %s:%d %s  [%s]\n", __FILE__, __LINE__, msg, #cond);     \
    }                                                                      \
  } while (0)

// ---- SoundI2s fake: an owner tag like the real one (one holder at a time)
namespace SoundI2s {
static ReleaseOwner g_holder = ReleaseOwner::kNone;
static bool g_refuse = false;      // the engine cannot be released (task stuck)
static bool g_voiceActive = false;
static int g_releaseOk = 0, g_releaseRefused = 0, g_resumes = 0, g_resumeIgnored = 0;
static std::vector<std::string> g_calls;
bool release(ReleaseOwner owner, const char* reason) {
  g_calls.push_back(std::string("release:") + reason);
  if (owner == ReleaseOwner::kNone || g_holder != ReleaseOwner::kNone || g_refuse) {
    g_releaseRefused++;
    return false;
  }
  g_holder = owner;
  g_releaseOk++;
  return true;
}
void resume(ReleaseOwner owner, const char* reason) {
  g_calls.push_back(std::string("resume:") + reason);
  if (owner == ReleaseOwner::kNone || owner != g_holder) {
    g_resumeIgnored++;
    return;
  }
  g_holder = ReleaseOwner::kNone;
  g_resumes++;
}
bool voiceRecentlyActive(uint32_t) { return g_voiceActive; }
}  // namespace SoundI2s
static bool audioHeld() { return SoundI2s::g_holder == SoundI2s::ReleaseOwner::kNone; }

// ---- OtaHttps fake: records whether the engine was held at each TLS call
static int g_tlsCalls = 0, g_tlsWithAudioHeld = 0;
static OtaHttps::Result g_fetchResult = OtaHttps::Result::OK;
static OtaHttps::Result g_installResult = OtaHttps::Result::OK;
static uint32_t g_manifestBuild = FW_BUILD_NUMBER + 1;
static std::function<void()> g_duringTls;  // runs inside the TLS call (e.g. a resume attempt)
static void tlsEntered() {
  g_tlsCalls++;
  if (audioHeld()) g_tlsWithAudioHeld++;
  if (g_duringTls) g_duringTls();
}
namespace OtaHttps {
const char* resultToString(Result r) { return r == Result::OK ? "OK" : "FAILED"; }
Result fetchManifest(OtaManifest::Manifest* m) {
  tlsEntered();
  memset(m, 0, sizeof(*m));
  m->build = g_manifestBuild;
  m->size = 1000;
  snprintf(m->hardware, sizeof(m->hardware), "%s", OtaConfig::kHardwareId);
  snprintf(m->version, sizeof(m->version), "9.9.9");
  return g_fetchResult;
}
Result downloadAndInstall(const OtaManifest::Manifest&, ProgressFn) {
  tlsEntered();
  return g_installResult;
}
}  // namespace OtaHttps

// ---- background task: created, run later by the test (it is on core 0)
static TaskFunction_t g_pendingTask = nullptr;
static bool g_failTaskCreate = false;
static int g_tasksCreated = 0;
struct TaskExit {};
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char*, uint32_t, void*, UBaseType_t, TaskHandle_t*,
                                   BaseType_t) {
  if (g_failTaskCreate) return pdFAIL;
  g_tasksCreated++;
  g_pendingTask = fn;
  return pdPASS;
}
void vTaskDelete(TaskHandle_t) { throw TaskExit{}; }
static void runBackgroundTask() {
  TaskFunction_t fn = g_pendingTask;
  g_pendingTask = nullptr;
  if (fn == nullptr) return;
  try {
    fn(nullptr);
  } catch (const TaskExit&) {
  }
}

// ---- the rest of the firmware this file links against (inert)
static bool g_wifi = true, g_ntp = true;
static uint8_t g_battery = 100;
namespace WifiManager {
bool isConnected() { return g_wifi; }
bool isNtpSynced() { return g_ntp; }
}  // namespace WifiManager
namespace Power {
uint8_t getBatteryPercent() { return g_battery; }
}  // namespace Power
static int g_sleepSuspended = 0, g_radioMaint = 0, g_mqttMaint = 0, g_toneStops = 0;
namespace Sleep {
void setSuspended(bool s) { g_sleepSuspended += s ? 1 : -1; }
}  // namespace Sleep
namespace RadioTransport {
void setMaintenanceModeActive(bool a) { g_radioMaint += a ? 1 : -1; }
}  // namespace RadioTransport
namespace MqttManager {
void setMaintenanceModeActive(bool a) { g_mqttMaint += a ? 1 : -1; }
}  // namespace MqttManager
void stopCurrentToneSound() { g_toneStops++; }
static Preferences g_core, g_wifiPrefs;
namespace Storage {
Preferences& core() { return g_core; }
Preferences& wifi() { return g_wifiPrefs; }
}  // namespace Storage
void Adafruit_ST7789::fillRect(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
static Adafruit_ST7789 g_tft;
namespace Display {
Adafruit_ST7789& tft() { return g_tft; }
void clearContentArea() {}
void drawStatusBar() {}
void setFont(Font) {}
int16_t lineHeight() { return 16; }
void printLine(int16_t, int16_t, const char*) {}
int16_t textWidth(const char* t) { return static_cast<int16_t>(strlen(t) * 8); }
}  // namespace Display
namespace Input {
void update() {}
bool popEvent(InputEvent&) { return false; }
bool isMenuConfirm(const InputEvent&) { return false; }
bool isBack(const InputEvent&) { return false; }
}  // namespace Input
namespace Menu {
bool consumeJustEntered() { return false; }
void goBack() {}
}  // namespace Menu
bool registerAppService(const AppService&) { return true; }
const esp_partition_t* esp_ota_get_running_partition() { return nullptr; }
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t*) { return nullptr; }
const esp_partition_t* esp_ota_get_last_invalid_partition() { return nullptr; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t*, esp_ota_img_states_t*) { return -1; }
esp_err_t esp_ota_mark_app_valid_cancel_rollback() { return ESP_OK; }
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot() { return ESP_OK; }

// ------------------------------------------------------------------- tests --
using namespace Ota;
static void reset() {
  SoundI2s::g_holder = SoundI2s::ReleaseOwner::kNone;
  SoundI2s::g_refuse = false;
  SoundI2s::g_voiceActive = false;
  SoundI2s::g_releaseOk = SoundI2s::g_releaseRefused = SoundI2s::g_resumes = SoundI2s::g_resumeIgnored = 0;
  SoundI2s::g_calls.clear();
  g_tlsCalls = g_tlsWithAudioHeld = 0;
  g_guardReadsWithAudioHeld = 0;
  g_guardReads = 0;
  g_fetchResult = g_installResult = OtaHttps::Result::OK;
  g_manifestBuild = FW_BUILD_NUMBER + 1;
  g_duringTls = nullptr;
  g_pendingTask = nullptr;
  g_failTaskCreate = false;
  g_tasksCreated = 0;
  g_wifi = g_ntp = true;
  g_battery = 100;
  g_freeHeap = 120000;
  g_otaLog.clear();
  // background-check state (the anonymous namespace of the included file)
  g_backgroundCheckDone = false;
  g_backgroundCheckRunning.store(false);
  g_backgroundEligible = false;
  g_backgroundEligibleSinceMs = 0;
  g_backgroundNextTryMs = 0;
  g_backgroundAudioReleased = false;
  g_maintenanceActive = false;
  g_maintenanceAudioReleased = false;
  g_mqttMaint = g_radioMaint = g_sleepSuspended = g_toneStops = 0;
}
static bool logHas(const char* s) { return g_otaLog.find(s) != std::string::npos; }
// One background tick, then the task (if one started) to completion.
static void tickBackground() { serviceTick(); }

static void testBackgroundHappyPath() {
  reset();
  g_now = 50000;
  tickBackground();
  CHECK(SoundI2s::g_releaseOk == 1 && g_tasksCreated == 1, "bg: released, then the TLS task started");
  CHECK(!audioHeld(), "bg: engine released while the task is pending");
  // The engine must stay released while the task runs: ticks during it do not resume.
  tickBackground();
  CHECK(SoundI2s::g_resumes == 0, "bg: no resume while the task is still running");
  g_duringTls = [] { tickBackground(); };  // a loop tick in the middle of the TLS fetch
  runBackgroundTask();
  CHECK(g_tlsCalls == 1 && g_tlsWithAudioHeld == 0, "bg: TLS ran with the engine released");
  CHECK(SoundI2s::g_resumes == 0, "bg: resume waits for the task's flag (TLS objects gone)");
  tickBackground();
  CHECK(SoundI2s::g_resumes == 1 && audioHeld(), "bg: resumed on the next tick after the task finished");
  for (int i = 0; i < 5; i++) tickBackground();
  CHECK(SoundI2s::g_resumes == 1 && SoundI2s::g_releaseOk == 1 && g_tlsCalls == 1, "bg: once per boot, no repeat");
  CHECK(SoundI2s::g_resumeIgnored == 0, "bg: no mismatched resume");
}

static void testBackgroundWaitsForNetwork() {
  reset();
  g_wifi = false;
  for (int i = 0; i < 3; i++) { g_now += 30000; tickBackground(); }
  CHECK(SoundI2s::g_calls.empty() && g_tlsCalls == 0, "bg: nothing before Wi-Fi");
  g_wifi = true;
  g_ntp = false;
  g_now += 90000;
  tickBackground();
  CHECK(SoundI2s::g_calls.empty(), "bg: nothing before NTP (and the 60 s window has not started)");
  g_ntp = true;
  tickBackground();
  CHECK(SoundI2s::g_releaseOk == 1 && g_tasksCreated == 1, "bg: starts once eligible");
}

static void testBackgroundDefersOnVoiceThenRuns() {
  reset();
  g_now = 10000;
  SoundI2s::g_voiceActive = true;
  tickBackground();
  CHECK(SoundI2s::g_releaseOk == 0 && SoundI2s::g_releaseRefused == 0, "bg voice: no release attempt while voice plays");
  CHECK(logHas("deferred: radio voice active"), "bg voice: deferral logged with its reason");
  CHECK(g_tasksCreated == 0 && g_tlsCalls == 0, "bg voice: no TLS");
  g_now += 1000;
  tickBackground();
  CHECK(SoundI2s::g_calls.empty(), "bg voice: retry gated to 5 s");
  g_now += 4500;
  SoundI2s::g_voiceActive = false;
  tickBackground();
  CHECK(SoundI2s::g_releaseOk == 1 && g_tasksCreated == 1, "bg voice: runs once voice stops");
  runBackgroundTask();
  tickBackground();
  CHECK(g_tlsWithAudioHeld == 0 && audioHeld() && SoundI2s::g_resumes == 1, "bg voice: released for TLS, resumed after");
}

static void testBackgroundSkipsAfter60sWhenNotReleased() {
  for (int variant = 0; variant < 2; variant++) {
    reset();
    g_now = 20000;
    if (variant == 0) SoundI2s::g_refuse = true; else SoundI2s::g_voiceActive = true;
    for (int i = 0; i < 40; i++) { tickBackground(); g_now += 1000; }  // 40 s: still deferring
    CHECK(!g_backgroundCheckDone && g_tasksCreated == 0, "bg skip: still deferring before 60 s");
    for (int i = 0; i < 40; i++) { tickBackground(); g_now += 1000; }
    CHECK(g_backgroundCheckDone, "bg skip: given up within a bounded time");
    CHECK(g_tasksCreated == 0 && g_tlsCalls == 0, "bg skip: TLS never ran with audio held");
    CHECK(logHas(variant == 0 ? "skipped for this boot: audio engine not released"
                              : "skipped for this boot: radio voice active"),
          "bg skip: skip logged with its reason");
    int refusedBefore = SoundI2s::g_releaseRefused;
    size_t callsBefore = SoundI2s::g_calls.size();
    for (int i = 0; i < 30; i++) { tickBackground(); g_now += 1000; }
    CHECK(SoundI2s::g_calls.size() == callsBefore && SoundI2s::g_releaseRefused == refusedBefore,
          "bg skip: no further attempts this boot");
    CHECK(SoundI2s::g_resumes == 0 && SoundI2s::g_resumeIgnored == 0, "bg skip: nothing to resume");
    if (variant == 0) CHECK(SoundI2s::g_releaseRefused >= 10 && SoundI2s::g_releaseRefused <= 14, "bg skip: retried every 5 s");
  }
}

static void testBackgroundRefusedThenReleased() {
  reset();
  g_now = 30000;
  SoundI2s::g_refuse = true;
  tickBackground();
  CHECK(logHas("deferred: audio engine not released"), "bg refused: deferred");
  g_now += 4999;
  tickBackground();
  CHECK(SoundI2s::g_releaseRefused == 1, "bg refused: retry not before 5 s");
  g_now += 2;
  SoundI2s::g_refuse = false;  // e.g. a STUCK task parked late and was freed
  tickBackground();
  CHECK(g_tasksCreated == 1 && !audioHeld(), "bg refused: runs once released");
  runBackgroundTask();
  tickBackground();
  CHECK(g_tlsWithAudioHeld == 0 && SoundI2s::g_resumes == 1, "bg refused: released for TLS, resumed after");
}

static void testBackgroundTaskCreateFails() {
  reset();
  g_failTaskCreate = true;
  tickBackground();
  CHECK(!audioHeld() && g_tlsCalls == 0, "bg no task: released, no TLS");
  tickBackground();
  CHECK(audioHeld() && SoundI2s::g_resumes == 1, "bg no task: engine resumed on the next tick");
  CHECK(logHas("could not start its task"), "bg no task: logged");
}

static void runCheckingState() {
  g_uiState = UiState::CHECKING;
  g_checkingDrawn = true;
  screenFirmwareUpdate();
}

static void testManualCheck() {
  for (int variant = 0; variant < 3; variant++) {
    reset();
    g_backgroundCheckDone = true;
    if (variant == 1) g_fetchResult = OtaHttps::Result::HTTPS_CONNECT_FAILED;
    if (variant == 2) g_manifestBuild = FW_BUILD_NUMBER;  // up to date
    runCheckForUpdateBlocking();
    CHECK(g_tlsCalls == 1 && g_tlsWithAudioHeld == 0, "manual: TLS with the engine released");
    CHECK(SoundI2s::g_releaseOk == 1 && SoundI2s::g_resumes == 1 && audioHeld(), "manual: resumed right after the fetch");
    CHECK(SoundI2s::g_calls.size() == 2 && SoundI2s::g_calls[1] == "resume:ota-manual-check-end", "manual: release, resume");
  }
  // Not connected / no time / placeholder server: no TLS, no release.
  reset();
  g_backgroundCheckDone = true;
  g_wifi = false;
  runCheckForUpdateBlocking();
  CHECK(SoundI2s::g_calls.empty() && g_tlsCalls == 0, "manual offline: nothing touched");
  // Release refused (Fix A, Owner-approved change; Round 3 proceeded with the
  // engine held, which is the heap low point S4 forbids): the check does not
  // start TLS, shows the existing SERVER_ERROR screen (Retry / Back), and
  // resumes nothing it did not release.
  reset();
  g_backgroundCheckDone = true;
  SoundI2s::g_refuse = true;
  runCheckForUpdateBlocking();
  CHECK(g_tlsCalls == 0, "manual refused: TLS not started with the engine held");
  CHECK(g_uiState == UiState::SERVER_ERROR && strcmp(g_errorMsg, "Audio busy - try again") == 0,
        "manual refused: SERVER_ERROR 'Audio busy - try again'");
  CHECK(SoundI2s::g_resumes == 0 && SoundI2s::g_resumeIgnored == 0, "manual refused: no resume of what was not released");
  CHECK(logHas("manual check not started: audio engine not released"), "manual refused: logged");
  // Retry (the screen's existing first option) once the engine can be released: the check runs normally.
  SoundI2s::g_refuse = false;
  selectRetryCheck();
  CHECK(g_uiState == UiState::CHECKING, "manual refused: Retry goes back to CHECKING");
  runCheckingState();
  CHECK(g_tlsCalls == 1 && g_tlsWithAudioHeld == 0 && SoundI2s::g_resumes == 1 && audioHeld(),
        "manual refused: Retry then checks with the engine released, and resumes it");
  CHECK(g_uiState == UiState::UPDATE_AVAILABLE, "manual refused: Retry reaches the normal result");
  // Back (the screen's existing second option) returns to the main screen.
  reset();
  g_backgroundCheckDone = true;
  SoundI2s::g_refuse = true;
  runCheckForUpdateBlocking();
  selectBackToMain();
  CHECK(g_uiState == UiState::MAIN && g_tlsCalls == 0, "manual refused: Back returns to MAIN");
}

static void testManualWaitsForBackgroundHandBack() {
  reset();
  g_now = 50000;
  tickBackground();  // background released the engine and started its task
  runCheckingState();
  CHECK(g_tlsCalls == 0, "manual vs bg: waits while the background task runs");
  runBackgroundTask();
  runCheckingState();  // the task is done but the engine is not yet handed back
  CHECK(g_tlsCalls == 1, "manual vs bg: the background task's own fetch only");
  CHECK(SoundI2s::g_releaseRefused == 0, "manual vs bg: never asks while the background check holds the engine");
  tickBackground();  // the background check resumes the engine
  runCheckingState();
  CHECK(g_tlsCalls == 2 && g_tlsWithAudioHeld == 0, "manual vs bg: manual check then runs, released");
  CHECK(SoundI2s::g_releaseOk == 2 && SoundI2s::g_resumes == 2 && audioHeld(), "manual vs bg: each owner resumed its own");
  CHECK(SoundI2s::g_releaseRefused == 0 && SoundI2s::g_resumeIgnored == 0, "manual vs bg: no owner conflict");
}

static void testInstall() {
  // LOW_HEAP: released before the guard, resumed when the guard refuses.
  reset();
  g_backgroundCheckDone = true;
  runCheckForUpdateBlocking();
  g_freeHeap = 50000;
  beginInstallFlow();
  CHECK(g_uiState == UiState::LOW_HEAP, "install low heap: guard refused");
  CHECK(g_guardReadsWithAudioHeld == 0, "install: the heap guard reads the heap with the engine released");
  CHECK(SoundI2s::g_releaseOk == 2 && SoundI2s::g_resumes == 2 && audioHeld(), "install low heap: released then resumed");
  // Install failure: resumed on leaveMaintenanceMode.
  reset();
  g_backgroundCheckDone = true;
  runCheckForUpdateBlocking();
  beginInstallFlow();
  CHECK(g_uiState == UiState::PREPARING && !audioHeld(), "install: engine released through PREPARING");
  CHECK(g_toneStops > 0, "install: tones stopped before the release");
  g_installResult = OtaHttps::Result::DOWNLOAD_INTERRUPTED;
  runDownloadAndInstallBlocking();
  CHECK(g_tlsWithAudioHeld == 0, "install fail: download TLS with the engine released");
  CHECK(g_uiState == UiState::FAILED && audioHeld() && SoundI2s::g_resumes == 2, "install fail: engine resumed");
  CHECK(g_mqttMaint == 0 && g_radioMaint == 0 && g_sleepSuspended == 0, "install fail: maintenance left cleanly");
  // Install success: restarts with the engine still released (no resume needed).
  reset();
  g_backgroundCheckDone = true;
  runCheckForUpdateBlocking();
  beginInstallFlow();
  bool restarted = false;
  try {
    runDownloadAndInstallBlocking();
  } catch (const EspRestart&) {
    restarted = true;
  }
  CHECK(restarted && g_tlsWithAudioHeld == 0, "install ok: TLS released, then restart");
  // Release refused for the install (Fix B, Owner-approved change; Round 3 went
  // on to the heap guard with the engine held): no download, maintenance left
  // completely, the existing LOW_HEAP screen, the 80 KB guard not even read.
  reset();
  g_backgroundCheckDone = true;
  g_maintenanceActive = false;
  SoundI2s::g_refuse = true;
  beginInstallFlow();
  CHECK(g_uiState == UiState::LOW_HEAP && !g_maintenanceAudioReleased, "install refused: LOW_HEAP, not released");
  CHECK(!g_maintenanceActive && g_mqttMaint == 0 && g_radioMaint == 0 && g_sleepSuspended == 0,
        "install refused: maintenance mode left completely (Sleep, Radio, MQTT restored)");
  CHECK(g_guardReads == 0, "install refused: backed out before the heap guard");
  CHECK(logHas("install not started: audio engine not released"), "install refused: logged");
  CHECK(SoundI2s::g_resumes == 0 && SoundI2s::g_resumeIgnored == 0, "install refused: no resume of what was not released");
  CHECK(g_tlsCalls == 0, "install refused: no TLS download started");
  // LOW_HEAP's existing confirm/back returns to MAIN; a later install with the engine releasable succeeds.
  reset();
  g_backgroundCheckDone = true;
  SoundI2s::g_refuse = true;
  beginInstallFlow();
  SoundI2s::g_refuse = false;
  beginInstallFlow();
  CHECK(g_uiState == UiState::PREPARING && g_maintenanceAudioReleased && !audioHeld(),
        "install after a refusal: a new attempt releases and passes the guard");
  CHECK(g_guardReadsWithAudioHeld == 0, "install after a refusal: the guard reads the heap with the engine released");
  leaveMaintenanceMode();
  CHECK(audioHeld() && SoundI2s::g_resumes == 1, "install after a refusal: engine resumed on leaving");
  // Double enter/leave is idempotent.
  reset();
  enterMaintenanceMode();
  enterMaintenanceMode();
  leaveMaintenanceMode();
  leaveMaintenanceMode();
  CHECK(SoundI2s::g_releaseOk == 1 && SoundI2s::g_resumes == 1 && SoundI2s::g_releaseRefused == 0, "maintenance: idempotent");
}

int main() {
  testBackgroundHappyPath();
  testBackgroundWaitsForNetwork();
  testBackgroundDefersOnVoiceThenRuns();
  testBackgroundSkipsAfter60sWhenNotReleased();
  testBackgroundRefusedThenReleased();
  testBackgroundTaskCreateFails();
  testManualCheck();
  testManualWaitsForBackgroundHandBack();
  testInstall();
  printf("ota_test: %d checks, %d failures -- %s\n", g_checks, g_failures, g_failures ? "FAILED" : "all passed");
  return g_failures ? 1 : 0;
}
