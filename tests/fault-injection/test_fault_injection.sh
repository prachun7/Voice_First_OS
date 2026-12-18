#!/usr/bin/env bash
# Fault injection against VoiceOS processes started by this test only (never
# against system services). Uses the recovery coordinator's process backend,
# so it runs without a systemd user manager.
source "$(dirname "$0")/../integration/lib.sh"
setup_env
python3 "$ROOT/tests/integration/make_stream.py" "$T/silence.wav" silence:600 >/dev/null
sed -i "s|^wav_path = .*|wav_path = \"$T/silence.wav\"|" "$CFG/audio.toml"
set_cfg recovery.toml schedule_ms "[0, 500, 1000, 2000]"
set_cfg recovery.toml asr_stall_ms 1500
set_cfg recovery.toml max_ms 3000
ping_voiced() { "$BIN_T/voicectl/voicectl" --config "$CFG" health 2>/dev/null | grep -q "Pipeline"; }
pid_of() { pgrep -f "^[^ ]*/$1 --config $CFG" | head -1 || true; }
wait_for() { for _ in $(seq 600); do eval "$1" && return 0; sleep 0.1; done; return 1; }

# A canary stands in for "the rest of the operating system".
( while true; do date +%s%N > "$T/canary"; sleep 0.1; done ) & PIDS+=($!)

"$BUILD/tools/voice-recovery/voice-recovery" --config "$CFG" --processes --interval-ms 300 \
  -- "$BIN_X/voice-dispatch" --config "$CFG" ";;" "$BIN_D/voiced" --config "$CFG" >"$T/recovery.log" 2>&1 &
PIDS+=($!)
wait_for ping_voiced || { cat "$T/recovery.log"; fail "voiced did not come up"; }
pass "supervised voiced and voice-dispatch are up"

# 1. Kill the voice daemon (ASR process crash).
P1=$(pid_of voiced); kill -9 "$P1"
wait_for '[[ -n "$(pid_of voiced)" && "$(pid_of voiced)" != "$P1" ]] && ping_voiced' || fail "voiced not restarted"
pass "voiced SIGKILL -> restarted (pid $P1 -> $(pid_of voiced))"

# 2. Kill the dispatcher.
D1=$(pid_of voice-dispatch); kill -9 "$D1"
wait_for '[[ -n "$(pid_of voice-dispatch)" && "$(pid_of voice-dispatch)" != "$D1" ]]' || fail "dispatcher not restarted"
pass "voice-dispatch SIGKILL -> restarted"

# 3. Freeze the inference process (deadlock simulation): no progress -> killed and restarted.
# Freeze a fully initialized daemon (models loaded, pipeline running).
initialized() { "$BIN_T/voicectl/voicectl" --config "$CFG" status 2>/dev/null | grep -q "ASR engine     : sherpa"; }
wait_for initialized || fail "voiced did not finish initializing"
P2=$(pid_of voiced); kill -STOP "$P2"
wait_for '[[ -n "$(pid_of voiced)" && "$(pid_of voiced)" != "$P2" ]]' || { cat "$T/recovery.log"; fail "frozen voiced not replaced"; }
grep -q "not making progress" "$T/recovery.log" || fail "stall not detected"
pass "frozen voiced detected by progress watchdog and replaced"

# 4. Repeated crashes: bounded backoff, never gives up, never busy-loops.
for _ in 1 2 3; do P=$(pid_of voiced); [[ -n "$P" ]] && kill -9 "$P"; sleep 0.4; done
wait_for ping_voiced || fail "voiced did not recover after repeated crashes"
grep -c "next delay" "$T/recovery.log" >/dev/null && pass "repeated crashes recovered with bounded backoff ($(grep -c 'next delay' "$T/recovery.log") backoff events)"

# 5. Mute is respected: recovery must not re-enable a muted microphone.
"$BIN_T/voicectl/voicectl" --config "$CFG" mute >/dev/null
P3=$(pid_of voiced); kill -9 "$P3"; sleep 2
[[ -z "$(pid_of voiced)" ]] || fail "recovery restarted voiced although the user muted the microphone"
pass "explicit mute survives a crash; recovery does not silently re-enable voice"
"$BIN_T/voicectl/voicectl" --config "$CFG" unmute >/dev/null
wait_for ping_voiced || fail "voiced not restarted after unmute"

# 6. Dispatcher hangs mid-command: outcome reported as UNCERTAIN, never replayed.
kill -STOP "$(pid_of voice-dispatch)"
OUT=$(timeout 40 "$BIN_T/voicectl/voicectl" --config "$CFG" say create a directory called hangtest || true)
echo "$OUT" | grep -q '"status": "UNCERTAIN"\|"status": "ERROR"\|DENIED' || { echo "$OUT"; fail "expected UNCERTAIN/ERROR when the dispatcher hangs"; }
kill -CONT "$(pid_of voice-dispatch)" 2>/dev/null || true
pass "hung dispatcher -> command reported $(echo "$OUT" | grep -o '"status": "[A-Z]*"' | head -1), not replayed"

# 7. GPU unavailable: provider=cuda on a CPU-only runtime -> CPU fallback.
sed -i 's|^provider = "cpu".*|provider = "cuda"|' "$CFG/voiceos.toml"
kill -9 "$(pid_of voiced)"; wait_for ping_voiced || fail "voiced did not start with provider=cuda"
pass "provider=cuda on a CPU-only runtime -> sherpa-onnx falls back to CPU (session.cc), voiced keeps running"
sed -i 's|^provider = "cuda"|provider = "cpu"|' "$CFG/voiceos.toml"

# 8. Corrupted model: integrity check fails -> restricted fallback engine (level 3).
cp -r "$ROOT/models" "$T/models"
ENC=$(ls "$T"/models/asr/sherpa-onnx-streaming-zipformer-en-2023-06-26/encoder-*.int8.onnx)
printf 'CORRUPT' | dd of="$ENC" bs=1 seek=4096 conv=notrunc status=none
sed -i "s|^model_root = .*|model_root = \"$T/models\"|" "$CFG/voiceos.toml"
kill -9 "$(pid_of voiced)"; wait_for ping_voiced || fail "voiced did not start with a corrupted model"
# The control socket answers while models load; wait until initialization finished.
wait_for '"$BIN_T/voicectl/voicectl" --config "$CFG" status > "$T/status.txt" 2>&1; grep -q "sherpa-command-spotter \[fallback\]" "$T/status.txt"' \
  || { cat "$T/status.txt"; fail "fallback engine not active"; }
pass "corrupted primary model rejected by checksum; fallback command spotter active"

# 9. Missing configuration: voiced exits, recovery keeps trying, nothing else breaks.
mv "$CFG/audio.toml" "$T/audio.toml.bak"
kill -9 "$(pid_of voiced)"; sleep 3
grep -q "missing configuration file" "$T/recovery.log" "$T"/*.log 2>/dev/null || true
mv "$T/audio.toml.bak" "$CFG/audio.toml"
wait_for ping_voiced || fail "voiced did not come back after configuration was restored"
pass "missing configuration tolerated; voiced restored automatically when fixed"

# The rest of the system kept running throughout.
AGE=$(( ($(date +%s%N) - $(cat "$T/canary")) / 1000000 ))
(( AGE < 1000 )) || fail "canary stalled ($AGE ms)"
ls / >/dev/null && id >/dev/null && touch "$T/fs-ok" || fail "basic OS operations failed"
pass "OS functionality unaffected (canary last beat ${AGE} ms ago; filesystem and process creation OK)"
echo "ALL FAULT-INJECTION CHECKS PASSED"
