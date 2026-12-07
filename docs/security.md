# Security model

## Principles

1. **Speech is untrusted input.** Recognized text is data. It is never passed to a shell, `system()`, `popen()`, `eval`, an `exec` argument vector or a path. It can only select an intent from a fixed registry and fill typed, validated arguments.
2. **Speaker matching is not authentication.** Linux authentication (PAM at login, logind session state, polkit) remains the authority. Voice verification is an additional gate for the voice path only.
3. **Least privilege.** No VoiceOS process runs as root or holds capabilities. Speech recognition, VAD and speaker verification run as the logged-in user.
4. **Fail safe.** Any doubt (stale generation, lost verification, dispatcher timeout, corrupted model or profile) results in *not* executing, and the OS stays usable without VoiceOS.

## Threat model

| Threat | Mitigation | Test |
|---|---|---|
| Malicious / accidental voice commands | Fixed intent registry; levels 0–3; level 2 needs a fresh spoken confirmation from the enrolled speaker within 8 s; level 3 refused on the voice path | `tests/unit` Policy.*, `tests/integration/test_e2e_voice.sh` |
| Audio replay | Random challenge phrase per session; generation counter; replayed *IPC* requests rejected by request-id dedupe. **Replay of a recording of the user saying a challenge phrase is not prevented** (no liveness/anti-spoofing model) — see limitations | `DuplicateFilter.*`, `DispatcherTest.*` |
| Synthetic speech / voice cloning | Not detected. Measured: 0/1400 synthetic (Piper) utterances accepted against 3 human profiles at the pilot threshold — this says nothing about targeted cloning | `benchmarks/results/speaker-pilot.json` |
| Unauthorized speaker | Startup challenge requires speaker match; level ≥1 voice commands also require the *utterance* to match | e2e impostor test |
| Shell injection | No shell anywhere; `contains_shell_syntax()` rejects metacharacters in typed input; argv of launched apps is fixed | `IntentTest.Rejections` |
| Path traversal / symlinks | All file ops via `openat2(RESOLVE_BENEATH \| RESOLVE_NO_SYMLINKS \| RESOLVE_NO_MAGICLINKS)` relative to the workspace fd; filenames restricted to `[a-z0-9._-]`, no leading dot/dash | `Sandbox.PathTraversal…`, `Sandbox.SymlinkSwapRaceCannotEscape` |
| TOCTOU races | Resolution is done by the kernel at open time; `O_EXCL`, `RENAME_NOREPLACE`, `O_NOFOLLOW`, `fstat` on the opened fd | `Sandbox.*` |
| IPC impersonation | Sockets 0600 in a 0700 dir; `SO_PEERCRED` uid check; identity fields in payloads rejected | `Sandbox.SeqpacketPreserves…`, `DispatcherTest.RejectsWrongUid…` |
| Corrupted models / supply chain | Every artifact pinned by URL + SHA-256; per-file checksums verified **before loading** at every start; unknown files refused; archive paths checked for `..`/absolute | `Integrity.*`, fault test 8 |
| Resource exhaustion / DoS | Bounded ring, bounded queues, bounded messages, 16-client cap, rate limit (30 commands/min), systemd `MemoryMax`, `TasksMax` | `BoundedQueue.*`, `Policy.RateLimit` |
| Stale commands after recovery | Session generation; pending confirmations die with their generation; the dispatcher's generation can only increase | `StateMachine.HappyPathAndGenerations`, `DispatcherTest.GenerationNeverGoesBackwards` |
| Accidental destructive actions | Level 2 confirmation; no recursive delete; `O_EXCL` create; `RENAME_NOREPLACE`; workspace confinement | e2e confirm test |
| Profile poisoning | Profiles are only written by an explicit, polkit-authenticated enrollment; runtime speech never updates them | design (no code path exists) |
| Profile theft / tampering | 0600 file in 0700 dir, owner check, permission check, schema check, model-hash binding; only embeddings stored (no audio) | `Sandbox.TamperedOrLooseProfilesRejected` |
| Self-triggering by TTS | Half-duplex: capture frames are discarded while TTS plays + 300 ms | `Feedback::speaking()` |
| Lab escape | `voice-lab`: no_new_privs, seccomp denylist (mount, ptrace, modules, kexec, reboot, namespaces, bpf, keyrings, IPv4/IPv6 sockets), rlimits, drops root to nobody; fixed experiments only — no syscall numbers or arguments from voice | `voice-lab --test …` output `sandbox` field |

