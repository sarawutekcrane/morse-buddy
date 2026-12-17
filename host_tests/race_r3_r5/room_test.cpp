// HOST TEST (not production). The Race Room and Guess screens on the room
// protocol (design r8): R1 (participant list focus/scroll), R2 (Start Round
// enters Guess) and the R3-R5 UI (scores beside names, the confirmed Leave
// row, Back as navigation only, status rows, start right, discovery/Join,
// claims and outcomes). The device under test is the ACTUAL src/core/race.cpp
// + menu.cpp with its ACTUAL RaceProtocol engine (race_protocol.cpp), linked
// with the actual number_guessing, packet_codec and presence; peers are
// further ACTUAL RaceProtocol::Engine instances connected by race_fixture.h's
// broker model. Presence names enter through the real presence handler.
#include "stubs.h"
#include "core/menu.cpp"
#include "core/race.cpp"
#include <cstdio>
#include <regex>
#include <string>
#include <vector>
#include "race_fixture.h"
// race_stubs.cpp: what race.cpp hands the radio transport (Gate 3, room voice)
extern int g_roomFramesPlayed;
extern RadioAudio::CaptureFrameFn g_roomCapture;
extern RadioTransport::AudioScopeHandlerFn g_roomAudioHandler;
struct RoomAudioPub { std::string group, topic; int scope; std::string key; uint16_t seq; size_t samples; };
extern std::vector<RoomAudioPub> g_roomAudioPubs;
extern bool g_roomAudioAccept;
extern int g_roomPlaybackBegins, g_roomPlaybackCancels, g_roomPlaybackDrains;
extern std::string g_roomPlaybackLastReason;
extern uint32_t g_roomLastPlayToken, g_roomLastEndedToken;
extern bool g_roomRadioAudioActive;

static int g_fail = 0, g_pass = 0;
static std::string g_test;
#define CHECK(c, ...)                                                        \
  do {                                                                       \
    if (c) { g_pass++; } else {                                              \
      g_fail++; printf("FAIL [%s] line %d: ", g_test.c_str(), __LINE__);     \
      printf(__VA_ARGS__); printf("\n");                                     \
    }                                                                        \
  } while (0)

extern int g_invitePending;
void Fx::deliverToDevice(const Fx::Msg& m) {
  if (m.kind == RaceProtocol::kKindState) handleRaceStatePacket(m.group.c_str(), m.topic.c_str(), m.payload.data(), m.payload.size());
  else handleRaceRequestPacket(m.group.c_str(), m.topic.c_str(), m.payload.data(), m.payload.size());
}

// The no-throw allocation race.cpp uses for its engine: counted, and made to
// fail on request (replaces the global nothrow operator new for this binary;
// the throwing operator new it forwards to pairs with the default delete).
// With g_heapModel set, a successful allocation also lowers the fake heap
// figures (esp_heap_caps.h stub) by its size, as the target heap would.
static bool g_failNothrowNew = false;
static int g_nothrowNews = 0;
static bool g_heapModel = false;
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  g_nothrowNews++;
  if (g_failNothrowNew) return nullptr;
  void* p = nullptr;
  try { p = ::operator new(n); } catch (...) { return nullptr; }
  if (g_heapModel) {
    g_fakeHeapFree -= n;
    g_fakeHeapLargest -= n;
    if (g_fakeHeapFree < g_fakeHeapMinFree) g_fakeHeapMinFree = g_fakeHeapFree;
  }
  return p;
}
void T_initServices();

// Test-only reboot of the race service: the firmware never frees the engine
// (it lives for the device's lifetime); a device reboot starts with none.
static void rebootRaceService() {
  delete g_engine;
  g_engine = nullptr;
  raceServiceInit();
}
// One main-loop iteration: background services (the race engine), the
// broker's deliveries, the peers' timers, then the active screen.
static void loopOnce() {
  raceServiceTick();
  Fx::pump();
  for (auto* p : Fx::peers) if (p->online) p->eng.tick();
  Fx::pump();
  Menu::tick();
  T::now += 5;
}
static void tick(int n = 1) { for (int i = 0; i < n; i++) loopOnce(); }
static void settleMs(uint32_t ms) { uint32_t end = T::now + ms; while (static_cast<int32_t>(T::now - end) < 0) { T::now += 95; loopOnce(); } }
static void press(InputEventType t, uint32_t at, uint32_t dur = 80) {
  if (static_cast<int32_t>(at - T::now) > 0) { printf("FIXTURE ERROR: future timestamp\n"); exit(3); }
  T::raw.push_back(InputEvent(t, 0, dur, at));
}
static void rot(int8_t v) { T::raw.push_back(InputEvent(InputEventType::ENCODER_ROTATE, v, 0, 0)); }
static void shortP() { press(InputEventType::ENCODER_SHORT, T::now); }
static void backP() { press(InputEventType::ENCODER_LONG, T::now); }
static ScreenHandlerFn top() { return g_stack[g_stackSize - 1]; }

static const int lh = 23;
static int titleY() { return Display::kStatusBarHeight + 2; }
static int actionY() { return titleY() + lh; }
static int statusY() { return titleY() + 2 * lh; }
static int rowsTopY() { return titleY() + 3 * lh; }
static int rowY(int r) { return rowsTopY() + r * lh; }
static int guessRowY() { return Display::kScreenHeight - Display::lineHeight(); }
static int fitRows() { return (Display::kScreenHeight - rowsTopY()) / lh; }
static int statePubs() { int n = 0; for (auto& p : T::pubs) if (p.topic.rfind("r2/", 0) == 0 && p.result) n++; return n; }
static const RaceProtocol::RoomState* devRoom() { return g_engine->view(); }

static void parentStub() {}  // the Training Game menu under Race

static void presenceName(const char* id, const char* name) {
  char p[110];
  snprintf(p, sizeof(p), "MBP1|%s|%s|ONLINE|0|%lu|255", id, name, (unsigned long)T::unixTime);
  Presence::handleIncoming("GROUP1", p, static_cast<uint16_t>(strlen(p)));
}

static const char* kPeerIds[] = {"0EE000000001", "0EE000000002", "0EE000000003", "0EE000000004",
                                 "0EE000000005", "0EE000000006"};
static const char* kPeerNames[] = {"Alice", "Bob", "Carol", "Dave", "Erin", "Frank"};
static std::vector<std::unique_ptr<Fx::Peer>> g_peers;
static Fx::Peer* peer(int i) { return g_peers[i].get(); }

// A fresh device (empty mb_race, engine booted) on its Room screen, with
// `n` named peers online.
static void freshDevice(int n) {
  T::reset(); Fx::reset(); g_peers.clear();
  Storage::race().kv.clear(); Storage::race().failWrite = nullptr;
  Menu::init(); g_stackSize = 1; Menu::consumeJustEntered();
  g_roundId[0] = '\0'; g_pendingAutoEnterGuess = false; clearRaceGuessHistory(); clearRoomSolvedNotice();
  invalidateGuessOutcome(); g_roomPttActive = false;
  rebootRaceService();
  leaveRaceMode();
  closeRaceShortWindow();
  strcpy(g_groupCode, "GROUP1");
  for (int i = 0; i < n; i++) {
    g_peers.emplace_back(new Fx::Peer(kPeerIds[i]));
    Fx::peers.push_back(g_peers.back().get());
    g_peers.back()->start();
    presenceName(kPeerIds[i], kPeerNames[i]);
  }
  Menu::pushScreen(parentStub);
  Menu::pushScreen(screenRaceRoom);
  tick();
}
static void peersJoin(int from, int to) {
  for (int i = from; i < to; i++) {
    CHECK(peer(i)->eng.join("GROUP1", Identity::deviceId()), "fixture: peer %d join", i);
    tick(2);
  }
}
// The device creates a room (real Invite press) and `extra` peers join it.
static void ownerLobby(int extra) {
  freshDevice(extra);
  shortP(); tick(2);  // Invite to Play -> room created
  CHECK(g_engine->isCoordinator() && devRoom() && devRoom()->version == 1, "fixture: create");
  peersJoin(0, extra);
  CHECK(devRoom() && RaceProtocol::activeCount(*devRoom()) == extra + 1, "fixture: %d joined", extra);
  T::now += 2000; tick(2);  // past the Invite replay window and any notice
}
// Peer 0 coordinates a room; the device joins it through its discovered row.
static void memberOf(int peersN) {
  freshDevice(peersN);
  CHECK(peer(0)->eng.createRoom("GROUP1"), "fixture: peer room"); tick(2);
  for (int i = 1; i < peersN; i++) { CHECK(peer(i)->eng.join("GROUP1", kPeerIds[0]), "fixture: peer join"); tick(2); }
  CHECK(T::rowAt(rowY(0)) == "Join Alice (" + std::to_string(peersN) + ")", "discovered row '%s'", T::rowAt(rowY(0)).c_str());
  rot(+1); tick(); shortP(); tick(4);
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER && devRoom(), "fixture: device joined");
  T::now += 2000; tick(2);
}

