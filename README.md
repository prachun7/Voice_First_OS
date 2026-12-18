<<<<<<< HEAD
# VoiceOS

A low-latency, voice-first layer for Debian Linux. Speech is translated into **typed, validated commands** and executed through a separate, confined **system-call dispatcher**. It runs entirely offline, and the operating system stays fully usable when any voice component fails.

```text
voice → ALSA/WAV capture → DSP → streaming ASR (sherpa-onnx) → speaker verification
     → deterministic intent grammar → security policy → voice-dispatch (openat2 workspace,
       posix_spawn allowlist, logind) → Linux kernel → result → spoken + terminal feedback
```

**Status:** milestones 1–6 are implemented and tested in a CPU-only container. Milestone 7 has partial measurements. Milestones 8 and 9 (ISO boot in QEMU, bare metal) could not be executed here: the build environment cannot reach Debian mirrors and has no KVM or sound hardware. See [PROJECT_STATUS.md](PROJECT_STATUS.md) for exactly what was and was not verified.

## Quick start (development)

```bash
scripts/setup-dev.sh          # build deps (asks before sudo) + pinned models with SHA-256 checks
make build && make test

# Transcribe real speech offline (Milestone 1)
M=models/asr/sherpa-onnx-streaming-zipformer-en-2023-06-26/test_wavs
build/tools/voice-transcribe/voice-transcribe --config config --wav $M/0.wav --trans $M/trans.txt

# Speech → intent → strace-confirmed system call (Milestones 2–3)
build/tools/voice-trace/voice-trace lab --config config --text "test directory creation"
build/tools/voice-trace/voice-trace dispatch --config config --wav create-a-directory.wav

# The daemon with a microphone (or --wav FILE), full-screen terminal UI
build/src/dispatcher/voice-dispatch --config config &
build/src/daemon/voiced --config config --tui
```

## What it does

* **Audio:** ALSA capture (any rate and channel count, resampled to 16 kHz mono with a windowed-sinc resampler) or PipeWire through its ALSA plugin, plus a WAV backend for tests and VMs. A preallocated lock-free SPSC ring, XRUN recovery, device reconnect, drop and discontinuity counters, and monotonic timestamps.
* **Recognition:** sherpa-onnx streaming Zipformer (int8, CPU), contextual biasing toward the command vocabulary, Silero VAD, a keyword-spotter wake word ("hey voice o s"), push-to-talk and continuous modes. A restricted command-spotter fallback runs when the primary model is unavailable.
* **Speaker verification:** WeSpeaker ResNet34 embeddings, polkit-authenticated enrollment with a held-out check, a random startup challenge phrase, per-utterance verification for level ≥ 1, and embeddings-only 0600 profiles.
* **Intents:** a deterministic grammar from `config/commands.json` (48 intents) with typed arguments, synonyms, ambiguity detection, and rejection of shell syntax and oversized input. Recognized text is never executed.
* **Policy:** levels 0–3. Level 2 needs a spoken confirmation from the enrolled speaker. Level 3 (shutdown and similar) is refused on the voice path and goes through `voicectl` → logind → polkit.
* **Dispatcher:** a separate process with `SO_PEERCRED` checks, schema re-validation, replay and stale-generation rejection, `openat2(RESOLVE_BENEATH|NO_SYMLINKS|NO_MAGICLINKS)` workspace confinement, an allowlisted `posix_spawn`, `pidfd`-based process stop, and an fsync'ed operation log that reports UNCERTAIN outcomes after crashes.
* **Syscall laboratory:** `voice-lab` runs 15 seccomp-sandboxed experiments, and `voice-trace` links request id → recognized text → intent → API → the system calls observed by strace (including the vDSO case, where no syscall is claimed).
* **Reliability:** a deterministic 16-state machine with session generations, systemd watchdog heartbeats driven by pipeline progress, an independent recovery coordinator with bounded backoff, safe mode (`voiceos.safe_mode=1`), a persistent mute that recovery never overrides, and `voicectl` for everything.

## Repository

| | |
|---|---|
| [docs/architecture.md](docs/architecture.md) | components, state machine, dataflow, IPC, Mermaid diagrams |
| [docs/security.md](docs/security.md) | threat model, levels, enrollment, threshold calibration |
| [docs/recovery.md](docs/recovery.md) | what to do when voice fails; recovery hierarchy |
| [docs/boot-sequence.md](docs/boot-sequence.md) | boot, challenge, retries, safe mode |
| [docs/syscall-reference.md](docs/syscall-reference.md) | every operation → API → syscalls |
| [docs/models.md](docs/models.md) | model selection with measurements |
| [docs/performance.md](docs/performance.md) | latency methodology and measured results |
| [docs/distribution-selection.md](docs/distribution-selection.md) | why Debian 13 |
| [docs/installation.md](docs/installation.md) | dev build, per-user install, .deb, ISO, QEMU |
| [docs/adr/](docs/adr/) | architecture decision records |

## License

GPL-3.0-or-later (because `voiced` links libespeak-ng; see `docs/adr/0008-license.md`). Third-party models and libraries keep their own licenses (`models/manifest.json`, `scripts/sbom.sh`).
=======
# Voice_First_OS
>>>>>>> e1b28df4af07cb67bc409bece2744073c9477fc3
