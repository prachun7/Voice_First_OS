# Recovery

VoiceOS fails safe: when any part of the voice path is in doubt, voice commands stop executing and the rest of the operating system carries on. **Nothing in the boot, login, TTY, networking, package management or shutdown paths depends on VoiceOS.**

## If voice control is not working

1. Use the keyboard. Switch to a text console with **Ctrl+Alt+F2** (F3…F6 also work), log in normally.
2. `voicectl status` — what state the voice subsystem is in and why (`Last problem:`).
3. `voicectl health` — also checks pipeline progress and the dispatcher, and lists operations whose outcome is UNCERTAIN.
4. `voicectl restart` — restart the VoiceOS user services.
5. `voicectl safe-mode on` — keep voice activation off across reboots (`voicectl safe-mode off` to undo).
6. To boot without voice activation once: in the GRUB menu choose **VoiceOS (safe mode)**, or press `e` and append `voiceos.safe_mode=1` to the `linux` line. Login and authentication are unchanged.
7. `voicectl logs` — recent journal entries for all VoiceOS units.

All `voicectl` commands work without speech recognition. If `voiced` is not running they say so and tell you how to start it; none of them hang.

## Recovery hierarchy

| Level | Action | Implemented in |
|---|---|---|
| 1 | Recover locally: `snd_pcm_recover()` after XRUN; reopen a vanished capture device with backoff (250 ms … 5 s) | `src/audio/alsa.cpp` |
| 2 | Restart the failing process: systemd `Restart=on-failure`; `WatchdogSec=10s` with heartbeats only from the processing loop; `voice-recovery` resets units that hit `StartLimitBurst` | `systemd/*.service`, `tools/voice-recovery` |
| 3 | Reduced-functionality backend: GPU provider → CPU; primary ASR (corrupt/unloadable) → restricted command spotter (essential commands only); wake word unavailable → push-to-talk | `src/asr/sherpa_engines.cpp`, `src/daemon/voiced.cpp` |
| 4 | DEGRADED: voice commands disabled, periodic retries continue, manual interface announced | state machine |
| 5 | Keyboard, TTY and `voicectl` — independent of every voice component | always |

## Failure catalogue

| Failure | Detection | Response |
|---|---|---|
| Audio XRUN | `-EPIPE` from `snd_pcm_readi` | level 1, counted in `xruns`, next frame flagged as discontinuity |
| Ring overflow (consumer slow) | `try_push` fails | frame dropped and counted; capture never blocks |
| Microphone disconnected | `-ENODEV/-EIO` or no frames for 2 s | spoken + visual warning, `AudioLost` → RECOVERING (generation bumped), device reopened with backoff; when audio returns: recalibrate and **re-verify** |
| ASR process crash | process exit | level 2 |
| ASR deadlock / stalled model call | no `WATCHDOG=1` (sent only after pipeline progress); `voice-recovery` sees `progress_age_ms` grow | systemd watchdog kill → restart; process backend: SIGKILL + restart |
| Invalid / empty transcription | parser status | "did not understand", nothing executed |
| Speaker verification failure | score < threshold | retry with bounded backoff 0, 2, 4, 8, 15, then 30 s; manual operation offered after 3 failures; immediate retry with `voicectl verify` |
| GPU driver failure | provider cannot be enabled | level 3: sherpa-onnx itself falls back to the CPU provider when CUDA cannot be enabled (observed with `provider = "cuda"` on the CPU-only build); if recognizer creation still fails, `voiced` retries with `provider = "cpu"` |
| Insufficient memory | `MemoryMax` in unit; allocation failure exits the process | level 2 |
| Model corruption | SHA-256 mismatch at start | that model is not loaded; level 3 fallback or level 4 |
| IPC disconnection | send/recv status | not delivered → retried once on a new connection; delivered but unanswered → **UNCERTAIN**, never replayed |
| Dispatcher failure mid-operation | oplog `begin` without `end` | reported as UNCERTAIN by `voicectl health`; inspect, do not blindly retry |
| Missing / corrupt configuration | load error (unknown keys rejected) | process exits with status 78; restarts with backoff; fixed config is picked up automatically |
| TTS failure | eSpeak init / playback error | text feedback continues |
| Speaker profile corrupted | schema/permission check | profile rejected, ENROLLING, user told to re-enroll |
| Unexpected termination | process exit | level 2 |

## Recovery completion

When a component comes back, `voiced`:

1. verifies component health (engines loaded, frames arriving);
2. drains the audio ring and the pre-roll buffer;
3. discards partial transcripts (new ASR stream);
4. discards pending confirmations (they belong to the old generation);
5. recalibrates the microphone;
6. requires a fresh speaker challenge;
7. only then re-enters `LISTENING`.

Mutating commands are never replayed automatically.

## Mute is final

`voicectl mute` (or `m` in the TUI) closes the microphone and writes `$XDG_STATE_HOME/voiceos/muted`. Neither `voiced` restarts nor `voice-recovery` re-open it; only `voicectl unmute` does. The fault-injection test checks this (`tests/fault-injection/test_fault_injection.sh`, step 5).
