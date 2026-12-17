#!/bin/bash
# Race R3-R5 (room protocol, design revision 8) host-test bundle, with the
# R1/R2, history-browsing, Solo and Friend regressions, and the unread
# marking and badge suites (hardware finding 3 on 30ed514; findings 1-3 on
# 23293c5), one of them against the ACTUAL message store on a host directory.
# HOST ONLY -- not firmware, ESP32 timing/memory, flash/NVS hardware, broker
# or multi-device radio validation.
# Usage: ./run_all.sh from this directory (REPO defaults to the repository root).
# SKIP_MUTATIONS=1 skips step 7 (all the mutation scripts); SOAK_SEEDS=n widens the randomized soak (default 20).
#
# Any compiler failure, test failure (non-zero exit) or unexplained mutation
# survivor fails this script: every compile and run is checked explicitly.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd); REPO=${REPO:-$(cd "$H/../.." && pwd)}; export REPO
BASE=73884d9c56ab0387e3d52ff00bead8d813a4084d
CXX=${CXX:-g++}; R=$REPO/src/core
SAN="-g -fsanitize=address,undefined"
FCOMMON="$R/number_guessing.cpp $R/packet_codec.cpp $R/morse.cpp $R/enigma_crypto.cpp $R/enigma_keys.cpp $R/crc32.cpp $R/presence.cpp $R/text_message.cpp $R/enigma.cpp"
# Race UI suites: actual identity.cpp (its counter in Storage::core(), fault-injectable) instead of the Identity stub
# notify_test includes notifications.cpp and text_message.cpp itself
FNOTE="$R/number_guessing.cpp $R/packet_codec.cpp $R/morse.cpp $R/enigma_crypto.cpp $R/enigma_keys.cpp $R/crc32.cpp $R/presence.cpp $R/enigma.cpp"
UI="$H/stubs.cpp $H/race_stubs.cpp $R/identity.cpp $R/number_guessing.cpp $R/packet_codec.cpp $R/presence.cpp $R/race_protocol.cpp $R/crc32.cpp"
UIFLAGS="-DREAL_IDENTITY -I $H -I $H/fake_sys -I $H/fake -I $REPO/src"
OUT=$H/out; rm -rf "$OUT"; mkdir -p "$OUT/base/core"
CHANGED="race.cpp race_protocol.cpp identity.cpp storage_init.cpp mqtt_manager.cpp notifications.cpp text_message.cpp enigma.cpp presence.cpp"
FAILED=0
fail() { echo "!! FAILED: $*"; FAILED=1; }
for f in race.cpp identity.cpp identity.h storage_init.cpp storage_init.h mqtt_manager.cpp mqtt_manager.h packet_codec.h notifications.cpp notifications.h text_message.cpp enigma.cpp presence.cpp presence.h radio_audio.h; do
  git -C "$REPO" show $BASE:src/core/$f > "$OUT/base/core/$f"; done
echo "== toolchain: $($CXX --version | head -1)"
echo "== repo HEAD: $(git -C "$REPO" rev-parse HEAD)  (working tree: $(git -C "$REPO" status --porcelain | tr '\n' ' '))"

# build NAME SOURCES... : compiles (fails the script on a compiler error); warnings kept in NAME.warnings.txt
build() {
  local name=$1; shift
  if ! $CXX "$@" -o "$OUT/$name" 2> "$OUT/$name.warnings.txt"; then
    fail "compile $name"; sed 's/^/   /' "$OUT/$name.warnings.txt" | head -30; return 1
  fi
}
# run NAME : runs the test binary; its exit status decides (output in NAME.txt, summary lines shown)
run() {
  local name=$1 st=0
  "$OUT/$name" > "$OUT/$name.txt" 2>&1 || st=$?
  grep -E "FAIL|passed|audited|wire:|handed out|runtime error|ERROR" "$OUT/$name.txt" | sed 's/^/   /' || true  # display filter only
  [ $st -eq 0 ] || fail "$name exited with status $st"
}

echo "== 1. Room protocol E1-E27 + review findings F1-F3: ACTUAL race_protocol.cpp + crc32.cpp, several engines, broker + NVS + identity-counter fault models, ASan+UBSan"
build pt -std=gnu++17 $SAN -Wall -Wextra -I "$REPO/src" "$H/proto_test.cpp" "$R/race_protocol.cpp" "$R/crc32.cpp" && run pt

