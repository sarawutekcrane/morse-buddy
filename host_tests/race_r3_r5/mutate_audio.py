#!/usr/bin/env python3
# HOST TEST (not production): targeted mutations of the single-owner I2S TX
# audio engine (sound_i2s.cpp) and of RadioAudio::playFrame()'s hand-over
# (radio_audio.cpp). Each mutant must make audio_test fail (manual mode,
# then -- if manual passes -- threads mode and the task-creation failure).
# Usage: python3 mutate_audio.py [name-substring ...]
import concurrent.futures, os, shutil, subprocess, sys, tempfile, threading

H = os.path.dirname(os.path.abspath(__file__))
REPO = os.environ.get("REPO", os.path.abspath(os.path.join(H, "..", "..")))
R = os.path.join(REPO, "src", "core")
SI, RA = "sound_i2s.cpp", "radio_audio.cpp"

# (file, name, old, new)
muts = [
 # ---- A. wake-up and synchronisation ----
 (SI, "A: a tone/stop request does not wake the audio task",
  "  g_req.gen++;\n  portEXIT_CRITICAL(&g_mux);\n  wakeAudioTask();", "  g_req.gen++;\n  portEXIT_CRITICAL(&g_mux);"),
 (SI, "A: a queued voice frame does not wake the audio task (queue send assumed to wake it)",
  "  wakeAudioTask();\n  return queued;", "  return queued;"),
 (SI, "A: a doorbell rung while the task works is swallowed (extra take after reading state)",
  "  applyControl(e);\n  if (serviceVoice(e)) return;", "  applyControl(e);\n  ulTaskNotifyTake(pdTRUE, 0);\n  if (serviceVoice(e)) return;"),
 (SI, "A: idle task polls instead of blocking",
  "  if (e.src == Src::kNone) return portMAX_DELAY;", "  if (e.src == Src::kNone) return 1;"),
 (SI, "A: the voice hangover never ends (task never idles)",
  "(!sessionOpen(e.voiceToken) || millis() - e.lastVoiceMs >= kVoiceHangoverMs)", "(!sessionOpen(e.voiceToken))"),
 (SI, "A: a newer request is ignored while a tone plays (latest does not win)",
  "  if (gen == e.seenGen) return;", "  if (gen == e.seenGen || e.src == Src::kTone) return;"),
 (SI, "A: the producer blocks on a full voice queue",
  "xQueueSend(g_voiceQueue, &item, 0)", "xQueueSend(g_voiceQueue, &item, portMAX_DELAY)"),
 # ---- B. arbitration ----
 (SI, "B: a stop request also cancels voice",
  "  if (kind == ReqKind::kStop) {\n    if (e.src == Src::kTone)", "  if (kind == ReqKind::kStop) {\n    if (e.src != Src::kNone)"),
 (SI, "B: a tone request interrupts voice (Radio priority lost)",
  "  if (e.src == Src::kVoice) {  // Radio > Notification > Game", "  if (false) {  // Radio > Notification > Game"),
 (SI, "B: voice takes over without silencing the tone's queued DMA audio",
  "    if (e.src == Src::kTone) finishSource(e, End::kPreempted);  // the tone is cancelled, not resumed\n", ""),
 (SI, "B: stale voice frames are played",
  "    if (millis() - item.enqueuedMs > kVoiceMaxAgeMs) {", "    if (false) {"),
 (RA, "B: playFrame writes I2S_NUM_1 directly again (second TX writer)",
  "  SoundI2s::submitVoiceFrame(session, samples, n, Settings::getSpeakerVolume() / 100.0f);",
  "  (void)session;\n  size_t bw = 0;\n  i2s_write(I2S_NUM_1, samples, n * sizeof(int16_t), &bw, 0);"),
 (RA, "B: playFrame ignores the speaker volume",
  "  SoundI2s::submitVoiceFrame(session, samples, n, Settings::getSpeakerVolume() / 100.0f);",
  "  SoundI2s::submitVoiceFrame(session, samples, n, 1.0f);"),
 # ---- C. DMA and idle silence ----
 (SI, "C: tx_desc_auto_clear off (stale DMA replays)",
  "  config.tx_desc_auto_clear = true;", "  config.tx_desc_auto_clear = false;"),
 (SI, "C: mono left-only format again",
  "  config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;", "  config.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;"),
 (SI, "C: tone right channel left silent (L != R)",
  "    e.block[2 * i] = s;\n    e.block[2 * i + 1] = s;", "    e.block[2 * i] = s;\n    e.block[2 * i + 1] = 0;"),
 (SI, "C: voice right channel left silent (L != R)",
  "        e.block[2 * i + 1] = item.samples[off + i];", "        e.block[2 * i + 1] = 0;"),
 (SI, "C: stop/replace/preempt leave the queued DMA audio playing",
  "  if (why != End::kNatural) i2s_zero_dma_buffer(I2S_NUM_1);\n", ""),
 (SI, "C: natural completion also wipes the DMA (tone tail cut)",
  "  if (why != End::kNatural) i2s_zero_dma_buffer(I2S_NUM_1);", "  i2s_zero_dma_buffer(I2S_NUM_1);"),
 (SI, "C: a source ends mid DMA buffer (no completion pad)",
  "  padToDmaBoundary(e);\n  e.src = Src::kNone;", "  e.src = Src::kNone;"),
 (SI, "C: a source may start mid DMA buffer after a failed pad",
  "  // could not complete (a driver error): never start mid-buffer.\n  padToDmaBoundary(e);\n",
  "  // could not complete (a driver error): never start mid-buffer.\n"),
 (SI, "C: the DMA position is not tracked across writes",
  "      e.dmaPos = (e.dmaPos + got) % kDmaBufBytes;\n      lastProgressMs = millis();", "      lastProgressMs = millis();"),
 # ---- D. partial writes and timing ----
 (SI, "D: a partial write is treated as complete (unaccepted PCM dropped)",
  "      e.pendOff += got;", "      e.pendOff = e.pendBytes;"),
 (SI, "D: an interrupted block is not resumed (phase jump)",
  "  if (e.pendOff < e.pendBytes) {  // resume a block", "  if (false && e.pendOff < e.pendBytes) {  // resume a block"),
 (SI, "D: no stall detection (writes forever on a dead DMA)",
  "    if (millis() - lastProgressMs >= kStallMs) return WriteResult::kStalled;\n", ""),
 (SI, "D: driver errors retried immediately (spin)",
  "      e.stats.writeErrors++;\n      return WriteResult::kStalled;", "      e.stats.writeErrors++;"),
 (SI, "D: a stop is not seen while a write keeps timing out (dead DMA)",
  "(by == Interrupt::kTone ? controlPending(e) : sessionCancelled(e.voiceToken))",
  "(by == Interrupt::kVoice && sessionCancelled(e.voiceToken))"),
 (SI, "D: the tone phase restarts every block",
  "  float increment = kTwoPi", "  e.phase = 0.0f;\n  float increment = kTwoPi"),
 # ---- E. allocation failure ----
 (SI, "E: a failed task creation leaves the engine enabled",
  "    return;  // stays kDisabled: nothing allocated\n", ""),
 (SI, "E: a failed task creation leaks the driver",
  "    g_task = nullptr;\n    i2s_driver_uninstall(I2S_NUM_1);\n", "    g_task = nullptr;\n"),
 # ---- review round 2: live tone volume, no double scaling, loop-side reports ----
 (SI, "V: the loop never publishes a volume change (only new requests do)",
  "  if (g_ready) publishVolume();\n\n  Report r;", "\n  Report r;"),
 (SI, "V: volume changes never published at all",
  "  if (v == g_publishedVolume) return;", "  if (true) return;"),
 (SI, "V: tone volume fixed at full scale",
  "  float volume = percent / 100.0f;  // same scale", "  float volume = 1.0f;  (void)percent;  // same scale"),
 (SI, "V: tone volume frozen when the tone starts (round-1 behaviour)",
  "  portENTER_CRITICAL(&g_mux);\n  uint8_t percent = g_volumePercent;\n  portEXIT_CRITICAL(&g_mux);",
  "  static uint32_t s_gen = 0; static uint8_t s_pct = 100;\n  portENTER_CRITICAL(&g_mux);\n  if (s_gen != e.toneGen) { s_gen = e.toneGen; s_pct = g_volumePercent; }\n  uint8_t percent = s_pct;\n  portEXIT_CRITICAL(&g_mux);"),
 (SI, "V: voice scaled a second time by the engine",
  "        e.block[2 * i] = item.samples[off + i];\n        e.block[2 * i + 1] = item.samples[off + i];",
  "        e.block[2 * i] = static_cast<int16_t>(item.samples[off + i] * (g_volumePercent / 100.0f));\n        e.block[2 * i + 1] = e.block[2 * i];"),
 (SI, "R: the loop never prints the task's reports",
  "  if (!r.pending && !memDue) return;", "  if (true) return;"),
 (SI, "R: a report is consumed but its queue-full count is not reset",
  "    g_report = {};\n    g_queueFullDrops = 0;", "    g_report = {};"),

 # ---- review round 3: Radio playback sessions ----
 (SI, "S: a cancel never reaches the task (no cancel generation)",
  "    if (slot.minValid <= session) slot.minValid = session + 1;\n    g_cancelGen++;", "    if (slot.minValid <= session) slot.minValid = session + 1;"),
 (SI, "S: frames submitted after the session ended are still queued (late frames play)",
  "  bool open = g_sessions[sessionIndex(session)].open == session;", "  bool open = true;"),
 (SI, "S: queued frames of a cancelled session still play",
  "    if (sessionCancelled(item.session)) {  // a cancelled session's frame: never played", "    if (false) {  // a cancelled session's frame: never played"),
 (SI, "S: a cancel lets the session's queued DMA audio play out",
  "    e.stats.flushed++;\n  }\n  finishSource(e, End::kCancelled);", "    e.stats.flushed++;\n  }\n  finishSource(e, End::kNatural);"),
 (SI, "S: a second live session interleaves (no hold)",
  "      if (sessionOpen(e.voiceToken)) {  // the current session still holds the speaker", "      if (false) {  // the current session still holds the speaker"),
 (SI, "S: a drained session waits for the hangover after its last frame",
  "  if (!sessionOpen(e.voiceToken)) return 0;  // closed and nothing queued: finish now\n", ""),
 (SI, "S: a voice write ignores its own session's cancel until the frame is written",
  "if (shutdownRequested() || (by == Interrupt::kVoice && sessionCancelled(e.voiceToken))) {", "if (shutdownRequested()) {"),
 (SI, "S: a cancel also cuts a different session that is playing",
  "    if (e.src == Src::kVoice && sessionCancelled(e.voiceToken)) cancelPlayingSession(e);", "    if (e.src == Src::kVoice) cancelPlayingSession(e);"),
 (SI, "S: the end report takes the label of whatever session the source opened last",
  "    memcpy(g_report.label, e.voiceLabel, kSessionLabelLen);", "    if (slot.labelToken != 0) memcpy(g_report.label, slot.label, kSessionLabelLen);"),
 # ---- Round 3 lifecycle: release/resume around OTA/TLS ----
 (SI, "L: a timed-out release cancels even after the task took it (task parks, engine marked running)",
  "    bool cancelled = !g_shutdownCommitted;", "    bool cancelled = true;"),
 (SI, "L: a task that took the request but never parked is freed anyway (uninstall under a live task)",
  "kStuckWaitMs));\n      return false;\n", "kStuckWaitMs));\n"),
 (SI, "L: release frees without waiting for the task to park",
  "  if (!waitParked(kShutdownWaitMs)) {", "  if (false) {"),
 (SI, "L: a taken request goes STUCK at once (no bounded extra wait for the park)",
  "    if (!waitParked(kStuckWaitMs)) {", "    if (true) {"),
 (SI, "L: a STUCK engine is freed before its task parks",
  "  if (g_life == Life::kStuck && parkedNow()) {", "  if (g_life == Life::kStuck) {"),
 (SI, "L: the task takes the request without committing it (loop can still cancel)",
  "  if (take) g_shutdownCommitted = true;\n", ""),
 (SI, "L: the task never reports parked",
  "  portENTER_CRITICAL(&g_mux);\n  g_parked = true;\n  portEXIT_CRITICAL(&g_mux);\n", ""),
 (SI, "L: the task parks without silencing its source (no end report, DMA not cleared)",
  "  if (e.src != Src::kNone) finishSource(e, End::kReleased);\n  else padToDmaBoundary(e);\n", ""),
 (SI, "L: the task never looks for a shutdown request",
  "  if (takeShutdown()) {\n    parkTask(e);", "  if (false) {\n    parkTask(e);"),
 (SI, "L: a write in progress does not stop for a shutdown (before each call)",
  "if (shutdownRequested() || (by == Interrupt::kVoice && sessionCancelled(e.voiceToken))) {",
  "if ((by == Interrupt::kVoice && sessionCancelled(e.voiceToken))) {"),
 (SI, "L: a write in progress does not stop for a shutdown (after a partial write)",
  "    if (shutdownRequested() || (by == Interrupt::kTone ?", "    if ((by == Interrupt::kTone ?"),
 (SI, "L: a write in progress never stops for a shutdown (both checks removed)",
  '    if (shutdownRequested() || (by == Interrupt::kVoice && sessionCancelled(e.voiceToken))) {\n      return WriteResult::kInterrupted;\n    }\n    size_t want = e.pendBytes - e.pendOff;\n    size_t got = 0;\n    esp_err_t err = i2s_write(I2S_NUM_1, reinterpret_cast<const uint8_t*>(e.block) + e.pendOff, want, &got,\n                              pdMS_TO_TICKS(kWriteTimeoutMs));\n    if (got > want) got = want;\n    if (got > 0) {\n      e.pendOff += got;\n      e.dmaPos = (e.dmaPos + got) % kDmaBufBytes;\n      lastProgressMs = millis();\n      if (got < want) e.stats.partialWrites++;\n    } else {\n      e.stats.zeroWrites++;\n    }\n    if (err != ESP_OK) {\n      e.stats.writeErrors++;\n      return WriteResult::kStalled;\n    }\n    if (e.pendOff >= e.pendBytes) break;\n    if (shutdownRequested() || (by == Interrupt::kTone ?',
  '    if ((by == Interrupt::kVoice && sessionCancelled(e.voiceToken))) {\n      return WriteResult::kInterrupted;\n    }\n    size_t want = e.pendBytes - e.pendOff;\n    size_t got = 0;\n    esp_err_t err = i2s_write(I2S_NUM_1, reinterpret_cast<const uint8_t*>(e.block) + e.pendOff, want, &got,\n                              pdMS_TO_TICKS(kWriteTimeoutMs));\n    if (got > want) got = want;\n    if (got > 0) {\n      e.pendOff += got;\n      e.dmaPos = (e.dmaPos + got) % kDmaBufBytes;\n      lastProgressMs = millis();\n      if (got < want) e.stats.partialWrites++;\n    } else {\n      e.stats.zeroWrites++;\n    }\n    if (err != ESP_OK) {\n      e.stats.writeErrors++;\n      return WriteResult::kStalled;\n    }\n    if (e.pendOff >= e.pendBytes) break;\n    if ((by == Interrupt::kTone ?'),
 (SI, "L: producers are not stopped when the engine is released",
  "  g_ready = false;  // producers drop from here on", "  // producers drop from here on"),
 (SI, "L: the freed task is not deleted (task and stack leak)",
  "  vTaskDelete(g_task);\n  g_task = nullptr;", "  g_task = nullptr;"),
 (SI, "L: the driver is not uninstalled on release",
  "  if (g_driverInstalled) {\n    i2s_driver_uninstall(I2S_NUM_1);", "  if (false) {\n    i2s_driver_uninstall(I2S_NUM_1);"),
 (SI, "L: the voice queue is not deleted on release",
  "    vQueueDelete(g_voiceQueue);\n    g_voiceQueue = nullptr;\n  }\n  return dropped;", "    g_voiceQueue = nullptr;\n  }\n  return dropped;"),
 (SI, "L: a new task replays the last tone request (no generation seed)",
  "  e.seenGen = g_seedGen;", "  e.seenGen = 0;"),
 (SI, "L: a new task re-acts on old cancels (no cancel-generation seed)",
  "  e.seenCancelGen = g_seedCancelGen;", "  e.seenCancelGen = 0;"),
 (SI, "L: the seed is not refreshed at re-allocation (stale generation)",
  "  g_seedGen = g_req.gen;  // what the previous task (if any) already acted on", "  // what the previous task (if any) already acted on"),
 (SI, "L: a stale shutdown request survives into the new task",
  "  g_seedCancelGen = g_cancelGen;\n  g_shutdownRequested = false;", "  g_seedCancelGen = g_cancelGen;"),
 (SI, "L: install failure leaks the voice queue",
  "    vQueueDelete(g_voiceQueue);\n    g_voiceQueue = nullptr;\n    r->step = \"i2s_driver_install\";", "    r->step = \"i2s_driver_install\";"),
 (SI, "L: set_pin/zero failure leaks the driver",
  "    i2s_driver_uninstall(I2S_NUM_1);\n    g_driverInstalled = false;\n    vQueueDelete(g_voiceQueue);\n    g_voiceQueue = nullptr;\n    r->step = step;",
  "    vQueueDelete(g_voiceQueue);\n    g_voiceQueue = nullptr;\n    r->step = step;"),
 (SI, "L: task-creation failure leaves the driver marked installed (double uninstall later)",
  "    g_task = nullptr;\n    i2s_driver_uninstall(I2S_NUM_1);\n    g_driverInstalled = false;", "    g_task = nullptr;\n    i2s_driver_uninstall(I2S_NUM_1);"),
 (SI, "L: no largest-block check before allocating",
  "  if (resuming && heap_caps_get_largest_free_block(kHeapCaps) < kTaskStackBytes + 1024) {", "  if (false) {"),
 (SI, "L: the boot-time init also refuses on the largest-block pre-check (Round 3 init changed)",
  "  if (!allocateEngine(&r, false)) {", "  if (!allocateEngine(&r, true)) {"),
 (SI, "L: a second owner can release while the first holds it",
  "  if (g_owner != ReleaseOwner::kNone) {\n    Serial.printf(\"[AUDIO][RELEASE] refused", "  if (false) {\n    Serial.printf(\"[AUDIO][RELEASE] refused"),
 (SI, "L: any owner can resume",
  "  if (owner == ReleaseOwner::kNone || owner != g_owner) {", "  if (owner == ReleaseOwner::kNone) {"),
 (SI, "L: the retry re-allocates while an owner still holds the release",
  "  if (g_life == Life::kRetry && g_owner == SoundI2s::ReleaseOwner::kNone &&", "  if (g_life == Life::kRetry &&"),
 (SI, "L: a failed resume is never retried",
  "    tryAllocate(\"retry\");", "    (void)0;"),
 (SI, "L: resume after a failed resume waits for the retry timer (not immediate)",
  "  if (g_life == Life::kReleased || g_life == Life::kRetry) tryAllocate(reason);", "  if (g_life == Life::kReleased) tryAllocate(reason);"),
 (SI, "L: a cancelled release leaves producers off",
  "      g_life = Life::kRunning;\n      g_ready = true;\n      Serial.printf(\"[AUDIO][RELEASE] cancelled", "      g_life = Life::kRunning;\n      Serial.printf(\"[AUDIO][RELEASE] cancelled"),
 (SI, "L: voice activity never reported (OTA background check would not defer)",
  "  return g_lastVoiceSubmitMs != 0 && millis() - g_lastVoiceSubmitMs < windowMs;", "  (void)windowMs;\n  return false;"),
 (SI, "L: voice activity only counted while the engine runs",
  "  g_lastVoiceSubmitMs = millis() | 1;", "  if (g_ready) g_lastVoiceSubmitMs = millis() | 1;"),
]