// =============================================================================
static void r1() {
  g_test = "R1-1 rows fit the area below the status row; scores beside names; title shows the range";
  ownerLobby(4);  // self + 4 = 5 participants (+ Leave row)
  const int rows = fitRows();
  CHECK(rows == 2, "rows %d", rows);
  CHECK(T::rowAt(titleY()) == "Race Room  1-2/5" && T::rowAt(actionY()) == "> Start Round", "title '%s' action '%s'",
        T::rowAt(titleY()).c_str(), T::rowAt(actionY()).c_str());
  CHECK(T::rowAt(rowY(0)) == "DEADBEEFAAAA (You) 0" && T::rowAt(rowY(1)) == "Alice 0" && T::rowAt(rowY(2)).empty(),
        "rows '%s' / '%s' / '%s'", T::rowAt(rowY(0)).c_str(), T::rowAt(rowY(1)).c_str(), T::rowAt(rowY(2)).c_str());
  bool scoreRight = false;
  for (auto& d : T::screen) if (d.y == rowY(1) && d.text == "0") scoreRight = d.x + Display::textWidth("0") == Display::kScreenWidth - 2;
  CHECK(scoreRight, "score not right-aligned");
  CHECK(Display::textWidth("Race Room  19-20/20") <= Display::kScreenWidth - 2, "widest title fits");

  g_test = "R1-2 rotation moves the focus down the list and scrolls; clamps at the Leave row; back up to the action";
  size_t pubs0 = T::pubs.size();
  rot(+1); tick();
  CHECK(T::rowAt(rowY(0)) == "> DEADBEEFAAAA (You) 0" && T::rowAt(actionY()) == "Start Round", "focus self: '%s' '%s'",
        T::rowAt(rowY(0)).c_str(), T::rowAt(actionY()).c_str());
  rot(+1); rot(+1); tick();
  CHECK(T::rowAt(titleY()) == "Race Room  2-3/5" && T::rowAt(rowY(0)) == "Alice 0" && T::rowAt(rowY(1)) == "> Bob 0",
        "scrolled: '%s' | '%s' | '%s'", T::rowAt(titleY()).c_str(), T::rowAt(rowY(0)).c_str(), T::rowAt(rowY(1)).c_str());
  for (int i = 0; i < 8; i++) rot(+1);
  tick();
  CHECK(T::rowAt(titleY()) == "Race Room  5-5/5" && T::rowAt(rowY(0)) == "Dave 0" && T::rowAt(rowY(1)) == "> Leave room",
        "clamped at the Leave row: '%s' '%s' '%s'", T::rowAt(titleY()).c_str(), T::rowAt(rowY(0)).c_str(), T::rowAt(rowY(1)).c_str());
  for (int i = 0; i < 5; i++) rot(-1);
  tick();
  CHECK(T::rowAt(rowY(0)) == "> DEADBEEFAAAA (You) 0" && T::rowAt(titleY()) == "Race Room  1-2/5", "up: '%s'",
        T::rowAt(rowY(0)).c_str());
  rot(-1); rot(-1); rot(-1); tick();
  CHECK(T::rowAt(actionY()) == "> Start Round" && T::rowAt(rowY(0)) == "DEADBEEFAAAA (You) 0", "back on action");
  CHECK(T::pubs.size() == pubs0 && devRoom()->phase == RaceProtocol::PHASE_LOBBY && !g_roomPttActive && top() == screenRaceRoom,
        "rotation acted");

  g_test = "R1-3 Short with a participant focused only returns focus to the action (no Start); the next Short starts";
  rot(+1); rot(+1); tick();
  uint32_t v0 = devRoom()->version;
  shortP(); tick();
  CHECK(devRoom()->version == v0 && top() == screenRaceRoom && T::rowAt(actionY()) == "> Start Round", "Short on a participant acted");
  T::now += 20; shortP(); tick();
  CHECK(devRoom()->phase == RaceProtocol::PHASE_ROUND && top() == screenRaceGuess, "Start after returning");

  g_test = "R1-4 same in one batch: [+1, +1, Short] -> no Start; [+1, Short, Short] -> exactly one Start";
  ownerLobby(4);
  v0 = devRoom()->version;
  rot(+1); rot(+1); shortP(); tick();
  CHECK(devRoom()->version == v0 && top() == screenRaceRoom && T::rowAt(actionY()) == "> Start Round", "batch 1");
  T::now += 20; rot(+1); shortP(); T::now += 30; shortP(); tick();
  CHECK(devRoom()->version == v0 + 1 && devRoom()->phase == RaceProtocol::PHASE_ROUND && top() == screenRaceGuess,
        "batch 2: v%u", devRoom()->version);

  g_test = "R1-5 focus is kept by device identity when someone joins; the view follows it";
  ownerLobby(3);  // self, Alice, Bob, Carol
  rot(+1); rot(+1); rot(+1); tick();  // Bob
  CHECK(T::rowAt(rowY(1)) == "> Bob 0", "precondition '%s'", T::rowAt(rowY(1)).c_str());
  g_peers.emplace_back(new Fx::Peer(kPeerIds[3])); Fx::peers.push_back(peer(3)); peer(3)->start();
  presenceName(kPeerIds[3], kPeerNames[3]);
  peersJoin(3, 4);
  CHECK(strcmp(g_roomFocusId, kPeerIds[1]) == 0 && T::rowAt(rowY(1)) == "> Bob 0" && T::rowAt(titleY()) == "Race Room  2-3/5",
        "after join: '%s' '%s'", T::rowAt(titleY()).c_str(), T::rowAt(rowY(1)).c_str());

  g_test = "R1-6 a participant leaving (through its own Leave): identity tracking and clamp to a neighbour";
  // Alice (listed before the focus) leaves: the focus stays on Bob.
  CHECK(peer(0)->eng.leave(), "Alice leave"); tick(3);
  CHECK(strcmp(g_roomFocusId, kPeerIds[1]) == 0 && T::rowAt(rowY(0)) == "> Bob 0", "focus moved off Bob: '%s' '%s'",
        g_roomFocusId, T::rowAt(rowY(0)).c_str());
  // the focused participant (Bob) leaves: clamp to the neighbour now at its index
  CHECK(peer(1)->eng.leave(), "Bob leave"); tick(3);
  CHECK(strcmp(g_roomFocusId, kPeerIds[2]) == 0 && T::rowAt(rowY(0)) == "> Carol 0", "clamped: '%s' / '%s'", g_roomFocusId,
        T::rowAt(rowY(0)).c_str());
  CHECK(peer(2)->eng.leave() && peer(3)->eng.leave(), "others leave"); tick(4);
  CHECK(strcmp(g_roomFocusId, kLeaveRowId) == 0 && T::rowAt(rowY(1)) == "> Leave room" && T::rowAt(titleY()) == "Race Room",
        "clamped to the last row: '%s' '%s'", g_roomFocusId, T::rowAt(rowY(1)).c_str());

  g_test = "R1-7 DOT (PTT) works with a participant focused and does not move the focus";
  ownerLobby(4);
  rot(+1); rot(+1); tick();
  press(InputEventType::DOT_PRESS_START, T::now); tick();
  CHECK(g_roomPttActive && strcmp(g_roomFocusId, kPeerIds[0]) == 0, "PTT start");
  press(InputEventType::DOT_RELEASE, T::now); tick();
  CHECK(!g_roomPttActive && strcmp(g_roomFocusId, kPeerIds[0]) == 0 && devRoom()->phase == RaceProtocol::PHASE_LOBBY, "PTT stop");

  g_test = "R1-8 re-entering the Room (Guess -> Back) starts on the action row";
  ownerLobby(4);
  shortP(); tick();  // Start Round -> Guess
  CHECK(top() == screenRaceGuess, "precondition");
  backP(); tick(2);
  rot(+1); rot(+1); rot(+1); tick();
  enterGuessScreen(); tick();
  backP(); tick(2);
  CHECK(top() == screenRaceRoom && g_roomFocusId[0] == '\0' && T::rowAt(actionY()) == "> Continue",
        "focus '%s' action '%s'", g_roomFocusId, T::rowAt(actionY()).c_str());

  g_test = "R1-9 the room closing rebuilds the list and resets the focus to the action";
  memberOf(3);
  rot(+1); rot(+1); rot(+1); tick();
  CHECK(peer(0)->eng.leave(), "owner closes"); tick(3);
  CHECK(g_roomFocusId[0] == '\0' || g_rowKind[resolveRoomFocus()] == RoomRowKind::FINAL, "focus '%s'", g_roomFocusId);
  CHECK(T::rowAt(actionY()).find("Invite to Play") != std::string::npos && T::rowAt(statusY()) == "Room closed",
        "after close '%s' / '%s'", T::rowAt(actionY()).c_str(), T::rowAt(statusY()).c_str());

  g_test = "R1-10 a name change redraws only that row";
  ownerLobby(4);
  rot(+1); rot(+1); rot(+1); tick();  // window: Alice, > Bob
  size_t before = T::drawLog.size();
  presenceName(kPeerIds[0], "Alicia"); tick();
  int redraws = 0; bool bobRedrawn = false;
  for (size_t i = before; i < T::drawLog.size(); i++) {
    if (T::drawLog[i].text == "Alicia") redraws++;
    if (T::drawLog[i].text == "> Bob") bobRedrawn = true;
  }
  CHECK(redraws == 1 && !bobRedrawn && T::rowAt(rowY(0)) == "Alicia 0", "redraws %d bob %d", redraws, bobRedrawn);
}

