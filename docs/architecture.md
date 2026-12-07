# VoiceOS architecture

VoiceOS is a voice-first **layer on top of an unmodified Debian system**. Speech is the primary interface, but it is never the only one: the kernel, systemd, logins, TTYs, networking and package management do not depend on any VoiceOS component.

```text
Human voice → audio acquisition → DSP → speech recognition → speaker verification
→ intent recognition → security policy → system-call dispatcher → Linux kernel
→ execution result → voice feedback
```

## 1. Overall architecture

```mermaid
flowchart LR
  subgraph user["User session (systemd --user, logged in via PAM/logind)"]
    direction LR
    subgraph voiced["voiced (one process, modular components)"]
      CAP[Capture thread<br/>ALSA / PipeWire-ALSA / WAV] -->|SPSC ring<br/>AudioFrame 20 ms| PIPE
      subgraph PIPE[Pipeline thread]
        DSP[DSP<br/>resample → 16 kHz mono<br/>DC removal / HPF / AGC]
        VAD[Silero VAD]
        KWS[Wake word<br/>sherpa-onnx KWS]
        ASR[Streaming ASR<br/>sherpa-onnx Zipformer]
        SPK[Speaker verification<br/>WeSpeaker ResNet34]
        INT[Intent registry<br/>deterministic grammar]
        POL[Policy engine<br/>levels 0–3]
        SM[State machine<br/>session generations]
        FB[Feedback<br/>eSpeak NG + terminal]
      end
      CTL[Control thread<br/>control.sock]
    end
    DISP[voice-dispatch<br/>schema re-validation<br/>openat2 workspace<br/>logind D-Bus]
    REC[voice-recovery<br/>bounded backoff]
    LAB[voice-lab<br/>seccomp sandbox]
    CLI[voicectl]
  end
  PIPE -->|SOCK_SEQPACKET JSON<br/>SO_PEERCRED| DISP
  DISP -->|posix_spawn| LAB
  DISP --> K[(Linux kernel)]
  DISP -->|D-Bus| LOGIND[systemd-logind + polkit]
  CLI --> CTL
  CLI --> DISP
  REC -. watches/restarts .-> voiced
  REC -. watches/restarts .-> DISP
```

### Process model (and why it is not nine services)

The specification lists nine candidate services. The prototype deliberately uses **three long-running processes** plus helpers, as the specification itself recommends ("avoid unnecessary microservices during the initial prototype"):

| Process | Responsibilities | Why separate |
|---|---|---|
| `voiced` | audio, DSP, VAD, wake word, ASR, speaker verification, intent, policy, state machine, feedback, control socket | High-rate audio must not cross process boundaries (no per-frame serialization). One process = one model load. |
| `voice-dispatch` | the **only** component that performs OS operations | Privilege/blast-radius boundary between code that parses untrusted audio and code that touches the filesystem. Re-validates every command independently. |
| `voice-recovery` | restarts failed/hung components with bounded backoff | Must survive when `voiced` is broken; independent of ASR. |
| `voice-lab` (on demand) | syscall experiments | Sandboxed (seccomp, rlimits, unprivileged); short-lived per experiment. |
| `voicectl`, `voice-trace`, `voice-bench`, `voice-transcribe` | tools | Manual recovery and measurement; work without speech recognition. |

`systemd/` therefore ships `voiceos.target`, `voiced.service`, `voice-dispatch.service`, `voice-recovery.service` and `voice-lab@.service`. The listed `voice-audio`, `voice-asr`, `voice-auth`, `voice-intent`, `voice-feedback`, `voice-bootstrap` and `voice-health` services are modules inside `voiced` (`src/audio`, `src/asr`, `src/speaker`, `src/intent`, `src/feedback`, `src/bootstrap`, `src/health`). Splitting them is a measured decision for later (see `docs/performance.md`, "single vs separated processes"), not a default.

### Resource ownership

| Resource | Owner | UID |
|---|---|---|
| Microphone (ALSA PCM or PipeWire ALSA plugin) | `voiced` capture thread — only one backend at a time | logged-in user |
| Speaker profile `$XDG_STATE_HOME/voiceos/speaker/profile-<uid>.json` (0600) | `voiced` (read), enrollment (write) | user |
| Workspace `~/VoiceOSWorkspace` | `voice-dispatch` | user |
| `$XDG_RUNTIME_DIR/voiceos/{control,dispatch}.sock` (0600) | `voiced` / `voice-dispatch` | user |
| Operation log `$XDG_STATE_HOME/voiceos/dispatch-oplog.jsonl` | `voice-dispatch` | user |
| Mute / safe-mode flags `$XDG_STATE_HOME/voiceos/{muted,disabled}` | `voicectl` / `voiced` | user |
| Models `/usr/share/voiceos/models` (read-only) | package | root (read by all) |
| Power operations | `systemd-logind`, authorized by `polkit` | — |

No VoiceOS component runs as root or holds capabilities (`CapabilityBoundingSet=` empty).

