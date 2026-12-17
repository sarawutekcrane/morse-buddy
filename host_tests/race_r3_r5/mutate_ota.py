#!/usr/bin/env python3
# HOST TEST (not production): targeted mutations of the audio-engine hand-back
# around the TLS entry points of ota_manager.cpp. Each mutant must make
# ota_test fail.
# Usage: python3 mutate_ota.py [name-substring ...]
import concurrent.futures, os, shutil, subprocess, sys, tempfile, threading

H = os.path.dirname(os.path.abspath(__file__))
REPO = os.environ.get("REPO", os.path.abspath(os.path.join(H, "..", "..")))
OM = os.path.join(REPO, "src", "ota", "ota_manager.cpp")

# (name, old, new)
muts = [
 ("O: the background check runs TLS without releasing the engine",
  "  } else if (!SoundI2s::release(SoundI2s::ReleaseOwner::kBackgroundCheck, \"ota-bg-check\")) {", "  } else if (false) {"),
 ("O: the background check does not defer while voice plays",
  "  if (SoundI2s::voiceRecentlyActive(2000)) {", "  if (false) {"),
 ("O: the background check forces TLS with audio held once the wait expires",
  "  if (why != nullptr) {\n    if (now - g_backgroundEligibleSinceMs",
  "  if (why != nullptr && now - g_backgroundEligibleSinceMs < kBackgroundAudioWaitMs) {\n    if (now - g_backgroundEligibleSinceMs"),
 ("O: the background check keeps deferring forever (never skipped)",
  "    if (now - g_backgroundEligibleSinceMs >= kBackgroundAudioWaitMs) {", "    if (false) {"),
 ("O: the background check is retried every tick (no 5 s gate)",
  "  if (g_backgroundNextTryMs != 0 && static_cast<int32_t>(now - g_backgroundNextTryMs) < 0) return;\n", ""),
 ("O: the wait start can lie one millisecond in the future (unsigned underflow skips at once)",
  "    g_backgroundEligibleSinceMs = now;", "    g_backgroundEligibleSinceMs = now | 1;"),
 ("O: the engine is resumed while the background TLS task still runs",
  "    if (g_backgroundAudioReleased && !g_backgroundCheckRunning.load()) {", "    if (g_backgroundAudioReleased) {"),
 ("O: the engine is never resumed after the background check",
  "      SoundI2s::resume(SoundI2s::ReleaseOwner::kBackgroundCheck, \"ota-bg-check-end\");", "      (void)0;"),
 ("O: a failed background task creation leaves the engine released for good",
  "    g_backgroundCheckRunning.store(false);  // the next tick resumes the engine", "    // the next tick resumes the engine"),
 ("O: the manual check does not release the engine for its TLS fetch",
  "  if (!SoundI2s::release(SoundI2s::ReleaseOwner::kManualCheck, \"ota-manual-check\")) {", "  if (false) {"),
 ("O: the manual check never resumes the engine",
  "  SoundI2s::resume(SoundI2s::ReleaseOwner::kManualCheck, \"ota-manual-check-end\");\n", ""),
 ("O: the manual check resumes only on success (error paths leak the release)",
  "  SoundI2s::resume(SoundI2s::ReleaseOwner::kManualCheck, \"ota-manual-check-end\");\n  if (r != OtaHttps::Result::OK) {\n    snprintf(g_errorMsg, sizeof(g_errorMsg), \"%s\", OtaHttps::resultToString(r));\n    g_uiState = UiState::SERVER_ERROR;\n    return;\n  }\n",
  "  if (r != OtaHttps::Result::OK) {\n    snprintf(g_errorMsg, sizeof(g_errorMsg), \"%s\", OtaHttps::resultToString(r));\n    g_uiState = UiState::SERVER_ERROR;\n    return;\n  }\n  SoundI2s::resume(SoundI2s::ReleaseOwner::kManualCheck, \"ota-manual-check-end\");\n"),
 ("O: the manual check resumes even what it did not release",
  "    g_uiState = UiState::SERVER_ERROR;  // Retry / Back, as for any check error\n    return;",
  "    g_uiState = UiState::SERVER_ERROR;  // Retry / Back, as for any check error\n    SoundI2s::resume(SoundI2s::ReleaseOwner::kManualCheck, \"x\");\n    return;"),
 # ---- Fix A / Fix B: no TLS when the release failed ----
 ("A: the manual check starts TLS although the release failed",
  "    g_uiState = UiState::SERVER_ERROR;  // Retry / Back, as for any check error\n    return;\n",
  "    g_uiState = UiState::SERVER_ERROR;  // Retry / Back, as for any check error\n"),
 ("A: a failed release shows another screen (no Retry/Back)",
  "    g_uiState = UiState::SERVER_ERROR;  // Retry / Back, as for any check error", "    g_uiState = UiState::MAIN;"),
 ("A: a failed release shows a stale/other message",
  "    snprintf(g_errorMsg, sizeof(g_errorMsg), \"Audio busy - try again\");\n", ""),
 ("B: the install continues to the guard and download although the release failed",
  "  if (!g_maintenanceAudioReleased) {\n    Serial.println(\"[ota] install not started", "  if (false) {\n    Serial.println(\"[ota] install not started"),
 ("B: a refused install stays in maintenance mode (Radio/MQTT/Sleep not restored)",
  "heap S4)\");\n    leaveMaintenanceMode();\n    g_uiState = UiState::LOW_HEAP;", "heap S4)\");\n    g_uiState = UiState::LOW_HEAP;"),
 ("B: a refused install shows another screen",
  "    leaveMaintenanceMode();\n    g_uiState = UiState::LOW_HEAP;\n    return;\n  }\n\n  uint32_t freeHeap", "    leaveMaintenanceMode();\n    g_uiState = UiState::MAIN;\n    return;\n  }\n\n  uint32_t freeHeap"),
 ("B: the release check comes after the heap guard (guard reads the heap with the engine held)",
  "  if (!g_maintenanceAudioReleased) {\n    Serial.println(\"[ota] install not started: audio engine not released (heap S4)\");\n    leaveMaintenanceMode();\n    g_uiState = UiState::LOW_HEAP;\n    return;\n  }\n\n  uint32_t freeHeap = ESP.getFreeHeap();\n",
  "  uint32_t freeHeap = ESP.getFreeHeap();\n  if (!g_maintenanceAudioReleased) {\n    Serial.println(\"[ota] install not started: audio engine not released (heap S4)\");\n    leaveMaintenanceMode();\n    g_uiState = UiState::LOW_HEAP;\n    return;\n  }\n"),
 ("O: the manual check does not wait for the background check to hand the engine back",
  "      if (g_backgroundCheckRunning.load() || g_backgroundAudioReleased) return;", "      if (g_backgroundCheckRunning.load()) return;"),
 ("O: the install does not release the engine",
  "  g_maintenanceAudioReleased = SoundI2s::release(SoundI2s::ReleaseOwner::kInstall, \"ota-install\");",
  "  g_maintenanceAudioReleased = false;"),
 ("O: the install releases the engine only after the heap guard",
  "  uint32_t freeHeap = ESP.getFreeHeap();\n", "  uint32_t freeHeap = ESP.getFreeHeap();\n  if (g_maintenanceAudioReleased) { SoundI2s::resume(SoundI2s::ReleaseOwner::kInstall, \"x\"); freeHeap = ESP.getFreeHeap(); SoundI2s::release(SoundI2s::ReleaseOwner::kInstall, \"x\"); }\n"),
 ("O: leaving maintenance does not resume the engine",
  "    SoundI2s::resume(SoundI2s::ReleaseOwner::kInstall, \"ota-install-end\");", "    (void)0;"),
 ("O: leaving maintenance resumes even when nothing was released",
  "  if (g_maintenanceAudioReleased) {\n    g_maintenanceAudioReleased = false;\n    SoundI2s::resume",
  "  {\n    g_maintenanceAudioReleased = false;\n    SoundI2s::resume"),
]