echo "== 1b. Race sequence numbers: ACTUAL identity.cpp near UINT32_MAX, interleaved with nextId(), exhaustion, reboots, write/read failures"
build idt -std=gnu++17 $SAN -Wall -Wextra -I "$H/fake_sys" -I "$H/fake" -I "$REPO/src" "$H/identity_test.cpp" "$R/identity.cpp" && run idt

echo "== 2. Room UI (R1, R2, R3-R5, review U15-U17): ACTUAL menu.cpp + race.cpp + race_protocol.cpp + identity.cpp; peers are ACTUAL engines"
build room -std=gnu++17 $SAN -Wall -Wextra $UIFLAGS "$H/room_test.cpp" $UI && run room

echo "== 3. Race Guess history browsing (RB1-RB12, ported to the room protocol): same sources"
build rt -std=gnu++17 $SAN -Wall -Wextra $UIFLAGS "$H/race_test.cpp" $UI && run rt

echo "== 4. Solo and Friend regressions (unchanged tests): ACTUAL menu, number_guessing(_friend), presence, text_message, enigma"
build st -std=gnu++17 $SAN -Wall -Wextra -I "$H" -I "$H/fake" -I "$REPO/src" "$H/solo_test.cpp" "$H/stubs.cpp" "$R/packet_codec.cpp" && run st
build ft -std=gnu++17 $SAN -Wall -Wextra -I "$H" -I "$H/fake" -I "$REPO/src" "$H/friend_test.cpp" "$H/stubs.cpp" $FCOMMON && run ft
echo "== 4b. Unread marking and badges (hardware finding 3): ACTUAL menu, notifications, text_message, enigma"
build nt -std=gnu++17 $SAN -Wall -Wextra -DREAL_NOTIFICATIONS -I "$H" -I "$H/fake" -I "$REPO/src" "$H/notify_test.cpp" "$H/stubs.cpp" $FNOTE && run nt
echo "== 4c. Unread marking against the REAL message store (findings 1 and 3 on 23293c5): ACTUAL storage_messages.cpp on a host directory (fake_fs/), notifications, text_message, enigma, menu"
FSROOT=$(mktemp -d)
build stt -std=gnu++17 $SAN -Wall -Wextra -DREAL_NOTIFICATIONS -DREAL_MESSAGE_STORE -I "$H/fake_fs" -I "$H" -I "$H/fake" -I "$REPO/src" "$H/storage_test.cpp" "$H/stubs.cpp" $FNOTE "$R/storage_messages.cpp" "$H/fake_fs/LittleFS.cpp" && {
  st=0; "$OUT/stt" "$FSROOT/t" > "$OUT/stt.txt" 2>&1 || st=$?
  grep -E "FAIL|passed" "$OUT/stt.txt" | sed 's/^/   /' || true
  [ $st -eq 0 ] || fail "stt exited with status $st"; }
echo "== 4d. MQTT connection worker (mqtt_manager.cpp: setup/cleanup off the main loop, ownership hand-over, lifecycle): ACTUAL mqtt_manager.cpp + crc32.cpp + packet_codec.cpp against a scripted broker (fake_net/)"
MQ="-I $H/fake_net -I $H/fake -I $REPO/src $H/mqtt_test.cpp $R/crc32.cpp $R/packet_codec.cpp -lpthread"
build mqm -std=gnu++17 $SAN -Wall -Wextra $MQ && {
  st=0; "$OUT/mqm" manual > "$OUT/mqm.txt" 2>&1 || st=$?
  grep -E "FAIL|passed|MEASURE|runtime error|ERROR" "$OUT/mqm.txt" | sed 's/^/   manual (ASan+UBSan): /' || true
  [ $st -eq 0 ] || fail "mqtt_test manual exited with status $st"; }
build mqt -std=gnu++17 $SAN -Wall -Wextra $MQ && {
  st=0; "$OUT/mqt" threads 300 > "$OUT/mqt.txt" 2>&1 || st=$?
  grep -E "FAIL|passed|MEASURE|runtime error|ERROR" "$OUT/mqt.txt" | sed 's/^/   threads (ASan+UBSan): /' || true
  [ $st -eq 0 ] || fail "mqtt_test threads exited with status $st"; }
