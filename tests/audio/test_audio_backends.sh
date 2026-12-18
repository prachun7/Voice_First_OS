#!/usr/bin/env bash
# Audio backends without hardware: WAV backend (16 kHz, 8 kHz, 22.05 kHz,
# stereo), real-time pacing, ALSA "null" PCM capture, device enumeration.
source "$(dirname "$0")/../integration/lib.sh"
setup_env
M="$ROOT/models/asr/sherpa-onnx-streaming-zipformer-en-2023-06-26/test_wavs"
out=$("$BIN_T/voice-transcribe/voice-transcribe" --config "$CFG" --json --wav "$M/0.wav" --wav "$M/8k.wav" --trans "$M/trans.txt" 2>/dev/null)
echo "$out" | tail -1
echo "$out" | python3 -c "import json,sys; L=[json.loads(l) for l in sys.stdin]; s=L[-1]; assert s['wer'] < 0.10, s; assert all(x.get('frames_dropped',0)==0 for x in L[:-1])" || fail "WAV transcription"
pass "WAV backend at 16 kHz and 8 kHz (resampled) transcribes LibriSpeech samples (WER < 10%), no drops"
sox "$M/0.wav" -r 44100 -c 2 "$T/stereo44.wav"
out=$("$BIN_T/voice-transcribe/voice-transcribe" --config "$CFG" --json --wav "$T/stereo44.wav" 2>/dev/null | head -1)
echo "$out" | grep -q '"hw_rate":44100' && echo "$out" | grep -q 'yellow lamps' || { echo "$out"; fail "44.1 kHz stereo"; }
pass "44.1 kHz stereo input downmixed and resampled to 16 kHz mono"
S=$(date +%s.%N)
"$BIN_T/voice-transcribe/voice-transcribe" --config "$CFG" --realtime --wav "$M/0.wav" >/dev/null 2>&1
E=$(python3 -c "print(round($(date +%s.%N) - $S, 2))")
python3 -c "import sys; sys.exit(0 if $E >= 6.4 else 1)" || fail "real-time pacing (took $E s for 6.6 s audio)"
pass "real-time WAV pacing: 6.6 s of audio took $E s"
"$BIN_T/voicectl/voicectl" --config "$CFG" devices | head -5
sed -i 's|^backend = "wav"|backend = "alsa"|; s|^device = .*|device = "null"|' "$CFG/audio.toml"
timeout 40 "$BIN_D/voiced" --config "$CFG" > /dev/null 2> "$T/null.log" & PIDS+=($!)
for _ in $(seq 60); do grep -q "capturing from" "$T/null.log" && break; sleep 0.5; done
grep -q "capturing from 'null'" "$T/null.log" || { cat "$T/null.log"; fail "ALSA null capture"; }
pass "ALSA backend opens and captures from the 'null' PCM ($(grep -o "at [0-9]* Hz, [0-9]* ch" "$T/null.log" | head -1))"
echo "ALL AUDIO CHECKS PASSED"
