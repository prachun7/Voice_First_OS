# Changelog

## 0.1.0 — 2026-12-07 (prototype)

### Added
- Audio: ALSA capture backend (rate negotiation, downmix, windowed-sinc resampling to 16 kHz, XRUN recovery, reconnect with backoff, drop/discontinuity accounting), WAV backend, PipeWire via the ALSA `pipewire` PCM, optional DC/high-pass/AGC/normalization, lock-free SPSC ring.
- ASR: sherpa-onnx v2.0.3 streaming Zipformer (2023-06-26, int8) with stream warm-up, endpoint resets, energy endpointing, contextual biasing (hotwords); keyword-spotter fallback recognizer; Silero VAD; wake word.
- Speaker verification: WeSpeaker ResNet34 embeddings, polkit-authenticated enrollment with held-out verification, model-bound 0600 profiles, pilot threshold calibration.
- Intent grammar (48 intents), typed arguments, ambiguity detection; policy levels 0–3 with spoken confirmation.
- `voice-dispatch`: SEQPACKET IPC with SO_PEERCRED, schema re-validation, replay and stale-generation rejection, openat2 workspace confinement, allowlisted posix_spawn, pidfd stop, logind power/lock, operation log with UNCERTAIN outcomes.
- `voiced`: 16-state deterministic state machine with session generations, startup challenge with bounded backoff, safe mode, persistent mute, dictation, half-duplex TTS feedback (eSpeak NG), full-screen TUI, latency telemetry.
- `voice-recovery` (systemd and process backends), `voicectl`, `voice-lab` (15 sandboxed experiments), `voice-trace` (strace correlation), `voice-bench`, `voice-transcribe`.
- systemd user units, polkit action, Debian packages (CPack), live-build configuration, QEMU script, SBOM script.
- Tests: 38 unit, 15 security, audio, lab-trace, fault-injection, boot and end-to-end suites; benchmark scripts and measured results.
