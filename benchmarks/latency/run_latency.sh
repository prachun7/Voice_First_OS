#!/usr/bin/env bash
# End-to-end latency benchmark through the real daemon and dispatcher.
# Plays a real-time WAV "conversation" (challenge + N commands, synthetic
# speech fixtures) into voiced and summarizes the per-stage timestamps that
# voiced writes to latency.csv (t0..t10, see docs/performance.md).
#   benchmarks/latency/run_latency.sh OUT_DIR [rule2_trailing_silence_s]
source "$(dirname "$0")/../../tests/integration/lib.sh"
OUTDIR="$1"; R2="${2:-0.6}"; mkdir -p "$OUTDIR"
setup_env
set_cfg voiceos.toml mode '"continuous"'
set_cfg voiceos.toml enrollment_utterances 5
set_cfg voiceos.toml threshold 0.71
set_cfg voiceos.toml rule2_min_trailing_silence "$R2"
[[ -n "${ENERGY_MS:-}" ]] && set_cfg voiceos.toml energy_endpoint_ms "$ENERGY_MS"
P="$DATA/phr-s75"; PB="$DATA/phr-s75-b"; C="$DATA/synth-libritts"
f() { echo "$1/en_US-libritts_r-medium-s$2-v$3-c$4-clean.wav"; }
start_dispatcher
"$BIN_T/voicectl/voicectl" --config "$CFG" enroll \
  --wav "$(f $P 075 100 01)=the quick brown fox jumps over the lazy dog" --wav "$(f $P 075 100 02)=seven green apples on the table" \
  --wav "$(f $P 075 100 03)=open the window to the morning light" --wav "$(f $P 075 100 04)=my voice is my command" \
  --wav "$(f $P 075 100 05)=five red cars drive to the city" --heldout "$(f $P 075 100 00)=initialize voice control" >/dev/null
ITEMS=(silence:7 "$(f $PB 075 110 00)" silence:6)
for sp in 090 110; do for c in 00 01 02 03 07 08 18 05 16 17; do ITEMS+=("$(f $C 075 $sp $c)" silence:5); done; done
python3 "$ROOT/tests/integration/make_stream.py" "$T/stream.wav" "${ITEMS[@]}"
"$BIN_D/voiced" --config "$CFG" --wav "$T/stream.wav" --once --challenge-index 0 --tts-wav-dir "$T" > "$T/out.txt" 2> "$T/log.txt"
TAG="r2-$R2${ENERGY_MS:+-energy$ENERGY_MS}"
cp "$XDG_STATE_HOME/voiceos/latency.csv" "$OUTDIR/latency-$TAG.csv"
tail -1 "$T/out.txt" > "$OUTDIR/results-$TAG.json"
python3 -I - "$OUTDIR/latency-$TAG.csv" "$R2" <<'PY'
import csv, json, sys
rows = list(csv.DictReader(open(sys.argv[1])))
def ms(a, b, r): return (int(r[a]) - int(r[b])) / 1e6 if int(r[a]) and int(r[b]) else None
stages = {
  "endpoint (t2-t1)": ("t2", "t1"), "asr_finalize (t3-t2)": ("t3", "t2"), "speaker_verify (t4-t3)": ("t4", "t3"),
  "intent_parse (t5-t4)": ("t5", "t4"), "policy (t6-t5)": ("t6", "t5"), "ipc_to_dispatch (t8-t6)": ("t8", "t6"),
  "operation (t9-t8)": ("t9", "t8"), "result_to_feedback (t10-t9)": ("t10", "t9"),
  "END-OF-SPEECH TO DISPATCH (t8-t1)": ("t8", "t1"), "END-OF-SPEECH TO FEEDBACK (t10-t1)": ("t10", "t1")}
out = {"n": len(rows), "rule2_min_trailing_silence_s": float(sys.argv[2])}
for name, (a, b) in stages.items():
    v = sorted(x for x in (ms(a, b, r) for r in rows) if x is not None)
    if not v: continue
    q = lambda p: v[min(len(v) - 1, int(p * (len(v) - 1) + 0.5))]
    out[name] = {"p50_ms": round(q(.5), 3), "p95_ms": round(q(.95), 3), "max_ms": round(v[-1], 3), "min_ms": round(v[0], 3)}
print(json.dumps(out, indent=1))
json.dump(out, open(sys.argv[1].replace(".csv", "-summary.json"), "w"), indent=1)
PY
