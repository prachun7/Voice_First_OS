#!/usr/bin/env bash
# Boots the VoiceOS ISO in QEMU/KVM (UEFI by default) with virtual audio.
#   scripts/run-qemu.sh [--iso FILE] [--bios] [--disk FILE] [--no-kvm] [--mic]
# --mic forwards the host microphone through PipeWire/PulseAudio (intel-hda).
# Without it, use the WAV backend inside the guest (audio.toml backend="wav").
# Snapshot mode is on: the guest disk is never modified unless --persist.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$(ls -1 "$ROOT"/build/iso/*.iso 2>/dev/null | head -1 || true)"
UEFI=1; KVM=1; MIC=0; DISK=""; SNAP=(-snapshot)
while [[ $# -gt 0 ]]; do
  case "$1" in
    --iso) ISO="$2"; shift 2 ;;
    --bios) UEFI=0; shift ;;
    --no-kvm) KVM=0; shift ;;
    --mic) MIC=1; shift ;;
    --disk) DISK="$2"; shift 2 ;;
    --persist) SNAP=(); shift ;;
    *) echo "unknown option $1"; exit 2 ;;
  esac
done
[[ -f "$ISO" ]] || { echo "no ISO found; run make iso or pass --iso" >&2; exit 1; }
# shellcheck disable=SC2054  # commas are part of QEMU option values
ARGS=(-m 4096 -smp 4 -cdrom "$ISO" -boot d -nic user,model=virtio-net-pci -vga virtio "${SNAP[@]}")
if [[ $KVM -eq 1 && -w /dev/kvm ]]; then ARGS+=(-enable-kvm -cpu host); else
  echo "KVM unavailable: running with TCG (slow; ASR will not be real-time)"; ARGS+=(-cpu max); fi
if [[ $UEFI -eq 1 ]]; then
  OVMF=""; for f in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/qemu/OVMF.fd; do [[ -f $f ]] && OVMF=$f && break; done
  [[ -n "$OVMF" ]] || { echo "install ovmf for UEFI, or use --bios" >&2; exit 1; }
  # shellcheck disable=SC2054
  ARGS+=(-drive if=pflash,format=raw,readonly=on,file="$OVMF")
fi
# shellcheck disable=SC2054
[[ -n "$DISK" ]] && ARGS+=(-drive file="$DISK",if=virtio,format=qcow2)
if [[ $MIC -eq 1 ]]; then
  BACKEND=pa; command -v pipewire >/dev/null && BACKEND=pipewire
  # shellcheck disable=SC2054
  ARGS+=(-audiodev "$BACKEND,id=snd0" -device intel-hda -device hda-duplex,audiodev=snd0)
fi
exec qemu-system-x86_64 "${ARGS[@]}"
