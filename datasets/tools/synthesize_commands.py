#!/usr/bin/env python3
"""Synthesize the VoiceOS command corpus with Piper neural TTS voices.

THIS IS SYNTHETIC SPEECH. It exists to exercise the pipeline end to end and to
measure intent/argument accuracy deterministically where no human recordings
are available. It is NOT a substitute for the human-recorded corpus described
in datasets/manifests/README.md, and it must never be used to claim speaker
verification security (synthetic voices are a spoofing input, see docs/security.md).

Speaker-disjoint splits: speaker ids are assigned to train/validation/test sets
that do not overlap.

Usage:
  synthesize_commands.py --voice DIR --out DIR [--speakers 0,1,2,...]
                         [--speeds 0.9,1.0,1.15] [--noise-snr 20,10]
"""
import argparse, json, os, random, subprocess, wave
import numpy as np
import sherpa_onnx

ap = argparse.ArgumentParser()
ap.add_argument("--voice", required=True, help="vits-piper model directory")
ap.add_argument("--out", required=True)
ap.add_argument("--commands", default=os.path.join(os.path.dirname(__file__), "..", "commands", "commands.txt"))
ap.add_argument("--speakers", default="0,10,20,30,40,50,60,70,80,90,100,110")
ap.add_argument("--speeds", default="0.9,1.0,1.15")
ap.add_argument("--noise-snr", default="", help="comma-separated SNRs (dB) for additive noise copies")
ap.add_argument("--lead-silence", type=float, default=0.3)
ap.add_argument("--seed", type=int, default=1234)
ap.add_argument("--espeak-voice", default="en-us")
a = ap.parse_args()

rng = np.random.default_rng(a.seed)
random.seed(a.seed)
base = a.voice.rstrip("/")
name = os.path.basename(base).replace("vits-piper-", "")
onnx = [f for f in os.listdir(base) if f.endswith(".onnx")][0]
cfg = sherpa_onnx.OfflineTtsConfig(
    model=sherpa_onnx.OfflineTtsModelConfig(
        vits=sherpa_onnx.OfflineTtsVitsModelConfig(
            model=os.path.join(base, onnx), tokens=os.path.join(base, "tokens.txt"),
            data_dir=os.path.join(base, "espeak-ng-data")),
        num_threads=2))
tts = sherpa_onnx.OfflineTts(cfg)
n_spk = tts.num_speakers

cmds = [l.strip() for l in open(a.commands) if l.strip() and not l.startswith("#")]
spks = [int(s) for s in a.speakers.split(",") if int(s) < max(n_spk, 1)]
if n_spk <= 1:
    spks = [0]
speeds = [float(s) for s in a.speeds.split(",")]
snrs = [float(s) for s in a.noise_snr.split(",") if s]

# Speaker-disjoint split: 60% train, 20% validation, 20% test.
order = spks[:]
random.shuffle(order)
n = len(order)
split = {}
for i, s in enumerate(order):
    split[s] = "train" if i < max(1, int(0.6 * n)) else ("validation" if i < max(2, int(0.8 * n)) else "test")
if n == 1:
    split[order[0]] = "test"

def write(path, x, sr):
    x = np.clip(x, -1, 1)
    with wave.open(path, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
        w.writeframes((x * 32767).astype(np.int16).tobytes())

os.makedirs(a.out, exist_ok=True)
man = open(os.path.join(a.out, "manifest.jsonl"), "w")
count = 0
for spk in spks:
    for sp in speeds:
        for ci, text in enumerate(cmds):
            # sherpa-onnx 2.x VITS has no built-in phonemizer: phonemize with the
            # system espeak-ng (as Piper does) and pass IPA code points.
            ipa = subprocess.run(["espeak-ng", "-q", "--ipa", "-v", a.espeak_voice, text],
                                 capture_output=True, text=True, check=True).stdout.strip()
            g = sherpa_onnx.GenerationConfig()
            g.sid = spk
            g.speed = sp
            g.phoneme_codepoints = [[ord(c) for c in ipa]]
            audio = tts.generate(text, g)
            sr = audio.sample_rate
            x = np.concatenate([np.zeros(int(a.lead_silence * sr)), np.array(audio.samples), np.zeros(int(0.5 * sr))])
            variants = [("clean", None)] + [(f"snr{int(s)}", s) for s in snrs]
            for tag, snr in variants:
                y = x.copy()
                if snr is not None:
                    p = np.mean(x ** 2) + 1e-12
                    y = x + rng.normal(0, np.sqrt(p / (10 ** (snr / 10))), size=x.shape)
                uid = f"{name}-s{spk:03d}-v{int(sp*100):03d}-c{ci:02d}-{tag}"
                path = os.path.join(a.out, uid + ".wav")
                write(path, y, sr)
                man.write(json.dumps({"id": uid, "wav": os.path.basename(path), "text": text, "speaker": f"{name}:{spk}",
                                      "speed": sp, "condition": tag, "split": split[spk], "synthetic": True,
                                      "sample_rate": sr}) + "\n")
                count += 1
man.close()
print(f"wrote {count} utterances ({len(spks)} speakers, {len(speeds)} speeds) to {a.out}")