equivalent = {
 "L: a write in progress does not stop for a shutdown (after a partial write)":
   "the loop goes straight back to the top-of-loop check, which sees the same flag before any further i2s_write()",
 "L: a write in progress does not stop for a shutdown (before each call)":
   "the check after every partial/zero write sees the flag after at most one write timeout, and each tone block returns to the task loop (takeShutdown) anyway; the combined mutant is caught by testReleaseDuringDeadDma",
 "L: a new task re-acts on old cancels (no cancel-generation seed)":
   "a new task starts with no source, and an old cancel generation only acts on the playing voice session (frames of cancelled sessions are dropped per item regardless)",
}

only = sys.argv[1:]
todo = [m for m in muts if not only or any(o in m[1] for o in only)]
bad = [m[1] for m in todo if open(os.path.join(R, m[0])).read().count(m[2]) != 1]
if bad:
    print("BAD MUTATION ANCHORS (source changed): " + "; ".join(bad)); sys.exit(2)
lock = threading.Lock()

def build(d, out, tsan=False):
    src = open(os.path.join(H, "audio_test.cpp")).read()
    src = src.replace('#include "core/sound_i2s.cpp"', '#include "%s"' % os.path.join(d, "core", SI))
    open(os.path.join(d, "t.cpp"), "w").write(src)
    flags = ["-g", "-O1", "-fsanitize=thread"] if tsan else ["-O1"]
    cmd = ["g++", "-std=gnu++17"] + flags + ["-I", os.path.join(H, "fake_audio"), "-I", os.path.join(REPO, "src"),
           os.path.join(d, "t.cpp"), os.path.join(R, "sound_facade.cpp"), os.path.join(d, "core", RA), "-lpthread", "-o", out]
    return subprocess.run(cmd, capture_output=True, text=True)