## 2. Audio dataflow

```mermaid
flowchart LR
  MIC[ALSA PCM<br/>hw rate, N ch, S16_LE] -->|snd_pcm_readi<br/>period = 20 ms| FA
  WAV[WAV file<br/>tests / VM] --> FA
  FA[FrameAssembler<br/>downmix → windowed-sinc resampler<br/>→ optional DSP] -->|try_push<br/>never blocks| RING[(SPSC ring<br/>512 × 20 ms = 10.2 s<br/>preallocated)]
  RING -->|try_pop| PRE[pre-roll<br/>400 ms]
  PRE --> GATE{half-duplex gate<br/>TTS playing?}
  GATE -->|no| STATE{state}
  STATE -->|LISTENING| KWS[KWS / VAD]
  STATE -->|RECOGNIZING / VERIFYING| ASR[ASR stream + utterance buffer]
  ASR --> SPK[speaker embedding]
```

* The capture thread never allocates, never does file I/O, and never waits for inference: when the ring is full the frame is **dropped and counted** (`frames_dropped`) and the next frame carries `kFlagDiscontinuity`.
* XRUNs are recovered locally with `snd_pcm_recover()` (recovery level 1); a vanished device is reopened with backoff (USB unplug/replug).
* Timestamps are `CLOCK_MONOTONIC`; for ALSA the first-sample time is `now − (delay + frames)/rate`.
* Only the capture thread may be `SCHED_FIFO` (opt-in, `audio.realtime_capture`); inference always runs `SCHED_OTHER` so a misbehaving model cannot starve the system.

## 3. Voice state machine

```mermaid
stateDiagram-v2
  [*] --> BOOTING
  BOOTING --> INITIALIZING: Start
  BOOTING --> MANUAL_MODE: SafeMode
  INITIALIZING --> WAITING_FOR_AUDIO: ModelsReady
  INITIALIZING --> DEGRADED: ModelsFailed
  WAITING_FOR_AUDIO --> CALIBRATING: AudioReady
  CALIBRATING --> VERIFYING: ProfileFound
  CALIBRATING --> ENROLLING: NoProfile
  ENROLLING --> VERIFYING: EnrollmentDone
  VERIFYING --> VERIFYING: ChallengeFailed (backoff)
  VERIFYING --> VOICE_READY: ChallengePassed (generation+1)
  VOICE_READY --> LISTENING: FeedbackDone
  LISTENING --> RECOGNIZING: WakeWord / PushToTalk
  RECOGNIZING --> VALIDATING_COMMAND: Transcript
  RECOGNIZING --> LISTENING: Timeout
  VALIDATING_COMMAND --> EXECUTING: CommandValid
  VALIDATING_COMMAND --> RESPONDING: CommandRejected
  EXECUTING --> RESPONDING: ExecutionDone / Timeout
  RESPONDING --> LISTENING: FeedbackDone
  LISTENING --> RECOVERING: ComponentFailed / AudioLost (generation+1)
  RECOVERING --> WAITING_FOR_AUDIO: ComponentRecovered
  RECOVERING --> DEGRADED: Degrade
  DEGRADED --> WAITING_FOR_AUDIO: ComponentRecovered
  LISTENING --> MANUAL_MODE: Mute / ManualRequested
  MANUAL_MODE --> WAITING_FOR_AUDIO: Unmute
```

(Every voice state also accepts `ComponentFailed`, `AudioLost`, `Mute`, `ManualRequested` and `Shutdown`; the complete table is `transition_table()` in `src/bootstrap/state_machine.cpp`, and `voicectl status` prints the current state.)

**Rules enforced in code:**

* The table is the only source of transitions; any other `(state, event)` pair is rejected and counted (`rejected_transitions`).
* `ChallengePassed` increments the **session generation**. Leaving the set of command-capable states (`VOICE_READY … RESPONDING`) increments it again and clears authorization. Every command carries the generation it was parsed in; the policy engine and the dispatcher both reject mismatches, so a response from a crashed or restarted inference session can never trigger a new command.
* After recovery the path back is always `WAITING_FOR_AUDIO → CALIBRATING → VERIFYING`: stale audio is drained, the ASR stream is recreated, pending commands are discarded and a new challenge is required.
* Each state's entry condition, owned resources, timeout and timeout event are in `spec(State)`.

| State | Timeout → event | Commands allowed |
|---|---|---|
| INITIALIZING | 120 s → ModelsFailed | no |
| WAITING_FOR_AUDIO | 5 s → Timeout (retry) | no |
| CALIBRATING | 10 s → Timeout | no |
| ENROLLING | none (waits for `voicectl enroll`) | no |
| VERIFYING | capture window 12 s; retries with bounded backoff | no |
| VOICE_READY | 3 s → FeedbackDone | yes |
| LISTENING | none | yes |
| RECOGNIZING | 8 s (max utterance) → finalize / Timeout | yes |
| VALIDATING_COMMAND | 2 s → CommandRejected | yes |
| EXECUTING | 15 s → Timeout (outcome UNCERTAIN) | yes |
| RESPONDING | 10 s → FeedbackDone | yes |
| RECOVERING | 30 s → Timeout (retry) | no |
| DEGRADED | 30 s → Timeout (retry) | no |
| MANUAL_MODE | none | no |