static void r2() {
  g_test = "R2-1 Start Round enters Guess exactly once; one committed ROUND; Back shows Continue";
  ownerLobby(1);
  uint8_t depth = g_stackSize;
  int sp = statePubs();
  shortP(); tick();
  CHECK(top() == screenRaceGuess && g_stackSize == depth + 1 && statePubs() == sp + 1 &&
            devRoom()->phase == RaceProtocol::PHASE_ROUND && g_guessNoticeText == nullptr && !g_pendingAutoEnterGuess,
        "depth %u pubs %d", g_stackSize, statePubs() - sp);
  tick(3);
  CHECK(top() == screenRaceGuess && g_stackSize == depth + 1 && T::rowAt(guessRowY()).rfind("Guess:", 0) == 0, "Guess not stable");

  g_test = "R2-2 the starter's own state echo (and a peer's view of it) does not enter Guess again";
  settleMs(4000);
  CHECK(g_stackSize == depth + 1 && !g_pendingAutoEnterGuess && peer(0)->eng.view()->phase == RaceProtocol::PHASE_ROUND,
        "echo re-entered");
  backP(); tick(2);
  CHECK(top() == screenRaceRoom && T::rowAt(actionY()) == "> Continue" && g_stackSize == depth, "Back to Room");

  g_test = "R2-3 history browsing works on the Guess screen entered by Start Round";
  ownerLobby(1);
  shortP(); tick(); tick();
  uint8_t wrong[4] = {static_cast<uint8_t>((g_secret[0] + 1) % 10), g_secret[0], g_secret[1], g_secret[2]};
  memcpy(g_digitEntry.digits, wrong, 4);
  g_digitEntry.count = 4; g_raceGuessDirty = true; tick();
  T::now += 20; shortP(); tick();
  rot(-1); rot(-1); tick();
  CHECK(g_raceBrowse.browsing && g_raceBrowse.selected == 0 && T::rowAt(guessRowY() - lh).rfind(">", 0) == 0,
        "browse on new Guess");

  g_test = "R2-4 publish unconfirmed: still enters Guess once (committed); republished until its echo; no rollback";
  ownerLobby(1);
  depth = g_stackSize;
  T::publishScript.push_back(false);
  shortP(); tick();
  CHECK(top() == screenRaceGuess && g_stackSize == depth + 1 && devRoom()->phase == RaceProtocol::PHASE_ROUND,
        "unconfirmed path");
  CHECK(peer(0)->eng.view()->phase == RaceProtocol::PHASE_LOBBY, "peer saw the lost publish");
  T::connected = true;
  settleMs(8000);
  CHECK(peer(0)->eng.view()->phase == RaceProtocol::PHASE_ROUND && devRoom()->phase == RaceProtocol::PHASE_ROUND &&
            top() == screenRaceGuess && g_stackSize == depth + 1,
        "not republished / navigation changed");
  for (auto& d : T::drawLog) CHECK(d.text.find("elivered") == std::string::npos, "no delivery wording");

  g_test = "R2-5 not Ready: refused on the Room, nothing committed, no navigation";
  ownerLobby(1);
  depth = g_stackSize;
  uint32_t v0 = devRoom()->version;
  T::connected = false;
  shortP(); tick();
  CHECK(top() == screenRaceRoom && g_stackSize == depth && devRoom()->version == v0 &&
            T::rowAt(actionY()) == "Connecting, try again",
        "refusal '%s'", T::rowAt(actionY()).c_str());
  T::connected = true;

  g_test = "R2-6 [Start Short, second Short] in one batch: one Guess push; the queued Short is dropped (replay window)";
  ownerLobby(1);
  depth = g_stackSize;
  v0 = devRoom()->version;
  shortP(); T::now += 1; shortP(); tick(); tick(2);
  CHECK(top() == screenRaceGuess && g_stackSize == depth + 1 && devRoom()->version == v0 + 1, "depth %u", g_stackSize);
  T::now += 300; shortP(); tick();
  CHECK(top() == Menu::confirmPromptScreen, "a later Short is processed by Guess (Exit prompt for an empty draft)");

  g_test = "R2-7 input left after Start Round belongs to Guess: [Short, -1] -> Guess front (browsing), not the Room focus";
  ownerLobby(4);
  shortP(); rot(-1); tick(); tick();
  CHECK(top() == screenRaceGuess && g_raceBrowse.browsing && g_raceBrowse.selected == -1 && g_roomFocusId[0] == '\0',
        "browsing %d focus '%s'", g_raceBrowse.browsing, g_roomFocusId);

  g_test = "R2-8 member: Join stays on the Room; a peer's round enters Guess automatically; Continue re-enters";
  memberOf(1);
  CHECK(top() == screenRaceRoom && T::rowAt(actionY()) == "Waiting for Alice", "after Join: '%s'", T::rowAt(actionY()).c_str());
  CHECK(peer(0)->eng.startRound(), "peer start"); tick(3);
  CHECK(top() == screenRaceGuess, "auto-entry on the coordinator's round");
  backP(); tick(2);
  CHECK(top() == screenRaceRoom && T::rowAt(actionY()) == "> Continue", "'%s'", T::rowAt(actionY()).c_str());
  shortP(); tick();
  CHECK(top() == screenRaceGuess, "Continue");
}

// =============================================================================
static void r3_r5() {
  g_test = "U1 a member's correct guess: CLAIM, 'Solved! 4A0B', 'Confirming...', then the confirmed score";
  memberOf(1);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "start"); tick(3);
  CHECK(top() == screenRaceGuess && memcmp(g_secret, "\x09\x08\x07\x06", 4) == 0, "secret 9876");
  Fx::dropIf = [](const Fx::Msg& m) { return m.from == Identity::deviceId(); };  // hold the CLAIM back
  uint8_t d[4] = {9, 8, 7, 6}; memcpy(g_digitEntry.digits, d, 4); g_digitEntry.count = 4;
  T::now += 20; shortP(); tick(2);
  CHECK(top() == screenRaceRoom && T::rowAt(statusY()) == "Solved! 4A0B" && T::rowAt(actionY()) == "Confirming...",
        "status '%s' action '%s'", T::rowAt(statusY()).c_str(), T::rowAt(actionY()).c_str());
  Fx::dropIf = nullptr;
  settleMs(5000);  // resend
  CHECK(devRoom()->phase == RaceProtocol::PHASE_LOBBY && std::string(devRoom()->resultWinner) == Identity::deviceId(),
        "claim not confirmed");
  CHECK(T::rowAt(actionY()) == "> Start Round" && T::rowAt(rowY(1)) == "DEADBEEFAAAA (You) 1",
        "winner holds the start right; score '%s' / action '%s'", T::rowAt(rowY(1)).c_str(), T::rowAt(actionY()).c_str());

  g_test = "U2 the winner holds the start right: the coordinator waits for it; a member START enters Guess on arrival";
  CHECK(!peer(0)->eng.canStart() && !peer(0)->eng.startRound(), "coordinator started over the holder");
  shortP(); tick();
  CHECK(T::rowAt(actionY()) == "Starting..." || top() == screenRaceGuess, "'%s'", T::rowAt(actionY()).c_str());
  tick(4);
  CHECK(top() == screenRaceGuess && peer(0)->eng.view()->phase == RaceProtocol::PHASE_ROUND, "member START");

  g_test = "U3 another member wins: 'Solved by Alice: <secret>' on Guess, then back to the Room; score beside the name";
  memberOf(1);
  peer(0)->script = {1, 2, 3, 4};
  peer(0)->eng.startRound(); tick(3);
  CHECK(top() == screenRaceGuess, "precondition");
  CHECK(peer(0)->eng.submitCorrectGuess(peer(0)->eng.view()->secret), "Alice solves"); tick(2);
  CHECK(T::visible("Solved by Alice: 1234"), "outcome not shown");
  T::now += 1600; tick(2);
  CHECK(top() == screenRaceRoom && T::rowAt(rowY(0)) == "Alice 1" && T::rowAt(actionY()) == "Waiting for Alice",
        "'%s' '%s'", T::rowAt(rowY(0)).c_str(), T::rowAt(actionY()).c_str());

  g_test = "U4 a late claim: 'Already solved'; no score";
  memberOf(2);
  peer(0)->eng.startRound(); tick(3);
  uint8_t sec[4]; memcpy(sec, g_secret, 4);
  Fx::dropIf = [](const Fx::Msg& m) { return m.from == Identity::deviceId(); };
  memcpy(g_digitEntry.digits, sec, 4); g_digitEntry.count = 4; T::now += 20; shortP(); tick(2);
  CHECK(peer(1)->eng.submitCorrectGuess(sec), "Bob claims first"); tick(2);
  Fx::dropIf = nullptr;
  settleMs(5000);
  CHECK(T::rowAt(actionY()) == "Waiting for Bob" && !g_engine->pendingOp(nullptr), "late claim still pending: '%s'",
        T::rowAt(actionY()).c_str());
  CHECK(devRoom()->entries[RaceProtocol::findEntry(*devRoom(), Identity::deviceId())].score == 0 &&
            std::string(devRoom()->resultWinner) == kPeerIds[1],
        "late claim scored");

  g_test = "U5 Leave row (member): prompt; No keeps membership; Yes leaves only this device";
  memberOf(2);
  for (int i = 0; i < 6; i++) rot(+1);
  tick();
  CHECK(T::rowAt(rowY(1)) == "> Leave room" || T::visible("> Leave room"), "Leave row focused");
  shortP(); tick(2);
  CHECK(top() == Menu::confirmPromptScreen && T::visible("Leave room?"), "prompt");
  press(InputEventType::DOT_RELEASE, T::now); tick(2);  // default answer: No
  CHECK(top() == screenRaceRoom && g_engine->state() == RaceProtocol::MS_MEMBER &&
            RaceProtocol::isActive(*peer(0)->eng.view(), Identity::deviceId()),
        "No changed membership");
  for (int i = 0; i < 6; i++) rot(+1);
  tick(); shortP(); tick();
  rot(+1); press(InputEventType::DOT_RELEASE, T::now); tick(2);  // Yes
  CHECK(g_engine->state() == RaceProtocol::MS_LEAVING || g_engine->state() == RaceProtocol::MS_NONE, "Yes did not leave");
  settleMs(1000);
  CHECK(g_engine->state() == RaceProtocol::MS_NONE && !RaceProtocol::isActive(*peer(0)->eng.view(), Identity::deviceId()) &&
            RaceProtocol::isActive(*peer(0)->eng.view(), kPeerIds[1]) && peer(1)->eng.state() == RaceProtocol::MS_MEMBER,
        "member Leave");
  CHECK(T::rowAt(actionY()) == "> Invite to Play", "'%s'", T::rowAt(actionY()).c_str());

  g_test = "U6 owner Leave: the prompt says it closes the room; Yes closes it for everyone (final scores kept)";
  ownerLobby(2);
  for (int i = 0; i < 6; i++) rot(+1);
  tick(); shortP(); tick(2);
  CHECK(top() == Menu::confirmPromptScreen && T::visible("Leave room?") && T::visible("Closes it for everyone"), "owner prompt");
  rot(+1); press(InputEventType::DOT_RELEASE, T::now); tick(4);  // Yes
  CHECK(g_engine->state() == RaceProtocol::MS_NONE && peer(0)->eng.state() == RaceProtocol::MS_NONE &&
            peer(1)->eng.state() == RaceProtocol::MS_NONE && peer(0)->eng.notice() == RaceProtocol::NOTICE_ROOM_CLOSED &&
            peer(0)->eng.finalView() && RaceProtocol::activeCount(*peer(0)->eng.finalView()) == 3,
        "owner Leave");

  g_test = "U7 Back is navigation only: Room -> Back -> re-enter keeps membership, scores and the peers' view";
  memberOf(1);
  uint32_t v = peer(0)->eng.view()->version;
  backP(); tick(2);
  CHECK(top() == parentStub, "Back left the Room");
  settleMs(2000);
  Menu::pushScreen(screenRaceRoom); tick(2);
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER && peer(0)->eng.view()->version == v &&
            RaceProtocol::isActive(*peer(0)->eng.view(), Identity::deviceId()) && T::rowAt(actionY()) == "Waiting for Alice",
        "Back changed membership");

  g_test = "U8 reboot: 'Reconnecting...' (Leave only) until the room state; disconnect changes nothing";
  Fx::deviceOnline = false;
  rebootRaceService();  // reboot of the engine with the same NVS
  tick(2);
  CHECK(T::rowAt(actionY()) == "Reconnecting..." && T::rowAt(statusY()) == "Reconnecting...", "'%s' '%s'",
        T::rowAt(actionY()).c_str(), T::rowAt(statusY()).c_str());
  settleMs(20000);
  CHECK(RaceProtocol::isActive(*peer(0)->eng.view(), Identity::deviceId()), "disconnect removed the device");
  Fx::deviceOnline = true;
  for (auto& kv : Fx::retained) Fx::deliverToDevice(kv.second);  // reconnect: retained states
  tick(3);
  CHECK(T::rowAt(actionY()) == "Waiting for Alice" && T::rowAt(statusY()).empty(), "recovered: '%s' '%s'",
        T::rowAt(actionY()).c_str(), T::rowAt(statusY()).c_str());

  g_test = "U9 coordinator unavailable: the pending CLAIM waits (no timeout, no takeover); 'Waiting for Alice' after 15 s";
  memberOf(2);
  peer(0)->eng.startRound(); tick(3);
  CHECK(top() == screenRaceGuess, "precondition");
  peer(0)->online = false;  // the coordinator disappears (no Leave)
  memcpy(g_digitEntry.digits, g_secret, 4); g_digitEntry.count = 4; T::now += 20; shortP(); tick(2);
  CHECK(T::rowAt(actionY()) == "Confirming..." && T::rowAt(statusY()) == "Solved! 4A0B", "'%s' '%s'",
        T::rowAt(actionY()).c_str(), T::rowAt(statusY()).c_str());
  settleMs(16000);
  CHECK(T::rowAt(statusY()) == "Waiting for Alice" && g_engine->state() == RaceProtocol::MS_MEMBER &&
            g_engine->claimPending(devRoom()->roundStart) && T::rowAt(actionY()) == "Confirming...",
        "'%s' '%s'", T::rowAt(statusY()).c_str(), T::rowAt(actionY()).c_str());
  settleMs(60000);
  CHECK(g_engine->claimPending(devRoom()->roundStart) && peer(1)->eng.state() == RaceProtocol::MS_MEMBER, "gave up / took over");
  peer(0)->online = true;
  settleMs(35000);  // resend backoff is capped at 30 s
  CHECK(std::string(devRoom()->resultWinner) == Identity::deviceId() && T::rowAt(statusY()).empty(),
        "not completed after the coordinator returned: '%s'", T::rowAt(statusY()).c_str());

  g_test = "U10 frozen (same-version conflict): 'Room data inconsistent', 'Leave only', no Start/Continue";
  memberOf(1);
  {
    RaceProtocol::RoomState s = *devRoom(); s.createdUnix ^= 1;
    uint8_t b[600]; size_t l = RaceProtocol::encodeState(s, b, sizeof(b));
    char topic[24]; snprintf(topic, sizeof(topic), "r2/%s", kPeerIds[0]);
    handleRaceStatePacket("GROUP1", topic, b, l);
  }
  peer(0)->eng.startRound(); tick(3);
  CHECK(top() == screenRaceRoom && T::rowAt(statusY()) == "Room data inconsistent" && T::rowAt(actionY()) == "Leave only",
        "'%s' '%s'", T::rowAt(statusY()).c_str(), T::rowAt(actionY()).c_str());
  shortP(); tick();
  CHECK(top() == screenRaceRoom, "acted while frozen");

  g_test = "U10b conflict detected while on Guess: the round ends there ('Round ended'); a correct guess is not sent";
  memberOf(1);
  peer(0)->eng.startRound(); tick(3);
  CHECK(top() == screenRaceGuess, "precondition");
  {
    RaceProtocol::RoomState s = *devRoom(); s.createdUnix ^= 1;
    uint8_t b[600]; size_t l = RaceProtocol::encodeState(s, b, sizeof(b));
    char topic[24]; snprintf(topic, sizeof(topic), "r2/%s", kPeerIds[0]);
    handleRaceStatePacket("GROUP1", topic, b, l);
  }
  memcpy(g_digitEntry.digits, g_secret, 4); g_digitEntry.count = 4;
  tick();
  CHECK(T::visible("Round ended"), "frozen round still playable");
  T::now += 20; shortP(); tick(2);
  CHECK(!g_engine->pendingOp(nullptr) && peer(0)->eng.view()->phase == RaceProtocol::PHASE_ROUND, "claim sent while frozen");

  g_test = "U11 storage failure while applying: 'Storage error - room paused'; nothing applied";
  memberOf(1);
  Storage::race().failWrite = [](const char* k) { return strcmp(k, "rm_member") == 0; };
  uint32_t shownV = devRoom()->version;
  peer(0)->eng.startRound(); tick(3);
  CHECK(T::rowAt(statusY()) == "Storage error - room paused" && devRoom()->version == shownV && top() == screenRaceRoom,
        "'%s' v%u", T::rowAt(statusY()).c_str(), devRoom()->version);
  Storage::race().failWrite = nullptr;

  g_test = "U12 discovery: a new room in the group sets the Race invite notification and lists 'Join <name> (n)'";
  freshDevice(1);
  g_invitePending = 0;
  CHECK(peer(0)->eng.createRoom("GROUP1"), "create"); tick(3);
  CHECK(g_invitePending == 1, "notification %d", g_invitePending);
  CHECK(T::rowAt(rowY(0)) == "Join Alice (1)" && T::rowAt(actionY()) == "> Invite to Play", "'%s'", T::rowAt(rowY(0)).c_str());

  g_test = "U13 room full: 'Room full'; not admitted";
  freshDevice(6);
  CHECK(peer(0)->eng.createRoom("GROUP1"), "create"); tick(2);
  for (int i = 1; i < 6; i++) { peer(i)->eng.join("GROUP1", kPeerIds[0]); tick(2); }
  // fill to 20 with synthetic members, through the coordinator's real request path
  for (int i = 0; i < 14; i++) {
    RaceProtocol::Request q; memset(&q, 0, sizeof(q)); q.op = RaceProtocol::OP_JOIN;
    strncpy(q.coordinator, kPeerIds[0], 12); q.n = peer(0)->eng.view()->n; q.nonce = peer(0)->eng.view()->nonce;
    snprintf(q.sender, sizeof(q.sender), "F%011d", i); q.seq = 1; q.basis = peer(0)->eng.view()->version;
    uint8_t b[64]; size_t l = RaceProtocol::encodeRequest(q, b, sizeof(b));
    char topic[24]; snprintf(topic, sizeof(topic), "r2q/%s", kPeerIds[0]);
    peer(0)->eng.onPacket("GROUP1", topic, RaceProtocol::kKindRequest, b, l);
  }
  tick(3);
  CHECK(RaceProtocol::activeCount(*peer(0)->eng.view()) == 20, "20 active (%u)", RaceProtocol::activeCount(*peer(0)->eng.view()));
  rot(+1); tick(); shortP(); tick(4);
  CHECK(g_engine->state() == RaceProtocol::MS_NONE && T::rowAt(statusY()) == "Room full", "'%s' state %d",
        T::rowAt(statusY()).c_str(), g_engine->state());
}

