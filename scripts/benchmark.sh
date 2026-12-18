#!/usr/bin/env bash
# Runs the reproducible benchmark suite and writes JSON to benchmarks/results/<host>-<date>/.
# Every number comes from executing the components; see docs/performance.md.
#   scripts/benchmark.sh [--quick] [--data DIR]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="$ROOT/build"; T="$B/tools"
DATA="${VOICEOS_TEST_DATA:-$HOME/voiceos-data}"
QUICK=0
while [[ $# -gt 0 ]]; do case "$1" in --quick) QUICK=1; shift ;; --data) DATA="$2"; shift 2 ;; *) exit 2 ;; esac; done
OUT="$ROOT/benchmarks/results/$(hostname)-$(date +%Y%m%d-%H%M%S)"; mkdir -p "$OUT"
CFG="$ROOT/config"
echo "results -> $OUT"
"$ROOT/benchmarks/environment.sh" > "$OUT/environment.json"

# 1. ASR on human speech (LibriSpeech samples shipped with the model): cold + warm, int8 vs fp32, threads.
M="$ROOT/models/asr/sherpa-onnx-streaming-zipformer-en-2023-06-26/test_wavs"
for prec in int8 fp32; do for th in 1 2 4; do
  [[ $th -gt $(nproc) ]] && continue
  F=""; [[ $prec == fp32 ]] && F="--fp32"
  "$T/voice-transcribe/voice-transcribe" --config "$CFG" --json $F --threads $th \
    --wav "$M/0.wav" --wav "$M/1.wav" --wav "$M/8k.wav" --trans "$M/trans.txt" > "$OUT/asr-human-$prec-t$th.jsonl" 2>/dev/null
done; done

# 2. Micro-benchmarks (intent parse, policy, ring, resampler, IPC, dispatch).
SCRATCH="$(mktemp -d)"; trap 'rm -rf "$SCRATCH"' EXIT
XDG_RUNTIME_DIR="$SCRATCH/run" XDG_STATE_HOME="$SCRATCH/state" HOME="$SCRATCH" bash -c '
  mkdir -p "$XDG_RUNTIME_DIR" "$XDG_STATE_HOME"; chmod 700 "$XDG_RUNTIME_DIR"
  "'"$B"'/src/dispatcher/voice-dispatch" --config "'"$CFG"'" 2>/dev/null & P=$!
  sleep 1
  "'"$T"'/voice-bench/voice-bench" micro --config "'"$CFG"'" --iterations 5000 --dispatcher "$XDG_RUNTIME_DIR/voiceos/dispatch.sock" > "'"$OUT"'/micro.json"
  kill $P' 

# 3. Tracing overhead.
RUNS=30; [[ $QUICK == 1 ]] && RUNS=10
"$T/voice-trace/voice-trace" overhead --test getpid --runs "$RUNS" > "$OUT/trace-overhead-getpid.json"
"$T/voice-trace/voice-trace" overhead --test mkdir --runs "$RUNS" > "$OUT/trace-overhead-mkdir.json"

# 4. Scheduling (lab experiments; cyclictest if installed and permitted).
for t in sched ctxsw; do "$B/src/dispatcher/voice-lab" --test $t --workspace "$SCRATCH/lab" > "$OUT/lab-$t.json"; done
if command -v cyclictest >/dev/null; then
  cyclictest -q -m -t1 -p 80 -i 1000 -l 10000 --json="$OUT/cyclictest-idle.json" >/dev/null 2>&1 || echo "cyclictest needs root/RT privileges: skipped" > "$OUT/cyclictest-idle.txt"
fi

# 5. Speaker verification pilot (needs SR_DATA = clone of github.com/csukuangfj/sr-data).
if [[ -n "${SR_DATA:-}" && -d "$SR_DATA" ]]; then
  "$T/voice-bench/voice-bench" speaker --config "$CFG" --list "$ROOT/datasets/manifests/speaker-pilot.tsv" > "$OUT/speaker-pilot.json"
fi

# 6. Command corpus (synthetic speech fixtures).
if [[ -f "$DATA/synth-libritts/manifest.jsonl" ]]; then
  "$T/voice-bench/voice-bench" intent --config "$CFG" --manifest "$DATA/synth-libritts/manifest.jsonl" \
     --dir "$DATA/synth-libritts" --split test > "$OUT/intent-synthetic-test.json"
fi
python3 "$ROOT/benchmarks/plot_results.py" "$OUT" || echo "plots skipped (python3-matplotlib missing)"
echo "done: $OUT"
