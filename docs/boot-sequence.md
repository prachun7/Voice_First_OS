# Boot sequence

```mermaid
flowchart TD
  P[Power on] --> FW[UEFI / BIOS] --> G[GRUB<br/>entries: VoiceOS · VoiceOS safe mode · RT kernel]
  G --> K[Linux kernel — stock Debian, unmodified] --> I[initramfs — no ML, no VoiceOS code]
  I --> S[systemd PID 1] --> E[Essential services<br/>getty on tty1-6, networking, logind, journald]
  E --> L[User logs in<br/>PAM authentication]
  L --> U[systemd --user<br/>default.target → voiceos.target]
  U --> D[voice-dispatch.service]
  U --> R[voice-recovery.service]
  U --> V[voiced.service<br/>ConditionKernelCommandLine=!voiceos.safe_mode=1<br/>ConditionPathExists=!%S/voiceos/disabled]
  V --> B1[Audio device discovery]
  B1 --> B2[Model integrity verification — SHA-256]
  B2 --> B3[Model initialization + stream warm-up]
  B3 --> B4[Microphone calibration — 1 s noise floor]
  B4 --> B5{Speaker profile?}
  B5 -->|no| EN[Enrollment<br/>polkit auth_self]
  B5 -->|yes| CH[Random challenge phrase]
  EN --> CH
  CH --> VER{phrase ≥ 0.75 and speaker ≥ threshold<br/>and logind session active}
  VER -->|no| RT[Retry: 0, 2, 4, 8, 15, 30 s …<br/>manual operation offered after 3]
  RT --> CH
  VER -->|yes| OK[Voice control enabled<br/>generation + 1]
```

## Why this ordering

* **The kernel and essential services boot independently of VoiceOS.** Nothing VoiceOS ships runs before login: no ML in the bootloader or initramfs, no system-level unit that `multi-user.target` or `graphical.target` depends on. `voiceos.target` is a *user* target pulled in by the user's `default.target` with `Wants=`, so a failure cannot block login.
* **Authentication first.** Voice is enabled only inside an authenticated logind session (`sd_uid_get_state() == "active"`), and the first enrollment requires the user's password again through polkit.
* **Gated, not blocking.** The voice interface stays gated until the challenge succeeds, while the TTY, the desktop and `voicectl` remain usable the whole time. Retries are event-driven (the pipeline sleeps until the backoff deadline or until `voicectl verify` requests an immediate retry); there is no busy loop and no systemd target waits for verification.

## Safe mode

| Mechanism | Effect |
|---|---|
| Kernel parameter `voiceos.safe_mode=1` (GRUB entry "VoiceOS (safe mode)") | `voiced.service` is skipped by `ConditionKernelCommandLine`; if `voiced` is started anyway it parses `/proc/cmdline` itself and goes straight to MANUAL_MODE |
| `voicectl safe-mode on` | persistent flag `$XDG_STATE_HOME/voiceos/disabled`; `ConditionPathExists=!…` skips the unit and `voice-recovery` will not restart it |
| `voicectl mute` | microphone closed, persists across restarts |

None of these touch authentication: users still log in with their password, and standard TTY/recovery access is preserved.

## First boot vs subsequent boots

| | First boot (no profile) | Subsequent boots |
|---|---|---|
| After calibration | `ENROLLING`; display + speech: "run voicectl enroll" | `VERIFYING` with a random phrase from `bootstrap.challenge_phrases` |
| Authentication | polkit `org.voiceos.enroll` (auth_self) | logind session must be active |
| Success | held-out verification trial, then the challenge | phrase + speaker + session → `VOICE_READY` |

## Live images

On a live ISO without persistence, `$XDG_STATE_HOME` is on tmpfs: the enrolled profile is lost at reboot and enrollment is required again. See `docs/installation.md` for persistence.
