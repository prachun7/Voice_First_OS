#!/usr/bin/env python3
"""Concatenate WAV files into one mono stream with silences.

usage: make_stream.py OUT.wav ITEM [ITEM...]
  ITEM = path.wav | silence:SECONDS
The output keeps the inputs' sample rate (VoiceOS resamples, exactly as it does
for a microphone running at that rate). Inputs with a different rate are
converted with sox (band-limited) rather than naive interpolation, which would
alias and corrupt recognition. Used by the integration tests.
"""
import os, subprocess, sys, tempfile, wave
import numpy as np

def read(p):
    with wave.open(p) as w:
        sr, ch, n = w.getframerate(), w.getnchannels(), w.getnframes()
        x = np.frombuffer(w.readframes(n), dtype=np.int16).astype(np.float32) / 32768
    return sr, x.reshape(-1, ch).mean(axis=1)

items = sys.argv[2:]
rate = next((read(i)[0] for i in items if not i.startswith("silence:")), 16000)
out = []
for item in items:
    if item.startswith("silence:"):
        out.append(np.zeros(int(float(item[8:]) * rate)))
        continue
    sr, x = read(item)
    if sr != rate:
        with tempfile.TemporaryDirectory() as d:
            tmp = os.path.join(d, "r.wav")
            subprocess.run(["sox", item, "-r", str(rate), "-c", "1", tmp], check=True)
            sr, x = read(tmp)
    out.append(x)
y = np.concatenate(out)
with wave.open(sys.argv[1], "wb") as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate)
    w.writeframes((np.clip(y, -1, 1) * 32767).astype(np.int16).tobytes())
print(f"{sys.argv[1]}: {len(y)/rate:.2f} s at {rate} Hz")