## Operation levels

| Level | Examples | Voice path requirement |
|---|---|---|
| 0 read-only | system information, memory, list files, read file | verified session (generation), active logind session |
| 1 reversible | create directory/file, append, rename (no-replace), open app, lock session | + utterance matches enrolled speaker |
| 2 destructive/sensitive | delete, overwrite, stop app, suspend | + explicit spoken "confirm" (verified speaker, same generation, ≤ 8 s) |
| 3 administrative | shutdown, reboot, packages, kernel settings | **refused on the voice path**. `voicectl power off/reboot` goes to systemd-logind with `interactive=true`; polkit decides (it may ask for a password) |

The dispatcher re-applies levels 2 and 3 independently of `voiced`.

## Enrollment

1. `voicectl enroll` first runs `pkcheck --action-id org.voiceos.enroll --allow-user-interaction`. The shipped policy (`org.voiceos.policy`) is `auth_self`: the user re-enters their own password. Only `general.dev_mode = true` (tests) skips this, with a warning.
2. Microphone, noise floor and quality checks (duration ≥ 1 s, clipping ≤ 1 %, level ≥ −50 dBFS, SNR ≥ 10 dB).
3. For each of N prompts (default 6, `speaker.enrollment_utterances`, 3–20): prompt shown and spoken → capture → ASR → character similarity to the prompt ≥ 0.75 → embedding → L2-normalize.
4. Centroid of the embeddings; **held-out verification** on one more phrase that was not used for the profile. The profile is saved only if that passes.
5. Stored: normalized embeddings, centroid, model SHA-256, uid, creation time. Not stored: audio, transcripts.
6. `voicectl delete-profile`, re-run `voicectl enroll` to replace.

## Threshold calibration

Similarity is cosine; the score is `max(cos(centroid, probe), mean(top-2 cos(enrollment_i, probe)))`.

The shipped threshold `0.84` is the equal-error-rate point on a **small human pilot set** (`benchmarks/results/speaker-pilot.json`): 3 development speakers (26 target, 65 non-target single-utterance trials), EER 15.4 %. On 4 disjoint evaluation speakers at that threshold: 0/13 false accepts, 1/2 false rejects. These numbers are far too small to claim security; they establish the method and an initial operating point.

To calibrate for a real deployment:

```bash
# speaker<TAB>wav<TAB>dev|eval, with dev and eval speakers disjoint
build/tools/voice-bench/voice-bench speaker --config config --list my-recordings.tsv > speaker.json
# choose dev "eer_threshold" or "threshold_far_le_1pct"; check the "eval_at_dev_*" rows
```

Use recordings from the target microphone and room, several sessions per speaker, and at least dozens of speakers for the non-target population. `speaker.threshold = 0.0` disables verification entirely (it is refused, not bypassed).

## Known limitations

* No anti-spoofing / liveness detection: a recording or a good voice clone of the enrolled user saying the challenge phrase can pass the challenge. The challenge raises the bar only against pre-recorded *fixed* phrases.
* The pilot speaker evaluation is tiny; FAR/FRR are not established.
* The wake word and command recognizer accept any voice; speaker matching is per utterance for level ≥ 1, but level-0 commands only need a verified session.
* `dev_mode` disables polkit for enrollment and the logind-session requirement; it must never be set on a real system (the shipped config has it `false`).