build mqtsan -std=gnu++17 -g -O1 -fsanitize=thread -Wall -Wextra $MQ && {
  st=0; "$OUT/mqtsan" threads 300 > "$OUT/mqtsan.txt" 2>&1 || st=$?
  grep -E "FAIL|passed|WARNING: ThreadSanitizer" "$OUT/mqtsan.txt" | sort | uniq -c | sed 's/^/   threads (TSan): /' || true
  [ $st -eq 0 ] || fail "mqtt_test threads under TSan exited with status $st"; }
echo "== 4e. Private radio PTT and radio MQTT paths (hardware: 'Claiming...' back to 'Ready' while held; QoS0 audio 288 ms; Gate 1: CLAIM queued behind worker publishes vs the claim window; Gate 3: framing/dispatch of the three audio paths): ACTUAL radio.cpp + radio_transport.cpp + menu.cpp; the peer and the MQTT worker chain modeled"
build radt -std=gnu++17 $SAN -Wall -Wextra -I "$H" -I "$H/fake_sleep" -I "$H/fake_radio" -I "$H/fake" -I "$REPO/src" "$H/radio_test.cpp" "$H/stubs.cpp" "$R/packet_codec.cpp" "$R/presence.cpp" "$R/crc32.cpp" "$R/morse.cpp" && run radt
echo "== 4f. Enigma message display (zero key: readable, no padlock, no key editor/Reveal (Gate 6); rotor/plugboard ciphertext and lock workflow untouched, XQ/XX collisions, real decode round trips): ACTUAL enigma.cpp + enigma_crypto.cpp + enigma_keys.cpp"
build ent -std=gnu++17 $SAN -Wall -Wextra -DREAL_NOTIFICATIONS -I "$H" -I "$H/fake" -I "$REPO/src" "$H/enigma_test.cpp" "$H/stubs.cpp" "$R/menu.cpp" "$R/notifications.cpp" "$R/text_message.cpp" "$R/number_guessing.cpp" "$R/packet_codec.cpp" "$R/morse.cpp" "$R/enigma_crypto.cpp" "$R/enigma_keys.cpp" "$R/crc32.cpp" "$R/presence.cpp" && run ent
echo "== 4g. Single-owner I2S TX audio engine (sound_i2s.cpp: one task owns I2S_NUM_1; wake-ups, arbitration, DMA silence, partial/zero writes, stalls, queue saturation, init failures): ACTUAL sound_i2s.cpp + sound_facade.cpp + radio_audio.cpp against a model of the IDF 4.4 legacy TX driver (fake_audio/)"
AU="-I $H/fake_audio -I $REPO/src $H/audio_test.cpp $R/sound_facade.cpp $R/radio_audio.cpp -lpthread"
build audio -std=gnu++17 $SAN -Wall -Wextra $AU && {
  for mode in manual initfail=queue initfail=install initfail=pin initfail=zero initfail=task "threads 3000"; do
    st=0; "$OUT/audio" $mode > "$OUT/audio.${mode%% *}.txt" 2>&1 || st=$?
    grep -E "FAIL|passed|MEASURE|runtime error|ERROR" "$OUT/audio.${mode%% *}.txt" | sed "s/^/   $mode (ASan+UBSan): /" || true
    [ $st -eq 0 ] || fail "audio_test $mode exited with status $st"
  done; }
build audiotsan -std=gnu++17 -g -O1 -fsanitize=thread -Wall -Wextra $AU && {
  st=0; "$OUT/audiotsan" threads 3000 > "$OUT/audiotsan.txt" 2>&1 || st=$?
  grep -E "FAIL|passed|WARNING: ThreadSanitizer" "$OUT/audiotsan.txt" | sort | uniq -c | sed 's/^/   threads (TSan): /' || true
  [ $st -eq 0 ] || fail "audio_test threads under TSan exited with status $st"; }
