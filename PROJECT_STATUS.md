# Project status

_Last updated: 2026-12-07. Environment: Ubuntu 24.04.5 container on a Firecracker VM, 2 vCPUs, 7.8 GiB RAM, Linux 6.18, GCC 13.3, CMake 3.28, sherpa-onnx 2.0.3. No sound device, no GPU, no KVM, no systemd user manager. Network limited to GitHub and package registries: Debian mirrors, OpenSLR, VoxCeleb, alphacephei.com and huggingface.co are unreachable._

## Milestones

| # | Milestone | Status | Evidence |
|---|---|---|---|
| 1 | Minimal executable: CMake, ALSA/WAV input, native streaming ASR, terminal transcription | **Done** | `voice-transcribe` on the LibriSpeech samples: 0.wav "after early nightfall the yellow lamps would light up here and there the squalid quarter of the brothels" (WER 0 with greedy decoding); 8 kHz and 44.1 kHz stereo input resampled correctly (`tests/audio`) |
| 2 | Voice command execution: grammar, typed schema, policy, dispatcher | **Done** | `voice-trace dispatch --wav create-a-directory-called-projects.wav`: ASR → CREATE_DIRECTORY{name:"projects"} → `mkdirat() = 0` in `~/VoiceOSWorkspace` (synthetic speech) |
| 3 | Syscall laboratory with strace correlation | **Done** | `tests/integration/test_lab_trace.sh`: speech/text → LAB_TEST_MKDIR → strace shows `mkdirat = 0` between request markers; structured JSONL with all required fields; vDSO case reports no kernel transition |
| 4 | Speaker enrollment and verification | **Done, pilot evaluation only** | Held-out pilot (`benchmarks/results/speaker-pilot.json`): dev EER 15.4 % (3 speakers, 26/65 trials); eval at dev threshold FAR 0/13, FRR 1/2; synthetic impostor rejected in e2e test (score 0.49 vs threshold 0.71 for synthetic fixtures). Limitations in `docs/security.md` |
| 5 | Voice bootstrap: calibration, challenge, retries, manual bypass | **Done** | `tests/boot/test_boot.sh` (first boot, wrong phrase, silence with backoff 2/4/8 s, corrupted/loose profile, missing microphone, safe mode, voicectl without daemon) and `tests/integration/test_e2e_voice.sh` |
| 6 | Fault tolerance: supervision, watchdog, recovery coordinator, CPU fallback, degraded mode | **Done (process backend); systemd path untested** | `tests/fault-injection`: SIGKILL voiced/dispatcher, SIGSTOP (stall) detection, repeated crashes with backoff, mute respected, hung dispatcher, CUDA→CPU, corrupted model → fallback engine, missing config, OS canary unaffected. systemd units pass `systemd-analyze verify`; `WatchdogSec`/`StartLimitBurst` behaviour not exercised (no user manager) |
| 7 | Performance: measured latency distributions, bottleneck | **Partially done** | `docs/performance.md`: end-to-end p50 556 ms / p95 702 ms (default), 389/431 ms (250 ms endpoint); bottleneck = endpoint detection, then speaker embedding. Median target (≤ 300 ms) **not met** on this VM. GPU, RT kernel, PipeWire, Vosk and Whisper comparisons blocked (see below) |
| 8 | Debian packaging and bootable ISO in QEMU | **Packages done; ISO not built** | `voiceos_0.1.0_amd64.deb` + `voiceos-models_0.1.0_all.deb` built, installed in this container, installed binaries verified (model checksums, strace-confirmed `mkdirat`); conffiles, postinst enabling the user target. ISO: **blocked** — no Debian mirror and only Ubuntu's incompatible live-build 3.0~a57 here. `scripts/build-iso.sh` refuses with an explicit BLOCKER message |
| 9 | Bare-metal validation | **Not started** | needs physical hardware |

## Build and test results (final run)

```bash
cmake -S . -B build -G Ninja && ninja -C build    # 0 warnings, 0 errors (-Wall -Wextra -Wpedantic -Wshadow -Wformat=2)
VOICEOS_TEST_DATA=<fixtures> ctest --test-dir build --output-on-failure
```

| Suite | Result |
|---|---|
| Unit (`voiceos-unit-tests`) | 38/38 passed |
| Security (`voiceos-security-tests`) | 15/15 passed |
| `tests/audio/test_audio_backends.sh` | passed |
| `tests/integration/test_lab_trace.sh` | passed |
| `tests/fault-injection/test_fault_injection.sh` | passed |
| `tests/boot/test_boot.sh` | passed (needs fixtures) |
| `tests/integration/test_e2e_voice.sh` | passed (needs fixtures) |
| shellcheck (all scripts, severity warning) | clean |
| `systemd-analyze --user verify` | clean; security exposure: voice-dispatch 2.4, voiced 3.8, voice-lab@ 4.5 |

The final clean-checkout run is recorded in `benchmarks/results/final-test-run.txt`.

## Measured results (summary)

| Quantity | Value | Source |
|---|---|---|
| ASR WER on 3 human LibriSpeech utterances | 0/77 (greedy), 1/77 (shipped beam + hotwords) | `benchmarks/results/vm-*/asr-human-*.jsonl` |
| ASR RTF (int8, 1 thread) | 0.07–0.09 | same |
| Intent accuracy, synthetic corpus test split | 28 % → 52 % (clean) and 19 % → 40 % (10 dB) with biasing | `intent-ab-*.json` |
| False command activation on non-command speech | 0/17 segments (57 s) | `docs/models.md` |
| Wake word on synthetic speech | 15/20 clean, 2/20 at 10 dB; 0 false wakes in 57 s | `docs/models.md` |
| End of speech → dispatch | p50 556 ms, p95 702 ms (default); p50 389 ms, p95 431 ms (250 ms endpoint) | `benchmarks/results/latency/` |
| Intent parse / policy / IPC round trip | 4.5 µs / 0.04 µs / 89 µs (p50) | `micro.json` |
| strace overhead | getpid 34×, mkdirat 3.8× | `trace-overhead-*.json` |
| Speaker pilot EER (dev) | 15.4 % | `speaker-pilot.json` |

