#!/usr/bin/env bash
# Milestone 3: a recognized utterance is linked to an observed Linux syscall.
# Uses typed text by default (no fixtures needed); set LAB_WAV to use audio.
source "$(dirname "$0")/lib.sh"
setup_env
command -v strace >/dev/null || { echo "SKIP: strace not installed"; exit 0; }
run() { "$BIN_T/voice-trace/voice-trace" lab --config "$CFG" "$@" --out "$T/trace.jsonl"; }
if [[ -n "${LAB_WAV:-}" ]]; then run --wav "$LAB_WAV"; else run --text "test directory creation"; fi | tee "$T/out.txt"
grep -q "KERNEL    : confirmed by strace" "$T/out.txt" || fail "mkdirat not confirmed"
python3 -I -c "
import json,sys
recs=[json.loads(l) for l in open(sys.argv[1])]
need={'request_id','recognized_text','intent','process_id','thread_id','api_name','syscall_name','timestamp','duration','return_value','errno'}
assert recs and all(need <= set(r) for r in recs), 'missing fields'
assert any(r['syscall_name']=='mkdirat' and r['return_value']==0 for r in recs), 'no successful mkdirat'
print('structured trace OK:', len(recs), 'records')" "$T/trace.jsonl" || fail "structured trace"
pass "speech/text -> LAB_TEST_MKDIR -> mkdirat() = 0 observed by strace"
# vDSO: clock_gettime is requested but no kernel transition is claimed.
"$BIN_T/voice-trace/voice-trace" lab --config "$CFG" --text "test the clock" | tee "$T/clock.txt"
grep -q "none observed (expected: served in user space" "$T/clock.txt" || fail "vDSO case misreported"
pass "clock_gettime(): no kernel transition claimed (vDSO)"
for t in "test getpid" "test uname" "test file writing" "test process creation" "test pipes" "test shared memory"; do
  "$BIN_T/voice-trace/voice-trace" lab --config "$CFG" --text "$t" > "$T/x.txt" || { cat "$T/x.txt"; fail "$t"; }
  pass "$t: $(grep KERNEL "$T/x.txt" | cut -c13-)"
done
echo "ALL LAB TRACE CHECKS PASSED"