echo "== 4h. Audio engine hand-back around OTA TLS (heap S4): ACTUAL ota_manager.cpp -- background check (never TLS with audio held; defer/skip after 60 s), manual check, install + heap guard, maintenance -- against a recording SoundI2s/OtaHttps fake (fake_ota/)"
build ota -std=gnu++17 $SAN -Wall -Wextra -I "$H/fake_ota" -I "$H/fake" -I "$REPO/src" "$H/ota_test.cpp" && run ota
# Static audit: the speaker port is written/controlled only by sound_i2s.cpp.
TX=$(grep -rnE 'i2s_(write|write_expand|zero_dma_buffer|driver_install|driver_uninstall|set_pin|start|stop|set_clk|set_sample_rates)[[:space:]]*\([[:space:]]*I2S_NUM_1' "$REPO/src" | grep -v '^[^:]*sound_i2s\.cpp:' || true)
if [ -n "$TX" ]; then fail "I2S_NUM_1 used outside sound_i2s.cpp"; echo "$TX" | sed 's/^/   /'; else echo "   single TX owner: no I2S_NUM_1 driver call outside sound_i2s.cpp"; fi
W=$(cat "$OUT"/*.warnings.txt | grep -E '(race|race_protocol|identity|number_guessing|number_guessing_friend)\.(cpp|h):[0-9]+:[0-9]+: warning' | sed 's|.*/src/core/||' | sort -u | tr '\n' ' ' || true)
echo "   warnings in changed/related files (all builds): ${W:-none}"

echo "== 5. C++11 / C++17 compile (-fsyntax-only -Wall -Wextra; host fakes incl. fake_sys/) of every changed production file, baseline vs candidate"
echo "   (a compiler error fails the script; warnings are counted and listed)"
for std in gnu++11 gnu++17; do
  for tree in base cand; do
    n=0
    for f in $CHANGED; do
      if [ $tree = base ]; then [ $f = race_protocol.cpp ] && continue; I="-I $OUT/base"; P="$OUT/base/core"; else I=""; P="$R"; fi
      log="$OUT/syntax_${std}_${tree}_${f}.txt"
      NET=""; [ $f = mqtt_manager.cpp ] && NET="-I $H/fake_net"  # FreeRTOS/lwIP/MQTT surface for the worker
      if ! $CXX -std=$std -fsyntax-only -Wall -Wextra $NET -I "$H/fake_sys" -I "$H/fake" $I -I "$REPO/src" "$P/$f" > "$log" 2>&1; then
        fail "syntax $std $tree $f"; sed 's/^/   /' "$log" | head -10
      fi
      c=$(grep -cE '(race|race_protocol|identity|storage_init|mqtt_manager|notifications|text_message|enigma)\.(cpp|h):[0-9]+:[0-9]+: warning' "$log" || true)
      [ "$c" -gt 0 ] && sed 's/^/   /' "$log" | grep warning | head -5
      n=$((n + c))
    done
    echo "   $std $tree: compiled, $n warnings"
  done
done

echo "== 5b. C++11 / C++17 compile of the other files this round changes (candidate only; no baseline copy in this bundle)"
for std in gnu++11 gnu++17; do
  n=0
  for f in radio_transport.cpp radio.cpp storage_messages.cpp outbox.cpp sleep.cpp sound_facade.cpp; do
    log="$OUT/syntax5b_${std}_${f}.txt"
    INC="-I $H/fake_radio -I $H/fake_sys"; case $f in storage_messages.cpp|outbox.cpp) INC="-I $H/fake_fs -I $H";; sleep.cpp) INC="-I $H/fake_sleep";; esac
    if ! $CXX -std=$std -fsyntax-only -Wall -Wextra $INC -I "$H/fake" -I "$REPO/src" "$R/$f" > "$log" 2>&1; then
      fail "syntax $std $f"; sed 's/^/   /' "$log" | head -10
    fi
    c=$(grep -cE "$f:[0-9]+:[0-9]+: warning" "$log" || true)
    [ "$c" -gt 0 ] && sed 's/^/   /' "$log" | grep warning | head -5
    n=$((n + c))
  done
  echo "   $std: compiled, $n warnings"
done

echo "== 5c. C++11 / C++17 compile of the audio engine files (host fakes: fake_audio/)"
for std in gnu++11 gnu++17; do
  n=0
  for f in sound_i2s.cpp radio_audio.cpp; do
    log="$OUT/syntax5c_${std}_${f}.txt"
    if ! $CXX -std=$std -fsyntax-only -Wall -Wextra -I "$H/fake_audio" -I "$REPO/src" "$R/$f" > "$log" 2>&1; then
      fail "syntax $std $f"; sed 's/^/   /' "$log" | head -10
    fi
    c=$(grep -cE "$f:[0-9]+:[0-9]+: warning" "$log" || true)
    [ "$c" -gt 0 ] && sed 's/^/   /' "$log" | grep warning | head -5
    n=$((n + c))
  done
  echo "   $std: compiled, $n warnings"