static int devRequests() {
  int n = 0;
  for (auto& p : T::pubs) if (p.topic.rfind("r2q/", 0) == 0 && p.data.size() > 7 && p.data[7] != RaceProtocol::OP_REPLY) n++;
  return n;
}
static void review() {
  g_test = "U15 actual identity.cpp Race counter write failing (Storage::core): Join sends nothing, shows the storage error";
  freshDevice(1);
  CHECK(peer(0)->eng.createRoom("GROUP1"), "peer room"); tick(2);
  Storage::core().failWrite = [](const char* k) { return strcmp(k, "raceSeq") == 0; };  // Race's own counter
  int r0 = devRequests();
  rot(+1); tick(); shortP(); tick(3);
  CHECK(devRequests() == r0 && g_engine->state() == RaceProtocol::MS_NONE, "JOIN sent with an unreserved number (%d)", devRequests() - r0);
  CHECK(T::rowAt(statusY()) == "Storage error" || T::rowAt(actionY()) == "Couldn't join", "'%s' / '%s'",
        T::rowAt(statusY()).c_str(), T::rowAt(actionY()).c_str());
  Storage::core().failWrite = nullptr;
  T::now += 2000; tick(2);
  rot(+1); tick(); shortP(); tick(4);
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER, "Join after recovery");

  g_test = "U16 actual identity.cpp Race counter exhausted: Invite to Play refused, no wrap (both before and after migration)";
  // (a) first reservation, migrating from a message-id counter already at 0xFFFFFFFF
  freshDevice(0);
  Storage::core().kv.clear();
  Storage::core().putULong("idCounter", 0xFFFFFFFFu);
  shortP(); tick(2);
  // the exhausted migration is stored (raceSeq = 0xFFFFFFFF), so it outlives idCounter wrapping later
  CHECK(!g_engine->hasRoom() && statePubs() == 0 && Storage::core().getULong("raceSeq", 0) == 0xFFFFFFFFu &&
            Storage::core().getULong("idCounter", 0) == 0xFFFFFFFFu,
        "room created from an exhausted counter (raceSeq %u)", (unsigned)Storage::core().getULong("raceSeq", 0));
  // (b) Race's own counter at 0xFFFFFFFF, with the message-id counter low (e.g. wrapped by nextId())
  freshDevice(0);
  Storage::core().kv.clear();
  Storage::core().putULong("raceSeq", 0xFFFFFFFFu);
  Storage::core().putULong("idCounter", 3);
  T::now += 2000; tick(2);
  shortP(); tick(2);
  CHECK(!g_engine->hasRoom() && statePubs() == 0 && Storage::core().getULong("raceSeq", 0) == 0xFFFFFFFFu,
        "room created with an exhausted Race counter (raceSeq now %u)", (unsigned)Storage::core().getULong("raceSeq", 0));
  Storage::core().kv.clear();

  g_test = "U17 frozen member's Leave with the NONE write failing: shown as leaving + storage error, not as exited";
  memberOf(1);
  {
    RaceProtocol::RoomState s = *devRoom(); s.createdUnix ^= 1;
    uint8_t b[600]; size_t l = RaceProtocol::encodeState(s, b, sizeof(b));
    char topic[24]; snprintf(topic, sizeof(topic), "r2/%s", kPeerIds[0]);
    handleRaceStatePacket("GROUP1", topic, b, l);
  }
  tick();
  Storage::race().failWrite = [](const char* k) {
    if (strcmp(k, "rm_member") != 0) return false;
    return true;  // every member-record write fails (LEAVING and NONE)
  };
  for (int i = 0; i < 6; i++) rot(+1);
  tick(); shortP(); tick(2);
  rot(+1); press(InputEventType::DOT_RELEASE, T::now); tick(3);  // Yes
  CHECK(T::rowAt(actionY()) != "> Invite to Play" && g_engine->state() != RaceProtocol::MS_NONE,
        "exit shown while nothing was stored: '%s'", T::rowAt(actionY()).c_str());
  CHECK(T::rowAt(statusY()).rfind("Storage error", 0) == 0 || T::rowAt(actionY()).rfind("Storage error", 0) == 0,
        "no storage error shown: status '%s' action '%s'", T::rowAt(statusY()).c_str(), T::rowAt(actionY()).c_str());
  Storage::race().failWrite = nullptr;
  settleMs(3000);
  for (int i = 0; i < 6; i++) rot(+1);
  tick(); shortP(); tick(2); rot(+1); press(InputEventType::DOT_RELEASE, T::now); tick(3);  // Leave again (if still offered)
  settleMs(3000);
  CHECK(g_engine->state() == RaceProtocol::MS_NONE && T::rowAt(actionY()) == "> Invite to Play", "not exited after recovery: '%s'",
        T::rowAt(actionY()).c_str());
}

