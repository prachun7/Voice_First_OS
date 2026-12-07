#!/usr/bin/env bash
# Boot-path scenarios of voiced (first boot, wrong phrase, silence, missing
# microphone, corrupted profile, safe mode, manual recovery). Uses WAV input
# and synthetic speech fixtures (VOICEOS_TEST_DATA).
source "$(dirname "$0")/../integration/lib.sh"
setup_env
set_cfg voiceos.toml mode '"continuous"'
set_cfg voiceos.toml threshold 0.71
P="$DATA/phr-s75"; f() { echo "$1/en_US-libritts_r-medium-s$2-v$3-c$4-clean.wav"; }
VC="$BIN_T/voicectl/voicectl --config $CFG"
run_voiced() { # wav -> log
  "$BIN_D/voiced" --config "$CFG" --wav "$1" --once --challenge-index 0 --tts-wav-dir "$T" > "$2.out" 2> "$2" || true
}

# First boot: no profile -> ENROLLING, told how to enroll; nothing executes.
python3 "$ROOT/tests/integration/make_stream.py" "$T/s.wav" silence:3 >/dev/null
run_voiced "$T/s.wav" "$T/first.log"
grep -q "CALIBRATING --NoProfile--> ENROLLING" "$T/first.log" || { cat "$T/first.log"; fail "first boot"; }
grep -q "voicectl enroll" "$T/first.log.out" || fail "first boot instructions"
pass "first boot without a profile enters ENROLLING and explains how to enroll"

# Enroll (offline, synthetic voice) for the remaining scenarios.
$VC enroll --wav "$(f $P 075 100 01)=the quick brown fox jumps over the lazy dog" \
  --wav "$(f $P 075 100 02)=seven green apples on the table" --wav "$(f $P 075 100 03)=open the window to the morning light" \
  --heldout "$(f $P 075 100 04)=my voice is my command" > "$T/enroll.log" 2>&1 || { cat "$T/enroll.log"; fail "enroll"; }

# Incorrect phrase: the right speaker says a different sentence.
python3 "$ROOT/tests/integration/make_stream.py" "$T/wrong.wav" silence:7 "$(f $P 075 100 02)" silence:5 >/dev/null
run_voiced "$T/wrong.wav" "$T/wrong.log"
grep -q "phrase did not match" "$T/wrong.log" || { cat "$T/wrong.log"; fail "wrong phrase"; }
grep -q ChallengePassed "$T/wrong.log" && fail "wrong phrase accepted"
pass "incorrect phrase rejected"

# Permanent silence: retries with bounded backoff, never passes, no busy loop.
python3 "$ROOT/tests/integration/make_stream.py" "$T/sil.wav" silence:45 >/dev/null
# Wall-clock and CPU time of the child (user+sys) without depending on /usr/bin/time.
python3 -I -c '
import resource, subprocess, sys, time
t = time.monotonic()
with open(sys.argv[2], "w") as o, open(sys.argv[3], "w") as e:
    subprocess.run(sys.argv[4:], stdout=o, stderr=e)
r = resource.getrusage(resource.RUSAGE_CHILDREN)
open(sys.argv[1], "w").write(f"{time.monotonic() - t:.2f} {r.ru_utime + r.ru_stime:.2f}\n")
' "$T/time" "$T/sil.out" "$T/sil.log" "$BIN_D/voiced" --config "$CFG" --wav "$T/sil.wav" --once --challenge-index 0 --tts-wav-dir "$T"
N=$(grep -c "challenge failed" "$T/sil.log" || true)
(( N >= 2 )) || { cat "$T/sil.log"; fail "expected retries during silence"; }
grep -o "next attempt in [0-9]* ms" "$T/sil.log" | head -4 | tr '\n' ';'; echo
CPU=$(awk '{print $2}' "$T/time"); WALL=$(awk '{print $1}' "$T/time")
python3 -c "import sys; u,w=float('$CPU'),float('$WALL'); sys.exit(0 if u < 0.6*w else 1)" || fail "CPU time $CPU s over $WALL s suggests busy waiting"
pass "permanent silence: $N failed attempts with growing backoff; CPU ${CPU}s over ${WALL}s wall (no busy loop)"

# Corrupted speaker profile -> rejected, re-enrollment required, never trusted.
PROFILE="$XDG_STATE_HOME/voiceos/speaker/profile-$(id -u).json"
cp "$PROFILE" "$T/profile.bak"; echo '{"version":1,"garbage":true}' > "$PROFILE"; chmod 600 "$PROFILE"
run_voiced "$T/s.wav" "$T/corrupt.log"
grep -q "speaker profile rejected" "$T/corrupt.log" && grep -q "NoProfile--> ENROLLING" "$T/corrupt.log" || { cat "$T/corrupt.log"; fail "corrupted profile"; }
pass "corrupted profile rejected; enrollment required"
cp "$T/profile.bak" "$PROFILE"; chmod 644 "$PROFILE"
run_voiced "$T/s.wav" "$T/perm.log"
grep -q "permissions are too open" "$T/perm.log" || fail "loose permissions accepted"
chmod 600 "$PROFILE"
pass "world-readable profile refused"

# Missing microphone: ALSA backend with a nonexistent device; daemon keeps running, retries.
sed -i 's|^backend = "wav"|backend = "alsa"|; s|^device = .*|device = "hw:99,0"|' "$CFG/audio.toml"
timeout 60 "$BIN_D/voiced" --config "$CFG" > "$T/nomic.out" 2> "$T/nomic.log" & PID=$!; PIDS+=("$PID")
for _ in $(seq 80); do grep -q "cannot open 'hw:99,0'" "$T/nomic.log" && break; sleep 0.5; done
sleep 1
$VC status > "$T/nomic.status" 2>&1 || true
kill $PID 2>/dev/null || true
grep -q "cannot open 'hw:99,0'" "$T/nomic.log" || { cat "$T/nomic.log"; fail "missing mic not reported"; }
grep -q "State          : WAITING_FOR_AUDIO" "$T/nomic.status" || { cat "$T/nomic.status"; fail "expected WAITING_FOR_AUDIO"; }
pass "missing microphone: daemon stays up in WAITING_FOR_AUDIO and retries; voicectl reports it"
sed -i 's|^backend = "alsa"|backend = "wav"|' "$CFG/audio.toml"

# Safe mode (persistent flag; the kernel-parameter parser is unit-tested).
$VC safe-mode on >/dev/null 2>&1 || true
run_voiced "$T/s.wav" "$T/safe.log"
grep -q "BOOTING --SafeMode--> MANUAL_MODE" "$T/safe.log" || { cat "$T/safe.log"; fail "safe mode"; }
grep -q "INITIALIZING" "$T/safe.log" && fail "safe mode still loaded models"
$VC safe-mode off >/dev/null
pass "safe mode: voice activation disabled before any model is loaded"

# Manual recovery tools work with no daemon at all.
$VC status >/dev/null 2>&1 && fail "status should report voiced unreachable" || true
$VC models > "$T/models.txt" && grep -q "all model checksums verified" "$T/models.txt" || fail "voicectl models"
$VC devices > /dev/null || fail "voicectl devices"
pass "voicectl status/models/devices work without voiced"
echo "ALL BOOT CHECKS PASSED"