done

echo "== 5d. C++17 compile of ota_manager.cpp (host fakes: fake_ota/)"
log="$OUT/syntax5d_ota_manager.txt"
if ! $CXX -std=gnu++17 -fsyntax-only -Wall -Wextra -I "$H/fake_ota" -I "$H/fake" -I "$REPO/src" "$REPO/src/ota/ota_manager.cpp" > "$log" 2>&1; then
  fail "syntax ota_manager.cpp"; sed 's/^/   /' "$log" | head -10
fi
c=$(grep -cE "ota_manager.cpp:[0-9]+:[0-9]+: warning" "$log" || true)
echo "   gnu++17: compiled, $c warnings"

echo "== 6. Sizes: encoded by the ACTUAL codec (step 1 E16, step 2 U14) and the RAM of the engine on this host"
build sizes -std=gnu++17 -I "$REPO/src" "$H/sizes.cpp" && { "$OUT/sizes" | sed 's/^/   /' || fail "sizes"; }
echo "   (x86-64 host layout: ESP32 is 32-bit, so pointer members are half the size there; not measured on target)"
echo "== 6b. Storage work per main-loop pass, ACTUAL store, legacy histories written in the record format (measurement, not pass/fail; host time is not device time)"
build bench -std=gnu++17 -O1 -DREAL_NOTIFICATIONS -DREAL_MESSAGE_STORE -I "$H/fake_fs" -I "$H" -I "$H/fake" -I "$REPO/src" "$H/storage_bench.cpp" "$H/stubs.cpp" $FNOTE "$R/storage_messages.cpp" "$R/outbox.cpp" "$H/fake_fs/LittleFS.cpp" && {
  echo "   -- 8 conversations x 300 messages, 180 s"
  "$OUT/bench" "$FSROOT/b" 8 300 180 | sed 's/^/   /' || fail "storage bench 8x300"
  echo "   -- 400 conversations x 20 messages, 120 s"
  "$OUT/bench" "$FSROOT/c" 400 20 120 | sed 's/^/   /' || fail "storage bench 400x20"; }
rm -rf "$FSROOT"

if [ "${SKIP_MUTATIONS:-0}" = 1 ]; then
  echo "== 7. Targeted mutations: SKIPPED (SKIP_MUTATIONS=1)"
else
  echo "== 7. Targeted mutations of race.cpp, race_protocol.cpp and identity.cpp (each must be caught)"
  python3 "$H/mutate_room.py" || fail "mutations (unexplained survivor or build error)"
  echo "== 7b. Targeted mutations of notifications.cpp, text_message.cpp, enigma.cpp and storage_messages.cpp (each must be caught by notify_test or storage_test)"
  python3 "$H/mutate_notify.py" || fail "notification mutations (survivor or build error)"
  echo "== 7c. Targeted mutations of mqtt_manager.cpp's connection worker (each must be caught by mqtt_test; locking mutants under TSan)"
  python3 "$H/mutate_mqtt.py" || fail "MQTT worker mutations (survivor or build error)"
  echo "== 7d. Targeted mutations of the radio fix (radio_transport.cpp, radio.cpp: radio_test) and the Enigma zero-key display (enigma.cpp: enigma_test)"
  python3 "$H/mutate_radio.py" || fail "radio/Enigma mutations (survivor or build error)"
  echo "== 7e. Targeted mutations of the single-owner audio engine (sound_i2s.cpp, radio_audio.cpp: audio_test)"
  python3 "$H/mutate_audio.py" || fail "audio engine mutations (survivor or build error)"
  echo "== 7f. Targeted mutations of the audio hand-back around OTA TLS (ota_manager.cpp: ota_test)"
  python3 "$H/mutate_ota.py" || fail "OTA audio hand-back mutations (survivor or build error)"
fi

if [ $FAILED -ne 0 ]; then echo "== RESULT: FAILED"; exit 1; fi
echo "== RESULT: all steps passed"