def run(binary, *args):
    try:
        r = subprocess.run([binary] + list(args), capture_output=True, text=True, timeout=120)
        return r.returncode, [l for l in (r.stdout + r.stderr).splitlines() if "FAIL" in l or "ThreadSanitizer" in l]
    except subprocess.TimeoutExpired:
        return 124, ["TIMEOUT"]

def one(m):
    target, name, old, new = m
    d = tempfile.mkdtemp(prefix="muta_")
    os.makedirs(os.path.join(d, "core"))
    for f in (SI, RA):
        shutil.copy(os.path.join(R, f), os.path.join(d, "core", f))
    p = os.path.join(d, "core", target)
    src = open(p).read().replace(old, new)
    open(p, "w").write(src)
    b = build(d, os.path.join(d, "t"))
    if b.returncode:
        with lock: print("  COMPILE-ERR  %s: %s" % (name, b.stderr[:300]), flush=True)
        shutil.rmtree(d, ignore_errors=True); return name, None
    rc, fails = run(os.path.join(d, "t"), "manual")
    how = "manual"
    if rc == 0:
        rc, fails = run(os.path.join(d, "t"), "initfail=task"); how = "initfail=task"
    if rc == 0:
        rc, fails = run(os.path.join(d, "t"), "threads", "1500"); how = "threads"
    shutil.rmtree(d, ignore_errors=True)
    ok = rc != 0
    tag = "CAUGHT " if ok else ("SURVIVED (assessed equivalent: %s)" % equivalent[name] if name in equivalent else "SURVIVED")
    with lock: print("  %s [%s:%d] %s: %s  (first: %s)" % (tag, how, len(fails), target, name, (fails or ["-"])[0][:110]), flush=True)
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
