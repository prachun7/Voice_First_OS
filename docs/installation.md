# Installation

Three ways to run VoiceOS, from least to most invasive. None of them modifies the host bootloader, partition table, authentication configuration or system-wide security settings.

## 1. Development build (no installation)

```bash
scripts/setup-dev.sh        # asks before apt-get; then fetches pinned models (~0.5 GB)
make build                  # CMake + Ninja
make test                   # unit, security, audio, lab-trace, fault-injection tests
```

Run against a WAV file (no microphone needed):

```bash
build/src/dispatcher/voice-dispatch --config config &
build/src/daemon/voiced --config config --wav some-recording.wav --tui
```

`scripts/fetch-models.sh` downloads only the artifacts in `models/manifest.json`, verifies every archive's SHA-256 before unpacking and every model file's SHA-256 afterwards, and refuses archives containing absolute or `..` paths. `--offline --cache DIR` installs from a local cache for air-gapped machines. Models are never downloaded at boot.

## 2. Per-user install (no root)

```bash
make install-local                      # ~/.local/bin, ~/.config/voiceos, ~/.config/systemd/user
systemctl --user start voiceos.target   # try it
systemctl --user enable voiceos.target  # start at every login
voicectl --config ~/.config/voiceos enroll
scripts/uninstall.sh [--purge]
```

## 3. Debian packages and the live ISO

```bash
make package            # build/voiceos_0.1.0_amd64.deb, build/voiceos-models_0.1.0_all.deb
sudo apt install ./build/voiceos_0.1.0_amd64.deb ./build/voiceos-models_0.1.0_all.deb
make iso                # sudo scripts/build-iso.sh → build/iso/*.iso (+ .sha256, SBOM)
make run-qemu           # UEFI VM, snapshot mode
```

Build the `.deb`s for the ISO **on Debian 13** (or in a trixie container) so they link against trixie's libraries. The packages built in this repository's CI container (Ubuntu 24.04) are for packaging verification.

The package installs:

| Path | Content |
|---|---|
| `/usr/bin/voiced, voice-dispatch, voice-recovery, voicectl, voice-lab, voice-trace, voice-bench, voice-transcribe` | binaries (RPATH `/usr/lib/voiceos`) |
| `/usr/lib/voiceos/` | pinned `libsherpa-onnx-c-api.so`, `libonnxruntime.so` |
| `/etc/voiceos/` | configuration (conffiles) |
| `/usr/lib/systemd/user/` | `voiceos.target`, `voiced.service`, `voice-dispatch.service`, `voice-recovery.service`, `voice-lab@.service` |
| `/usr/share/polkit-1/actions/org.voiceos.policy` | enrollment authorization (`auth_self`) |
| `/usr/share/voiceos/models/` (voiceos-models) | ASR, KWS, speaker, VAD models + manifest |

`postinst` runs `systemctl --global enable voiceos.target` (a **user** target). Nothing is enabled at system level.

### Microphone access

On a desktop seat, logind grants the active user access to `/dev/snd/*`. Outside a seat (SSH, headless), add the user to `audio`. If PipeWire owns the device, set `audio.toml` `backend = "pipewire"` (uses the `pipewire-alsa` PCM) so that only one backend opens the microphone.

### Persistence on the live ISO

A live system without persistence keeps `$XDG_STATE_HOME` in RAM: **the speaker profile is lost at reboot** and enrollment is needed every boot. Options:

* boot with `persistence` and a partition labelled `persistence` containing `persistence.conf` with `/home union`, or
* install to disk (`apt install` the packages on a regular Debian 13 installation).

## Virtual machine (QEMU/KVM)

`scripts/run-qemu.sh` boots the ISO with OVMF (UEFI, default) or SeaBIOS (`--bios`), virtio networking/graphics, and snapshot mode (`--persist` to keep changes). `--mic` adds an `intel-hda` codec connected to the host's PipeWire/PulseAudio. KVM is used when `/dev/kvm` is writable; otherwise TCG, which is too slow for real-time ASR.

Without microphone forwarding use the WAV backend inside the guest:

```toml
# /etc/voiceos/audio.toml
[capture]
backend = "wav"
wav_path = "/home/voiceos/command.wav"
wav_realtime = true
```

### VM acceptance checks (Milestone 8)

| # | Check | How |
|---|---|---|
| 1 | ISO boots (UEFI and BIOS) | `scripts/run-qemu.sh` and `scripts/run-qemu.sh --bios` reach the login prompt |
| 2 | essential services start | `systemctl --failed` is empty; `systemctl is-system-running` |
| 3 | VoiceOS initializes | after login, `voicectl status` shows `WAITING_FOR_AUDIO` or later; `voicectl models` passes |
| 4 | microphone or simulated audio detected | `voicectl devices` (with `--mic`), or the WAV backend |
| 5 | enrollment succeeds | `voicectl enroll` (polkit asks for the password) |
| 6 | verification succeeds | journal shows `ChallengePassed` |
| 7 | commands execute | "hey voice o s … create a directory called projects" → `~/VoiceOSWorkspace/projects` |
| 8 | syscalls observable | `voice-trace lab --config /etc/voiceos --text "test directory creation"` |
| 9 | voice failures recoverable | `systemctl --user kill -s KILL voiced.service`; it returns and requires re-verification |
| 10 | keyboard access remains | log in on tty2 at every step; the GRUB safe-mode entry boots without voice |

## Bare metal

Test on a dedicated machine or a spare disk. The ISO's boot menu keeps the stock kernel as the default and offers the PREEMPT_RT kernel and a safe-mode entry. Nothing in the image repartitions disks automatically.