static void sizes() {
  g_test = "U14 actual wire sizes through race.cpp's publish path (20 entries; worst-case 32-char group)";
  ownerLobby(0);
  const RaceProtocol::RoomState* v = devRoom();
  for (int i = 0; i < 19; i++) {
    RaceProtocol::Request q; memset(&q, 0, sizeof(q)); q.op = RaceProtocol::OP_JOIN;
    strncpy(q.coordinator, Identity::deviceId(), 12); q.n = v->n; q.nonce = v->nonce;
    snprintf(q.sender, sizeof(q.sender), "F%011d", i); q.seq = 1; q.basis = devRoom()->version;
    uint8_t b[64]; size_t l = RaceProtocol::encodeRequest(q, b, sizeof(b));
    CHECK(l == RaceProtocol::kRequestBytes, "request %zu", l);
    char topic[24]; snprintf(topic, sizeof(topic), "r2q/%s", Identity::deviceId());
    handleRaceRequestPacket("GROUP1", topic, b, l);
  }
  tick(2);
  CHECK(devRoom()->count == 20, "count %u", devRoom()->count);
  const T::Pub* rs = nullptr; const T::Pub* rep = nullptr;
  for (auto& p : T::pubs) {
    if (p.topic.rfind("r2/", 0) == 0) rs = &p;
    if (p.topic.rfind("r2q/", 0) == 0) rep = &p;
  }
  CHECK(rs && rs->data.size() == 544 && rs->retained && rs->topic == std::string("r2/") + Identity::deviceId(),
        "RS publish %zu bytes", rs ? rs->data.size() : 0);
  CHECK(rep && rep->data.size() == 6 + 43 && !rep->retained, "reply publish %zu bytes", rep ? rep->data.size() : 0);
  // MQTT 2.5.2 framing with the worst-case 32-character group: "morsebuddy/<group>/<suffix>"
  size_t topicRs = 11 + 32 + 1 + rs->topic.size(), topicQ = 11 + 32 + 1 + rep->topic.size();
  size_t remRs = 2 + topicRs + 2 + rs->data.size(), rxRs = 1 + (remRs < 128 ? 1 : 2) + remRs;
  size_t remRep = 2 + topicQ + 2 + rep->data.size(), rxRep = 1 + (remRep < 128 ? 1 : 2) + remRep;
  size_t remReq = 2 + topicQ + 2 + 6 + RaceProtocol::kRequestBytes, rxReq = 1 + (remReq < 128 ? 1 : 2) + remReq;
  size_t txPart = 1 + (remRs < 128 ? 1 : 2) + 2 + topicRs + 2;
  printf("   wire: RS topic %zu, payload %zu, RX %zu; request RX %zu; reply payload %zu, RX %zu; TX part %zu\n", topicRs,
         rs->data.size(), rxRs, rxReq, rep->data.size(), rxRep, txPart);
  CHECK(topicRs == 59 && topicQ == 60 && rxRs == 610 && rxReq == 126 && rxRep == 115 && txPart == 66 && rxRs <= 1024 &&
            txPart <= 256 && topicQ < 64,
        "wire sizes");
}

static void allocation() {
  g_test = "U18 engine allocation fails at boot: 'Race unavailable', Race inert, saved records untouched, other screens work";
  memberOf(1);  // a member with saved Race records
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER, "precondition");
  std::map<std::string, std::string> saved = Storage::race().kv;
  std::map<std::string, std::string> savedCore = Storage::core().kv;
  int writes0 = Storage::race().writes;
  g_failNothrowNew = true;
  rebootRaceService();
  g_failNothrowNew = false;
  CHECK(g_engine == nullptr, "engine allocated despite the failure");
  size_t pubs0 = T::pubs.size();
  backP(); tick(2);
  Menu::pushScreen(screenRaceRoom); tick(2);
  CHECK(T::rowAt(actionY()) == "Race unavailable" && T::rowAt(rowY(0)).empty() && T::rowAt(statusY()).empty(),
        "screen: action '%s' row0 '%s' status '%s'", T::rowAt(actionY()).c_str(), T::rowAt(rowY(0)).c_str(), T::rowAt(statusY()).c_str());
  // every input and every inbound path: nothing happens, nothing crashes
  shortP(); tick(); rot(+1); tick(); shortP(); tick(); rot(-1); tick();
  press(InputEventType::DOT_PRESS_START, T::now); tick(); press(InputEventType::DOT_RELEASE, T::now); tick();
  CHECK(!g_roomPttActive, "room voice started without an engine");
  CHECK(peer(0)->eng.startRound(), "peer starts a round (its states reach the handlers)");
  settleMs(70000);  // peer heartbeats, room states, the race service tick
  {
    RaceProtocol::Request q; memset(&q, 0, sizeof(q)); q.op = RaceProtocol::OP_JOIN;
    strncpy(q.coordinator, Identity::deviceId(), 12); strncpy(q.sender, kPeerIds[0], 12); q.seq = 1;
    uint8_t b[64]; size_t l = RaceProtocol::encodeRequest(q, b, sizeof(b));
    char topic[24]; snprintf(topic, sizeof(topic), "r2q/%s", Identity::deviceId());
    handleRaceRequestPacket("GROUP1", topic, b, l);
  }
  enterGuessScreen(); tick(3);  // not reachable from the UI; must still be inert
  CHECK(top() != screenRaceGuess || T::visible("Round ended"), "Guess usable without an engine");
  T::now += 2000; tick(2);
  CHECK(T::pubs.size() == pubs0, "%zu publish(es) without an engine", T::pubs.size() - pubs0);
  CHECK(Storage::race().kv == saved && Storage::race().writes == writes0 && Storage::core().kv == savedCore,
        "saved Race records changed (writes %d)", Storage::race().writes - writes0);
  backP(); tick(2);
  CHECK(top() == parentStub, "Back did not leave the Room");
  Menu::pushScreen(screenRaceEntry); tick(2);  // Race entry still routes (to the Room) without crashing
  CHECK(T::rowAt(actionY()) == "Race unavailable", "'%s'", T::rowAt(actionY()).c_str());
  backP(); tick(2);

  g_test = "U18b next boot with memory available: the same saved membership is restored";
  rebootRaceService();
  CHECK(g_engine != nullptr && g_engine->state() == RaceProtocol::MS_MEMBER &&
            std::string(g_engine->roomGroup()) == "GROUP1",
        "membership not restored from the untouched records");
  Menu::pushScreen(screenRaceRoom); tick(2);
  for (auto& kv : Fx::retained) Fx::deliverToDevice(kv.second);
  tick(4);
  CHECK(T::rowAt(actionY()) != "Race unavailable" && devRoom() != nullptr, "'%s'", T::rowAt(actionY()).c_str());

  g_test = "U19 repeated initialization: no new allocation, same engine, no re-boot, no writes, no publishes";
  RaceProtocol::Engine* e0 = g_engine;
  int news0 = g_nothrowNews, w0 = Storage::race().writes;
  size_t p0 = T::pubs.size();
  RaceProtocol::MemberState st0 = g_engine->state();
  bool had = devRoom() != nullptr;
  for (int i = 0; i < 3; i++) raceServiceInit();
  CHECK(g_engine == e0 && g_nothrowNews == news0, "engine replaced or re-allocated (%d allocations)", g_nothrowNews - news0);
  CHECK(g_engine->state() == st0 && (devRoom() != nullptr) == had && Storage::race().writes == w0 && T::pubs.size() == p0,
        "repeated init re-booted the engine (writes %d, pubs %zu)", Storage::race().writes - w0, T::pubs.size() - p0);
  g_failNothrowNew = true;
  raceServiceInit();  // even with allocation failing, an active engine is kept
  g_failNothrowNew = false;
  CHECK(g_engine == e0, "an active engine was dropped by a repeated init");
}

// ---- heap diagnostics (serial lines from race.cpp) ---------------------------
static std::vector<std::string> g_lines;
static void sinkLine(const char* l) { g_lines.push_back(l); }
struct HeapLine {
  bool ok = false;
  std::string event;
  unsigned long uptime = 0, free = 0, minFree = 0, largest = 0;
};
// The complete line must have exactly this shape: nothing else can be logged.
static HeapLine parseHeapLine(const std::string& l) {
  static const std::regex re(
      "^\\[RACE\\]\\[HEAP\\] (pre-alloc|engine-alloc-(?:ok|FAILED) size=[0-9]+|room|periodic) uptime_s=([0-9]+) "
      "free=([0-9]+) min_since_boot=([0-9]+) largest_block=([0-9]+) \\(bytes, internal 8-bit\\)$");
  std::smatch m;
  HeapLine h;
  if (l.size() >= 160 || !std::regex_match(l, m, re)) return h;
  h.ok = true;
  h.event = m[1];
  h.uptime = std::stoul(m[2]); h.free = std::stoul(m[3]); h.minFree = std::stoul(m[4]); h.largest = std::stoul(m[5]);
  return h;
}
static size_t countEvent(const char* ev) {
  size_t n = 0;
  for (auto& l : g_lines) if (parseHeapLine(l).event == ev) n++;
  return n;
}