## 4. System-call execution path

```mermaid
sequenceDiagram
  participant U as User
  participant V as voiced
  participant D as voice-dispatch
  participant K as Linux kernel
  U->>V: "create a directory called projects"
  V->>V: ASR final transcript (t3), speaker check (t4)
  V->>V: IntentRegistry.parse → CREATE_DIRECTORY{name:"projects"} (t5)
  V->>V: PolicyEngine (level 1, generation, session, speaker) (t6)
  V->>D: SEQPACKET {"type":"command", ...} (t7)
  D->>D: SO_PEERCRED uid check, schema validate, dedupe, generation
  D->>D: oplog "begin" (fdatasync)
  D->>K: openat2(ws, "projects", RESOLVE_BENEATH|NO_SYMLINKS|NO_MAGICLINKS) → mkdirat() (t8,t9)
  K-->>D: 0
  D->>D: oplog "end"
  D-->>V: result {status, api, return_value, errno, duration_us, t_op_*}
  V->>U: "Directory projects created." (t10)
```

The recognized text never reaches a shell, `system()`, `popen()`, `exec*()` argv or a path: the only things that cross into the dispatcher are an intent name from a fixed registry and typed, validated arguments. See `docs/syscall-reference.md`.

## 5. Failure and recovery paths

```mermaid
flowchart TD
  F[Failure detected] --> L1{Local fix possible?}
  L1 -->|XRUN, transient read error| A1[Level 1: snd_pcm_recover / reopen device]
  L1 -->|no| L2{Process crashed or hung?}
  L2 -->|crash, or watchdog: no WATCHDOG=1 from the pipeline| A2[Level 2: systemd Restart=on-failure<br/>voice-recovery resets start limits]
  L2 -->|component unusable| L3{Reduced backend available?}
  L3 -->|GPU provider fails / primary model corrupt| A3[Level 3: CPU provider / command-spotter fallback]
  L3 -->|no| A4[Level 4: DEGRADED — voice commands disabled, retries continue]
  A4 --> A5[Level 5: keyboard + TTY + voicectl — always available]
  A1 & A2 & A3 --> R[Recovery completion:<br/>health check, drain audio, drop transcripts,<br/>invalidate pending commands, recalibrate,<br/>re-verify speaker]
```

Details and the per-failure table: `docs/recovery.md`.

## 6. IPC protocol

* `SOCK_SEQPACKET` Unix sockets in `$XDG_RUNTIME_DIR/voiceos/` (mode 0600, directory 0700). One packet = one JSON object ≤ 64 KiB; oversize packets are detected with `MSG_TRUNC` and rejected.
* Every message has `protocol_version: 1`. Commands carry `request_id` (128-bit random hex), `intent`, typed `arguments`, `source` (`voice|text|cli|lab`), `session_generation` and `confirmed`.
* Identity comes from `SO_PEERCRED` only; payload fields claiming identity are rejected by the schema validator.
* Duplicate `request_id`s are rejected (bounded LRU of 1024).
* All calls are bounded by timeouts; the dispatcher accepts at most 16 clients and refuses more (backpressure).
* Audio never crosses IPC: it stays in the in-process SPSC ring.

Dispatcher messages: `ping`, `status` (includes UNCERTAIN operations), `generation` (monotonic, cannot be decreased), `command`. Daemon control messages (`voicectl`): `ping`, `status`, `health`, `mute`, `unmute`, `verify`, `ptt`, `recover`, `manual`, `enroll`, `text`.

## 7. Repository map

| Path | Content |
|---|---|
| `src/audio` | ALSA backend, WAV backend, resampler, DSP, frame assembler |
| `src/asr` | sherpa-onnx streaming ASR, command-spotter fallback, KWS, Silero VAD, WER/CER |
| `src/speaker`, `src/enrollment` | embeddings, profiles, verification, enrollment procedure |
| `src/intent`, `src/policy` | deterministic grammar, typed arguments, levels |
| `src/syscall`, `src/dispatcher` | workspace operations, process/system operations, dispatcher |
| `src/bootstrap` | state machine |
| `src/ipc` | SEQPACKET transport |
| `src/recovery`, `src/health` | backoff, model integrity (SHA-256) |
| `src/feedback` | eSpeak NG |
| `src/daemon` | `voiced` |
| `tools/` | `voicectl`, `voice-lab`, `voice-trace`, `voice-bench`, `voice-recovery`, `voice-transcribe` |
| `distro/` | Debian live-build configuration |
| `tests/` | unit, security, integration, fault-injection, boot, audio |
| `benchmarks/` | scripts and measured results |
