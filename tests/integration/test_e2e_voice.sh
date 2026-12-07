#!/usr/bin/env bash
# End-to-end: enrollment -> startup challenge -> voice commands -> dispatcher
# -> real syscalls -> feedback, using SYNTHETIC speech (Piper voices) as the
# deterministic audio source. Also checks: an impostor voice cannot pass the
# challenge and no command executes.
source "$(dirname "$0")/lib.sh"
setup_env
set_cfg voiceos.toml mode '"continuous"'
set_cfg voiceos.toml enrollment_utterances 5
# Synthetic-voice threshold from benchmarks/results/speaker-pilot.json (synthetic_piper EER threshold).
set_cfg voiceos.toml threshold "${E2E_THRESHOLD:-0.71}"
# Fixture voice: Piper libritts_r speaker 75 (its command recordings are recognized
# correctly by the shipped ASR configuration); impostor: speaker 100.
P="$DATA/phr-s75"; PB="$DATA/phr-s75-b"; C="$DATA/synth-libritts"; X="$DATA/confirm-s75"; I="$DATA/phr-s100"
f() { echo "$1/en_US-libritts_r-medium-s$2-v$3-c$4-clean.wav"; }
start_dispatcher

# 1. Offline enrollment (5 phrases + 1 held-out phrase, same synthetic speaker).
"$BIN_T/voicectl/voicectl" --config "$CFG" enroll \
  --wav "$(f $P 075 100 01)=the quick brown fox jumps over the lazy dog" \
  --wav "$(f $P 075 100 02)=seven green apples on the table" \
  --wav "$(f $P 075 100 03)=open the window to the morning light" \
  --wav "$(f $P 075 100 04)=my voice is my command" \
  --wav "$(f $P 075 100 05)=five red cars drive to the city" \
  --heldout "$(f $P 075 100 00)=initialize voice control" | tee "$T/enroll.log"
grep -q ENROLLED "$T/enroll.log" || fail "enrollment"
PROFILE="$XDG_STATE_HOME/voiceos/speaker/profile-$(id -u).json"
[[ "$(stat -c %a "$PROFILE")" == 600 ]] || fail "profile permissions"
grep -q '"samples"\|RIFF' "$PROFILE" && fail "profile must not contain audio"
pass "enrollment created a 0600 embeddings-only profile"

# 2. Genuine speaker: challenge, then commands (gaps leave room for half-duplex TTS gating).
# The challenge prompt is spoken first (capture is gated while it plays), so the answer comes after it.
python3 "$ROOT/tests/integration/make_stream.py" "$T/genuine.wav" silence:7 "$(f $PB 075 110 00)" silence:6 \
  "$(f $C 075 090 05)" silence:6 "$(f $C 075 090 01)" silence:6 "$(f $C 075 090 15)" silence:6 \
  "$(f $C 075 090 20)" silence:5 "$(f $X 075 100 00)" silence:6
mkdir -p "$T/tts"
"$BIN_D/voiced" --config "$CFG" --wav "$T/genuine.wav" --once --challenge-index 0 --tts-wav-dir "$T/tts" \
  > "$T/genuine.out" 2> "$T/genuine.log" || { cat "$T/genuine.log"; fail "voiced exited with error"; }
tail -1 "$T/genuine.out" > "$T/genuine.json"
grep -q "VERIFYING --ChallengePassed--> VOICE_READY" "$T/genuine.log" || { cat "$T/genuine.log"; fail "challenge not passed"; }
pass "genuine speaker passed the startup challenge"
jq_py "$T/genuine.json" "[(r.get('intent'), r.get('status')) for r in d['results']]"
[[ -d "$T/workspace/projects" ]] || fail "directory 'projects' was not created"
pass "voice command created workspace/projects via mkdirat()"
[[ "$(jq_py "$T/genuine.json" "[r['status'] for r in d['results'] if r.get('intent')=='GET_MEMORY_USAGE']")" == "['SUCCESS']" ]] || fail "memory usage"
pass "GET_MEMORY_USAGE executed"
[[ "$(jq_py "$T/genuine.json" "[r['status'] for r in d['results'] if r.get('intent')=='DELETE_FILE']")" == "['PENDING_CONFIRMATION']" ]] || fail "delete must wait for confirmation"
[[ ! -e "$T/workspace/notes" ]] || fail "notes should have been deleted after confirmation"
[[ "$(jq_py "$T/genuine.json" "[r['status'] for r in d['results'] if r.get('intent')=='CONFIRM']")" == "['SUCCESS']" ]] || fail "confirm"
pass "level-2 delete waited for a spoken confirmation, then executed"
ls "$T/tts"/*.wav >/dev/null 2>&1 && pass "spoken feedback synthesized ($(ls "$T/tts" | wc -l) utterances)"
[[ -s "$XDG_STATE_HOME/voiceos/latency.csv" ]] && pass "latency telemetry written"

# 3. Impostor: a different synthetic speaker says the correct phrase, then a command.
rm -rf "$T/workspace/projects"
# Challenge index 1 ("the quick brown fox ...") is recognized correctly for the
# impostor voice, so the rejection below is due to the speaker, not the words.
python3 "$ROOT/tests/integration/make_stream.py" "$T/impostor.wav" silence:7 "$(f $I 100 100 01)" silence:6 \
  "$(f $C 075 090 05)" silence:4
"$BIN_D/voiced" --config "$CFG" --wav "$T/impostor.wav" --once --challenge-index 1 --tts-wav-dir "$T/tts" \
  > "$T/impostor.out" 2> "$T/impostor.log" || true
grep -q "ChallengePassed" "$T/impostor.log" && { cat "$T/impostor.log"; fail "impostor passed the challenge"; }
grep -q "speaker not recognized" "$T/impostor.log" || { cat "$T/impostor.log"; fail "expected speaker rejection"; }
[[ ! -e "$T/workspace/projects" ]] || fail "impostor command executed"
pass "impostor rejected by speaker verification ($(grep -o 'score [0-9.]*' "$T/impostor.log" | head -1)); no command executed"
echo "ALL E2E CHECKS PASSED"