// =============================================================================
// Guess history binding (hardware finding 1 on 30ed514): the device's own
// guesses for a round survive Leave and rejoin of exactly that room and
// round within one boot, and are never shown in any other room or round.
static int guessRowY(int fromBottom) { return Display::kScreenHeight - lh - fromBottom * lh; }
static bool has9680() {  // one guess, 9 6 8 0 scoring 1A2B against 9876
  return g_raceHistoryCount == 1 && g_raceHistory[0].guessValue == 9680 && g_raceHistory[0].a == 1 && g_raceHistory[0].b == 2;
}
static bool shows9680() { return T::rowAt(guessRowY(1)) == "9 6 8 0 1A2B"; }
static void guess9680() {
  uint8_t d[4] = {9, 6, 8, 0}; memcpy(g_digitEntry.digits, d, 4); g_digitEntry.count = 4; g_raceGuessDirty = true; tick();
  T::now += 20; shortP(); tick(2);
}
// The device in Alice's room, in round 1 (secret 9876), on Guess, with 9 6 8 0 -> 1A2B recorded.
static void inRoundWithGuess() {
  memberOf(1);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "fixture: start"); tick(3);
  CHECK(top() == screenRaceGuess, "fixture: Guess");
  guess9680();
  CHECK(has9680() && shows9680(), "fixture: guess shown '%s'", T::rowAt(guessRowY(1)).c_str());
}
static void roomLeaveYes() {
  for (int i = 0; i < 6; i++) rot(+1);
  tick(); shortP(); tick(2);
  rot(+1); press(InputEventType::DOT_RELEASE, T::now); tick(2);
}
static void backAndReenterRace() {
  backP(); tick(2);
  T::now += 1000; tick();
  Menu::pushScreen(screenRaceRoom); tick(2);
}
// Joins the discovered room listed first (the only one), then reaches its Guess.
static void rejoinFirstRoom() {
  CHECK(T::rowAt(rowY(0)).rfind("Join ", 0) == 0, "Join row '%s'", T::rowAt(rowY(0)).c_str());
  rot(+1); tick(); shortP(); tick(6);
  if (top() == screenRaceRoom && isRoundActive()) { while (resolveRoomFocus() != -1) { rot(-1); tick(); } shortP(); tick(3); }
}

// =============================================================================
// Score placement with the real glyph bearings (hardware finding 2 on
// 30ed514): every score is drawn whole, its ink ending 2 px from the edge.
static void scorePlacement() {
  g_test = "SC1 drawRoomRow() with real FreeSans9pt7b bearings: every score drawn in full, right edge at kScreenWidth - 2";
  ownerLobby(1);
  T::realGlyphs = true;
  const unsigned scores[] = {0, 1, 2, 4, 7, 9, 10, 11, 12, 19, 20, 21, 99, 100, 111, 199, 1000, 65535};
  int y = rowY(0);
  for (unsigned v : scores) {
    g_participantCount = 1;
    g_rowKind[0] = RoomRowKind::PARTICIPANT;
    g_rowScore[0] = static_cast<uint16_t>(v);
    Display::tft().fillRect(0, y, Display::kScreenWidth, lh, ST77XX_BLACK);
    drawRoomRow(static_cast<int16_t>(y), 0, "Alice");
    std::string want = std::to_string(v);
    bool drawn = false;
    for (auto& d : T::screen) {
      if (d.y == y && d.text == want) drawn = d.x + Display::fitWidth(want.c_str()) == Display::kScreenWidth - 2;
    }
    CHECK(drawn && T::rowAt(y) == "Alice " + want, "score %u drawn as '%s'", v, T::rowAt(y).c_str());
  }
  g_test = "SC2 the real Room after a first win: the winner's row shows score 1 (real glyphs)";
  memberOf(1);
  T::realGlyphs = true;
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "start"); tick(3);
  memcpy(g_digitEntry.digits, g_secret, 4); g_digitEntry.count = 4; T::now += 20; shortP(); tick(2);
  settleMs(3000);
  Menu::pushScreen(screenRaceRoom); tick(2);
  bool youOne = false;
  for (int r = 0; r < 3; r++) {
    std::string row = T::rowAt(rowY(r));
    if (row.find("(You)") != std::string::npos) youOne = row.size() >= 2 && row.compare(row.size() - 2, 2, " 1") == 0;
  }
  CHECK(youOne, "rows '%s' | '%s'", T::rowAt(rowY(0)).c_str(), T::rowAt(rowY(1)).c_str());
  T::realGlyphs = false;
}

static void historyBinding() {
  g_test = "HB1 Guess -> Back -> Leave (Yes, completed) -> Back -> rejoin: the same round shows the device's guess again";
  inRoundWithGuess();
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  CHECK(g_engine->state() == RaceProtocol::MS_NONE, "leave completed");
  backAndReenterRace();
  rejoinFirstRoom();
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER && top() == screenRaceGuess, "rejoined the round");
  CHECK(has9680() && shows9680(), "history not restored: count %u row '%s'", g_raceHistoryCount, T::rowAt(guessRowY(1)).c_str());

  g_test = "HB2 the LEAVE is acknowledged late (Back while 'Leaving...', re-enter, then it completes): history kept for the rejoin";
  inRoundWithGuess();
  backP(); tick(2);
  Fx::dropIf = [](const Fx::Msg& m) { return m.from == Identity::deviceId(); };
  roomLeaveYes();
  CHECK(g_engine->state() == RaceProtocol::MS_LEAVING, "LEAVING");
  backAndReenterRace();
  Fx::dropIf = nullptr;
  settleMs(8000);
  CHECK(g_engine->state() == RaceProtocol::MS_NONE && has9680(), "after the late acknowledgement: state %d count %u",
        g_engine->state(), g_raceHistoryCount);
  rejoinFirstRoom();
  CHECK(top() == screenRaceGuess && has9680() && shows9680(), "count %u", g_raceHistoryCount);

  g_test = "HB3 an engine reboot ('Reconnecting...', then the room state): the same round keeps the history";
  inRoundWithGuess();
  backP(); tick(2);
  rebootRaceService(); tick(2);
  for (auto& kv : Fx::retained) Fx::deliverToDevice(kv.second);
  tick(4);
  CHECK(isRoundActive() && has9680(), "count %u", g_raceHistoryCount);

  g_test = "HB4 the round ends (Alice wins) and a new round starts while the device is away: rejoining shows no old guesses";
  inRoundWithGuess();
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  CHECK(peer(0)->eng.submitCorrectGuess(peer(0)->eng.view()->secret), "Alice solves"); tick(2);
  peer(0)->script = {1, 2, 3, 4};
  CHECK(peer(0)->eng.startRound(), "round 2"); tick(2);
  backAndReenterRace();
  rejoinFirstRoom();
  CHECK(top() == screenRaceGuess && memcmp(g_secret, "\x01\x02\x03\x04", 4) == 0, "in round 2");
  CHECK(g_raceHistoryCount == 0 && T::rowAt(guessRowY(1)).empty(), "old round's guess shown: count %u '%s'",
        g_raceHistoryCount, T::rowAt(guessRowY(1)).c_str());

  g_test = "HB5 the round ends while the device is away and the room is in the lobby: rejoining discards the history";
  inRoundWithGuess();
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  CHECK(peer(0)->eng.submitCorrectGuess(peer(0)->eng.view()->secret), "Alice solves"); tick(2);
  backAndReenterRace();
  rejoinFirstRoom();
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER && devRoom() && devRoom()->phase == RaceProtocol::PHASE_LOBBY &&
            g_raceHistoryCount == 0,
        "lobby: count %u", g_raceHistoryCount);

  g_test = "HB6 another coordinator's room whose round has the SAME round number: never shows this room's guess";
  freshDevice(3);  // Alice, Bob, Carol
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice room"); tick(2);
  CHECK(peer(1)->eng.createRoom("GROUP1"), "Bob room"); tick(2);
  CHECK(peer(2)->eng.join("GROUP1", kPeerIds[1]), "Carol joins Bob"); tick(2);  // Bob's room: v2
  {
    int aliceRow = T::rowAt(rowY(0)).rfind("Join Alice", 0) == 0 ? 0 : 1;
    for (int i = 0; i <= aliceRow; i++) rot(+1);
    tick(); shortP(); tick(4);
  }
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER && std::string(g_engine->view()->coordinator) == kPeerIds[0], "in Alice's room");
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "Alice round"); tick(3);
  peer(1)->script = {9, 8, 7, 6};
  CHECK(peer(1)->eng.startRound(), "Bob round"); tick(2);
  CHECK(peer(0)->eng.view()->roundStart == peer(1)->eng.view()->roundStart, "fixture: same round number %u / %u",
        peer(0)->eng.view()->roundStart, peer(1)->eng.view()->roundStart);
  guess9680();
  CHECK(has9680(), "fixture: guess");
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  CHECK(g_engine->state() == RaceProtocol::MS_NONE && has9680(), "left Alice's room, history kept (count %u)", g_raceHistoryCount);
  backAndReenterRace();
  {
    int bobRow = T::rowAt(rowY(0)).rfind("Join Bob", 0) == 0 ? 0 : 1;
    for (int i = 0; i <= bobRow; i++) rot(+1);
    tick(); shortP(); tick(6);
    if (top() == screenRaceRoom && isRoundActive()) { while (resolveRoomFocus() != -1) { rot(-1); tick(); } shortP(); tick(3); }
  }
  CHECK(g_engine->state() == RaceProtocol::MS_MEMBER && std::string(g_engine->view()->coordinator) == kPeerIds[1] &&
            top() == screenRaceGuess,
        "in Bob's round");
  CHECK(g_raceHistoryCount == 0 && T::rowAt(guessRowY(1)).empty(), "Alice's guess shown in Bob's room: count %u '%s'",
        g_raceHistoryCount, T::rowAt(guessRowY(1)).c_str());

  g_test = "HB7 the same coordinator's NEW room (new n and nonce) whose round has the same number: no old guess";
  inRoundWithGuess();
  uint32_t oldN = peer(0)->eng.view()->n, oldNonce = peer(0)->eng.view()->nonce, oldStart = peer(0)->eng.view()->roundStart;
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  CHECK(peer(0)->eng.leave(), "Alice closes her room"); tick(2);
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice's new room"); tick(2);
  backAndReenterRace();
  rot(+1); tick(); shortP(); tick(4);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "new room's round"); tick(3);
  const RaceProtocol::RoomState* nv = peer(0)->eng.view();
  CHECK(nv->roundStart == oldStart && (nv->n != oldN || nv->nonce != oldNonce), "fixture: same round number, new identity");
  CHECK(top() == screenRaceGuess && g_raceHistoryCount == 0 && T::rowAt(guessRowY(1)).empty(),
        "old room's guess shown: count %u '%s'", g_raceHistoryCount, T::rowAt(guessRowY(1)).c_str());

  // HB8-HB10: rooms that differ from the bound one in exactly ONE identity
  // field (the nonce is scripted), each with the same round number.
  const uint32_t kNonce = 0x1234ABCDu;
  g_test = "HB8 only the coordinator differs (both rooms n=1, same nonce, same round number): no old guess";
  freshDevice(3);  // Alice, Bob, Carol
  peer(0)->script = {kNonce};
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice room"); tick(2);
  rot(+1); tick(); shortP(); tick(4);  // the device joins Alice (only room listed)
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "Alice round"); tick(3);
  guess9680();
  CHECK(has9680(), "fixture: guess");
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  peer(1)->script = {kNonce};
  CHECK(peer(1)->eng.createRoom("GROUP1"), "Bob room"); tick(2);
  CHECK(peer(2)->eng.join("GROUP1", kPeerIds[1]), "Carol joins Bob"); tick(2);
  peer(1)->script = {9, 8, 7, 6};
  CHECK(peer(1)->eng.startRound(), "Bob round"); tick(2);
  CHECK(peer(1)->eng.view()->n == peer(0)->eng.view()->n && peer(1)->eng.view()->nonce == peer(0)->eng.view()->nonce &&
            peer(1)->eng.view()->roundStart == peer(0)->eng.view()->roundStart,
        "fixture: only the coordinator differs");
  backAndReenterRace();
  {
    int bobRow = T::rowAt(rowY(0)).rfind("Join Bob", 0) == 0 ? 0 : 1;
    for (int i = 0; i <= bobRow; i++) rot(+1);
    tick(); shortP(); tick(6);
    if (top() == screenRaceRoom && isRoundActive()) { while (resolveRoomFocus() != -1) { rot(-1); tick(); } shortP(); tick(3); }
  }
  CHECK(std::string(g_engine->view()->coordinator) == kPeerIds[1] && top() == screenRaceGuess, "in Bob's round");
  CHECK(g_raceHistoryCount == 0, "count %u", g_raceHistoryCount);

  // The device rejoins during the new room's round (a lobby view would
  // discard the history whatever the identity); Bob's join makes the round
  // number equal (create v1, join v2, start v3).
  g_test = "HB9 only the room counter n differs (same coordinator, same nonce, same round number): no old guess";
  freshDevice(2);  // Alice, Bob
  peer(0)->script = {kNonce};
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice room A"); tick(2);
  rot(+1); tick(); shortP(); tick(4);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "round A"); tick(3);
  guess9680();
  CHECK(has9680(), "fixture: guess");
  uint32_t nA = peer(0)->eng.view()->n, startA = peer(0)->eng.view()->roundStart;
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  CHECK(peer(0)->eng.leave(), "close A"); tick(2); settleMs(1000);
  peer(0)->script = {kNonce};
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice room B"); tick(2);
  CHECK(peer(1)->eng.join("GROUP1", kPeerIds[0]), "Bob joins B"); tick(2);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "round B"); tick(2);
  CHECK(peer(0)->eng.view()->n != nA && peer(0)->eng.view()->nonce == kNonce && peer(0)->eng.view()->roundStart == startA,
        "fixture: only n differs");
  backAndReenterRace();
  rejoinFirstRoom();
  CHECK(top() == screenRaceGuess && g_raceHistoryCount == 0, "count %u", g_raceHistoryCount);

  g_test = "HB10 only the nonce differs (the coordinator's storage was erased: n=1 again, same round number): no old guess";
  freshDevice(2);
  peer(0)->script = {kNonce};
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice room"); tick(2);
  nA = peer(0)->eng.view()->n;
  rot(+1); tick(); shortP(); tick(4);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "round"); tick(3);
  startA = peer(0)->eng.view()->roundStart;
  guess9680();
  CHECK(has9680(), "fixture: guess");
  backP(); tick(2);
  roomLeaveYes();
  settleMs(2000);
  peer(0)->nvs.clear(); peer(0)->seqCounter = 0;  // erase
  peer(0)->eng = RaceProtocol::Engine(); peer(0)->start(); tick(2);
  peer(0)->script = {kNonce + 1};
  CHECK(peer(0)->eng.createRoom("GROUP1"), "Alice room after erase"); tick(2);
  CHECK(peer(1)->eng.join("GROUP1", kPeerIds[0]), "Bob joins"); tick(2);
  peer(0)->script = {9, 8, 7, 6};
  CHECK(peer(0)->eng.startRound(), "round after erase"); tick(2);
  CHECK(peer(0)->eng.view()->n == nA && peer(0)->eng.view()->nonce != kNonce && peer(0)->eng.view()->roundStart == startA,
        "fixture: only the nonce differs (n %u/%u start %u/%u)", peer(0)->eng.view()->n, nA, peer(0)->eng.view()->roundStart, startA);
  backAndReenterRace();
  rejoinFirstRoom();
  CHECK(top() == screenRaceGuess && g_raceHistoryCount == 0, "count %u", g_raceHistoryCount);
}