equivalent = {}

only = sys.argv[1:]
todo = [m for m in muts if not only or any(o in m[0] for o in only)]
orig = open(OM).read()
bad = [m[0] for m in todo if orig.count(m[1]) != 1]
if bad:
    print("BAD MUTATION ANCHORS (source changed): " + "; ".join(bad)); sys.exit(2)
lock = threading.Lock()

def one(m):
    name, old, new = m
    d = tempfile.mkdtemp(prefix="mutota_")
    os.makedirs(os.path.join(d, "ota"))
    open(os.path.join(d, "ota", "ota_manager.cpp"), "w").write(orig.replace(old, new))
    src = open(os.path.join(H, "ota_test.cpp")).read()
    src = src.replace('#include "ota/ota_manager.cpp"', '#include "%s"' % os.path.join(d, "ota", "ota_manager.cpp"))
    open(os.path.join(d, "t.cpp"), "w").write(src)
    b = subprocess.run(["g++", "-std=gnu++17", "-O1", "-I", os.path.join(H, "fake_ota"), "-I", os.path.join(H, "fake"),
                        "-I", os.path.join(REPO, "src"), os.path.join(d, "t.cpp"), "-o", os.path.join(d, "t")],
                       capture_output=True, text=True)
    if b.returncode:
        with lock: print("  COMPILE-ERR  %s: %s" % (name, b.stderr[:300]), flush=True)
        shutil.rmtree(d, ignore_errors=True); return name, None
    try:
        r = subprocess.run([os.path.join(d, "t")], capture_output=True, text=True, timeout=60)
        rc, fails = r.returncode, [l for l in r.stdout.splitlines() if "FAIL" in l]
    except subprocess.TimeoutExpired:
        rc, fails = 124, ["TIMEOUT"]
    shutil.rmtree(d, ignore_errors=True)
    ok = rc != 0
    tag = "CAUGHT " if ok else ("SURVIVED (assessed equivalent: %s)" % equivalent[name] if name in equivalent else "SURVIVED")
    with lock: print("  %s [%d] %s  (first: %s)" % (tag, len(fails), name, (fails or ["-"])[0][:110]), flush=True)
    return name, ok

caught, surv, errs = 0, [], 0
with concurrent.futures.ThreadPoolExecutor(max_workers=int(os.environ.get("MUT_JOBS", "3"))) as ex:
    for name, ok in ex.map(one, todo):
        if ok is None: errs += 1
        elif ok: caught += 1
        else: surv.append(name)
eq = len([s for s in surv if s in equivalent])
print("%d/%d mutations caught; %d survivor(s) assessed equivalent; %d unexplained survivor(s); %d build error(s)" %
      (caught, len(todo), eq, len(surv) - eq, errs))
sys.exit(1 if (len(surv) - eq) or errs else 0)