## Known defects and limitations

1. **Latency target missed:** median end-of-speech→dispatch is 389–556 ms (target 300 ms). Speaker embedding (~100 ms) is computed after the endpoint; computing it incrementally during capture is the next step.
2. **250 ms energy endpoint can clip word endings** (1/11 commands in the benchmark). The default is 400 ms.
3. **Recognition accuracy for real users is unknown:** only 3 human utterances (read speech, not commands) were available. The synthetic command corpus understates accuracy (TTS artefacts on the first word) and cannot replace human recordings.
4. **Speaker verification is a pilot:** 7 human speakers in total; no anti-spoofing. Replay or a cloned voice can pass the challenge.
5. **ASR confidence threshold not calibrated** (`asr.min_confidence = 0`); confidences are computed (exp mean token log-prob) but unused.
6. **Wake word recall is low in noise** (2/20 at 10 dB on synthetic speech); keyword threshold and boost are untuned.
7. **systemd integration not exercised at runtime**: no user manager in the container. Units are syntax-verified only.
8. **Live ALSA capture never ran against a real microphone**: only the ALSA `null` PCM. XRUN and disconnect paths are implemented but untested on hardware.
9. **No noise suppression or acoustic echo cancellation**: half-duplex gating is used instead (capture is discarded while TTS plays).
10. Packages built on Ubuntu 24.04 link against Ubuntu libraries. Build them on Debian 13 for the ISO.
11. `voice-trace` uses strace only. ftrace/trace-cmd/perf need tracefs, which this VM does not expose ("Can't enable ftrace"); eBPF is not implemented.
12. whisper.cpp dictation engine and the Vosk adapter are not implemented (model hosts unreachable); dictation uses the streaming model.
13. Hindi/Nepali: configuration structure only; no models evaluated.

## Blockers in this environment and how to run the blocked work

| Blocked | Reason | Reproducible procedure |
|---|---|---|
| ISO build + QEMU boot (M8) | `deb.debian.org` unreachable (HTTP 403 from the egress proxy); Ubuntu's live-build fork | on Debian 13: `scripts/setup-dev.sh && make package && sudo make iso && make run-qemu`; run the 10 checks in `docs/installation.md` ("VM acceptance checks") |
| PREEMPT_RT comparison | cannot boot another kernel; VM jitter dominates (max 2–18 ms regardless of policy) | `docs/performance.md#not-measured-here-blockers-and-how-to-run-them` |
| GPU inference | no GPU | same |
| PipeWire vs ALSA, live XRUN/disconnect | no audio hardware | same |
| Vosk, whisper.cpp | alphacephei.com, huggingface.co unreachable | same |
| LibriSpeech/Common Voice/VoxCeleb/MUSAN/RIRS evaluation | hosts unreachable | `datasets/manifests/README.md` |
| Bare metal (M9) | no hardware | boot the ISO on a spare disk; run `scripts/benchmark.sh`, the latency script, and fault tests with `systemctl --user kill` |

## Architectural decisions

`docs/adr/0001`–`0008`: Debian 13 + stock kernel; sherpa-onnx streaming Zipformer; three processes instead of nine services; deterministic grammar without a shell; openat2 workspace confinement; WeSpeaker instead of ECAPA (404); separate recovery coordinator; GPL-3.0 because of eSpeak NG linkage.

## Pending tasks (next steps, in order)

1. Build and boot the ISO on Debian 13 in QEMU; run the 10 VM checks (M8).
2. Record the human command corpus; re-measure WER, intent accuracy, wake-word recall, and calibrate `asr.min_confidence`.
3. Speaker verification: larger evaluation (VoxCeleb subset or own recordings), then add an anti-spoofing/liveness model.
4. Incremental speaker embedding during capture (latency).
5. Run the full benchmark suite on the Ryzen 7 6800H: threads, int8/fp32, CPU/GPU, stock vs RT kernel, ALSA vs PipeWire.
6. systemd runtime verification: watchdog kill, StartLimitBurst + coordinator reset, recovery duration.
7. Noise suppression evaluation (e.g. RNNoise) against recognition accuracy; AEC for full-duplex.
8. Vosk and whisper.cpp engines behind `SpeechRecognizer`.

## Reproduce the verified results

```bash
scripts/fetch-models.sh --all
make build && make test
build/tools/voice-transcribe/voice-transcribe --config config \
  --wav models/asr/sherpa-onnx-streaming-zipformer-en-2023-06-26/test_wavs/0.wav \
  --trans models/asr/sherpa-onnx-streaming-zipformer-en-2023-06-26/test_wavs/trans.txt   # M1
tests/integration/test_lab_trace.sh                                                     # M3
# fixtures (tests/README.md), then:
VOICEOS_TEST_DATA=$D tests/integration/test_e2e_voice.sh                                # M2, M4, M5
tests/fault-injection/test_fault_injection.sh                                           # M6
SR_DATA=<clone of github.com/csukuangfj/sr-data> scripts/benchmark.sh                   # M7
VOICEOS_TEST_DATA=$D ENERGY_MS=400 benchmarks/latency/run_latency.sh out 0.6            # M7
```