static void heapDiagnostics() {
  g_test = "U20 heap diagnostics: allocation result, before/after figures, labels match the values reported";
  g_hostSerialSink = sinkLine;
  g_fakeHeapFree = 150000; g_fakeHeapMinFree = 140000; g_fakeHeapLargest = 110000;
  g_fakeHeapCapsSeen = 0;
  g_heapModel = true;
  g_lines.clear();
  rebootRaceService();
  const unsigned long sz = sizeof(RaceProtocol::Engine);
  CHECK(g_engine != nullptr && g_lines.size() == 2, "%zu lines at allocation", g_lines.size());
  if (g_lines.size() == 2) {
    HeapLine a = parseHeapLine(g_lines[0]), b = parseHeapLine(g_lines[1]);
    CHECK(a.ok && a.event == "pre-alloc" && a.free == 150000 && a.minFree == 140000 && a.largest == 110000 &&
              a.uptime == T::now / 1000,
          "pre-alloc line: '%s'", g_lines[0].c_str());
    CHECK(b.ok && b.event == "engine-alloc-ok size=" + std::to_string(sz) && b.free == 150000 - sz &&
              b.minFree == 140000 && b.largest == 110000 - sz,
          "post-alloc line: '%s'", g_lines[1].c_str());
  }
  CHECK(g_fakeHeapCapsSeen == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), "capability mask 0x%x",
        static_cast<unsigned>(g_fakeHeapCapsSeen));

  g_test = "U20b allocation failure is logged as FAILED with unchanged figures; repeated init with an engine logs nothing";
  g_lines.clear();
  g_failNothrowNew = true;
  rebootRaceService();
  g_failNothrowNew = false;
  CHECK(g_engine == nullptr && g_lines.size() == 2, "%zu lines", g_lines.size());
  if (g_lines.size() == 2) {
    HeapLine a = parseHeapLine(g_lines[0]), b = parseHeapLine(g_lines[1]);
    CHECK(a.ok && b.ok && b.event == "engine-alloc-FAILED size=" + std::to_string(sz) && b.free == a.free &&
              b.largest == a.largest && b.minFree == a.minFree,
          "'%s' / '%s'", g_lines[0].c_str(), g_lines[1].c_str());
  }
  rebootRaceService();
  CHECK(g_engine != nullptr, "engine after retry");
  g_lines.clear();
  for (int i = 0; i < 3; i++) raceServiceInit();
  CHECK(g_lines.empty(), "repeated init logged %zu line(s)", g_lines.size());

  g_test = "U20c periodic readings: at most one per 60 s however many loops and packets; none per packet";
  g_heapModel = false;
  memberOf(1);
  CHECK(peer(0)->eng.startRound(), "peer starts a round");
  g_lines.clear();
  int loops0 = 0;
  uint32_t t0 = T::now;
  for (int i = 0; i < 200; i++) {  // a burst of inbound room states with no time passing
    for (auto& kv : Fx::retained) Fx::deliverToDevice(kv.second);
  }
  CHECK(g_lines.empty(), "%zu line(s) during a packet burst", g_lines.size());
  while (T::now - t0 < 600000) { T::now += 95; loopOnce(); loops0++; }
  size_t periodic = countEvent("periodic");
  CHECK(periodic >= 9 && periodic <= 10 && periodic == g_lines.size(), "%zu periodic of %zu lines over 600 s and %d loops",
        periodic, g_lines.size(), loops0);
  for (size_t i = 1; i < g_lines.size(); i++) {
    HeapLine p = parseHeapLine(g_lines[i - 1]), q = parseHeapLine(g_lines[i]);
    CHECK(p.ok && q.ok && q.uptime - p.uptime >= 60, "gap %lu s", q.uptime - p.uptime);
  }

  g_test = "U20d Room entry reading, rate-limited to one per 5 s; every line well-formed";
  backP(); tick(2);
  T::now += 6000;
  g_lines.clear();
  Menu::pushScreen(screenRaceRoom); tick(2);
  CHECK(countEvent("room") == 1, "%zu room line(s) on entry", countEvent("room"));
  backP(); tick(2);
  Menu::pushScreen(screenRaceRoom); tick(2);
  CHECK(countEvent("room") == 1, "a second Room entry within 5 s logged");
  backP(); tick(2);
  T::now += 5000;
  Menu::pushScreen(screenRaceRoom); tick(2);
  CHECK(countEvent("room") == 2, "%zu room line(s) after 5 s", countEvent("room"));
  for (auto& l : g_lines) CHECK(parseHeapLine(l).ok, "malformed line '%s'", l.c_str());
  backP(); tick(2);
  g_hostSerialSink = nullptr;
}

// Hardware, both devices on b573ec7: "[PERF][MQTT] publish group=... qos=1
// retained=1 bytes=130 1506 ms result=0 lastError=-9" about every 60 s --
// the coordinator's retained room state (78 fixed + 23 per member bytes:
// a two-member room is 124, plus the 6-byte header) on its 60 s heartbeat,
// waiting for the PUBACK on the main loop. Now every Race publish goes to
// the MQTT worker (publishBinaryAsync), in order.
static void heartbeatOffLoop() {
  g_test = "RH1 the coordinator's 60 s heartbeat: a retained QoS1 130-byte state for a two-member room, queued to the MQTT worker -- never a publishBinary() on the main loop";
  ownerLobby(1);
  T::pubs.clear();
  T::asyncPublish = true;
  std::vector<T::AsyncPub> started;
  uint32_t end = T::now + 125000;
  while (static_cast<int32_t>(T::now - end) < 0) {
    T::now += 95; loopOnce();
    while (!T::asyncPending.empty()) { started.push_back(T::asyncPending.front()); T::completeAsync(true); }
  }
  std::string self = std::string("r2/") + Identity::deviceId();
  int heartbeats = 0, other = 0;
  for (auto& p : started) {
    if (p.topic == self && p.retained && p.qos == 1 && p.data.size() == 130) heartbeats++;
    else other++;
  }
  int syncState = 0;
  for (auto& p : T::pubs) syncState += p.topic.rfind("r2/", 0) == 0 ? 1 : 0;
  CHECK(heartbeats >= 2 && heartbeats <= 3 && syncState == 0,
        "heartbeats over 125 s: %d (want 2), other async %d, synchronous state publishes %d", heartbeats, other, syncState);
  g_test = "RH2 a heartbeat that cannot be queued (connection busy) is simply skipped: the room stays intact, the next one goes out";
  T::asyncChainCap = 0;  // nothing can be queued
  settleMs(61000);
  T::asyncChainCap = 4;
  started.clear();
  end = T::now + 61000;
  while (static_cast<int32_t>(T::now - end) < 0) {
    T::now += 95; loopOnce();
    while (!T::asyncPending.empty()) { started.push_back(T::asyncPending.front()); T::completeAsync(true); }
  }
  heartbeats = 0;
  for (auto& p : started) heartbeats += (p.topic == self && p.retained) ? 1 : 0;
  CHECK(heartbeats >= 1 && g_engine->isCoordinator() && devRoom() && RaceProtocol::activeCount(*devRoom()) == 2,
        "after a refused heartbeat: %d sent, coordinator %d", heartbeats, g_engine->isCoordinator());
  T::asyncPublish = false;
}


// Gate 3: Race Room voice end to end on race.cpp's side (the radio transport
// side -- framing, topic, the receiver's dispatch by scope -- is radio_test
// RA1-RA3). Before this, race_stubs swallowed both directions untested.
static void roomVoice() {
  g_test = "RV1 Room PTT: each mic frame goes to publishAudioPacket(group, radio/audio/broadcast, AUDIO_RACE_ROOM, room key, seq++); a frame the transport skips (congestion) is not retried and the sequence moves on (no backlog after recovery); the release stops capture";
  ownerLobby(1);
  g_roomAudioPubs.clear();
  g_roomAudioAccept = true;
  press(InputEventType::DOT_PRESS_START, T::now); tick();
  bool capturing = g_roomPttActive && g_roomCapture != nullptr;
  int16_t frame[RadioAudio::kFrameSamples] = {0};
  for (int i = 0; i < 3; i++) if (g_roomCapture) g_roomCapture(frame, RadioAudio::kFrameSamples);
  g_roomAudioAccept = false;  // congested: three frames skipped by the transport
  for (int i = 0; i < 3; i++) if (g_roomCapture) g_roomCapture(frame, RadioAudio::kFrameSamples);
  g_roomAudioAccept = true;
  for (int i = 0; i < 2; i++) if (g_roomCapture) g_roomCapture(frame, RadioAudio::kFrameSamples);
  char key[kIdLen];
  bool haveKey = roomVoiceKey(key, sizeof(key));
  bool framing = g_roomAudioPubs.size() == 8;
  for (size_t i = 0; framing && i < g_roomAudioPubs.size(); i++) {
    const RoomAudioPub& p = g_roomAudioPubs[i];
    framing = p.group == "GROUP1" && p.topic == "radio/audio/broadcast" && p.scope == RadioTransport::AUDIO_RACE_ROOM &&
              p.key == key && p.seq == i && p.samples == RadioAudio::kFrameSamples;
  }
  press(InputEventType::DOT_RELEASE, T::now); tick();
  CHECK(capturing && haveKey && framing && !g_roomPttActive && g_roomCapture == nullptr,
        "capturing %d; key %d; 8 frames, topic/scope/key/seq 0..7 (one attempt each, none resent) %d (%zu); stopped %d", capturing,
        haveKey, framing, g_roomAudioPubs.size(), !g_roomPttActive && g_roomCapture == nullptr);

  g_test = "RV2 Room voice received: played only on the Room screen and only for this room's key (another room's or no room: silent)";
  int16_t pcm[RadioAudio::kFrameSamples] = {0};
  int before = g_roomFramesPlayed;
  int begins0 = g_roomPlaybackBegins, cancels0 = g_roomPlaybackCancels, drains0 = g_roomPlaybackDrains;
  bool registered = g_roomAudioHandler != nullptr;
  if (registered) g_roomAudioHandler("GROUP1", kPeerIds[0], key, 1, pcm, RadioAudio::kFrameSamples);
  int played = g_roomFramesPlayed - before;
  if (registered) g_roomAudioHandler("GROUP1", kPeerIds[0], "OTHERROOM0000000", 2, pcm, RadioAudio::kFrameSamples);
  int otherRoom = g_roomFramesPlayed - before - played;
  backP(); tick(2);  // leave the Room screen (Back: navigation only)
  int beforeOff = g_roomFramesPlayed;
  if (registered) g_roomAudioHandler("GROUP1", kPeerIds[0], key, 3, pcm, RadioAudio::kFrameSamples);
  CHECK(registered && played == 1 && otherRoom == 0 && g_roomFramesPlayed == beforeOff && top() != screenRaceRoom,
        "handler registered %d; this room played %d (want 1); other room %d (want 0); off-screen %d (want 0); left the Room %d",
        registered, played, otherRoom, g_roomFramesPlayed - beforeOff, top() != screenRaceRoom);

  g_test = "RV2b Room playback session: opened at this room's first frame (race-room source), cancelled ('room-leave') when the Room screen is left; frames after leaving open nothing";
  bool roomSession = g_roomPlaybackBegins - begins0 == 1 && (g_roomLastPlayToken & 3) == 3;
  bool leaveCancels = g_roomPlaybackCancels - cancels0 == 1 && g_roomPlaybackLastReason == "room-leave" &&
                      g_roomLastEndedToken == g_roomLastPlayToken && g_roomPlaybackDrains == drains0;
  CHECK(roomSession && leaveCancels, "one race-room session %d (begins %d); leave cancels it %d (cancels %d, reason %s)",
        roomSession, g_roomPlaybackBegins - begins0, leaveCancels, g_roomPlaybackCancels - cancels0,
        g_roomPlaybackLastReason.c_str());

  g_test = "RV2c a frame for the shown room while the open playback session belongs to the previously shown room: that session is cancelled ('room-switch') and a new one opened for this room";
  ownerLobby(1);
  char key2[kIdLen];
  bool haveKey2 = roomVoiceKey(key2, sizeof(key2)) && top() == screenRaceRoom;
  if (registered && haveKey2) g_roomAudioHandler("GROUP1", kPeerIds[0], key2, 1, pcm, RadioAudio::kFrameSamples);
  uint32_t firstTok = g_roomLastPlayToken;
  strcpy(g_roomPlaybackKey, "PREVIOUSROOM0000");  // the session was opened while another room was shown
  int c0 = g_roomPlaybackCancels, b0 = g_roomPlaybackBegins;
  if (registered && haveKey2) g_roomAudioHandler("GROUP1", kPeerIds[0], key2, 2, pcm, RadioAudio::kFrameSamples);
  bool switched = g_roomPlaybackCancels - c0 == 1 && g_roomPlaybackLastReason == "room-switch" &&
                  g_roomLastEndedToken == firstTok && g_roomPlaybackBegins - b0 == 1 && g_roomLastPlayToken > firstTok;
  CHECK(haveKey2 && switched, "on the Room %d; switch cancels the old session and opens a new one %d (reason %s)", haveKey2,
        switched, g_roomPlaybackLastReason.c_str());
  backP(); tick(2);

  g_test = "RV3 PTT sleep safety: Room PTT marks the voice session live (setRadioAudioActive(true), which holds deep sleep off) only while transmitting; the release, Back out of the Room and a room that stops being shown all end it";
  ownerLobby(1);
  press(InputEventType::DOT_PRESS_START, T::now); tick();
  bool liveOnPress = g_roomRadioAudioActive && g_roomPttActive;
  T::now += 10 * 60000; tick();  // held 10 minutes: still live (no maximum duration)
  bool liveHeld = g_roomRadioAudioActive && g_roomPttActive;
  press(InputEventType::DOT_RELEASE, T::now); tick();
  bool endedOnRelease = !g_roomRadioAudioActive && !g_roomPttActive;
  press(InputEventType::DOT_PRESS_START, T::now); tick();
  bool liveAgain = g_roomRadioAudioActive;
  backP(); tick(2);  // Back out of the Room while transmitting
  bool endedOnBack = !g_roomRadioAudioActive && !g_roomPttActive && top() != screenRaceRoom;
  for (int i = 0; i < 10; i++) {  // rapid cycles
    ownerLobby(1);
    press(InputEventType::DOT_PRESS_START, T::now); tick();
    press(InputEventType::DOT_RELEASE, T::now); tick();
  }
  bool rapidClean = !g_roomRadioAudioActive;
  CHECK(liveOnPress && liveHeld && endedOnRelease && liveAgain && endedOnBack && rapidClean,
        "live on press %d, after 10 min held %d; ended on release %d; ended on Back %d; clean after rapid cycles %d", liveOnPress,
        liveHeld, endedOnRelease, endedOnBack, rapidClean);

}

int main() {
  setvbuf(stdout, nullptr, _IOLBF, 0);  // FAIL lines survive a later crash
  Identity::init();  // the actual identity.cpp: device id from the (fake) MAC
  T_initServices();
  r1();
  r2();
  r3_r5();
  sizes();
  review();
  allocation();
  historyBinding();
  scorePlacement();
  heapDiagnostics();
  heartbeatOffLoop();
  roomVoice();
  printf("%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
