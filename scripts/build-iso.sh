#!/usr/bin/env bash
# Builds the VoiceOS live ISO with Debian live-build.
#   sudo scripts/build-iso.sh [--mirror URL]
# Requirements: Debian 12/13 or Ubuntu host with live-build >= 20230502,
# root (debootstrap + chroot), network access to the Debian mirror, and the
# packages from `make package` (build them on Debian 13 for ABI parity).
# It never touches the host bootloader, partitions or authentication.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MIRROR="http://deb.debian.org/debian"
[[ "${1:-}" == "--mirror" ]] && MIRROR="$2"
OUT="$ROOT/build/iso"

[[ $EUID -eq 0 ]] || { echo "live-build needs root (debootstrap/chroot): sudo $0" >&2; exit 1; }
command -v lb >/dev/null || { echo "install live-build: apt install live-build" >&2; exit 1; }
# Debian's live-build uses date versions (e.g. 20230502); Ubuntu ships an old
# incompatible fork (3.0~a57) whose options differ.
LBV="$(lb --version 2>/dev/null | head -1)"
if [[ ! "$LBV" =~ ^20[0-9]{6} ]] || [[ "${LBV:0:8}" -lt 20230502 ]]; then
  echo "BLOCKER: Debian live-build >= 20230502 required (found '$LBV'). Build on Debian 12/13." >&2
  exit 2
fi
if ! curl -fsI --max-time 10 "$MIRROR/dists/trixie/Release" >/dev/null; then
  echo "BLOCKER: cannot reach $MIRROR/dists/trixie/Release — the ISO build needs a Debian mirror." >&2
  exit 2
fi
shopt -s nullglob
DEBS=("$ROOT"/build/voiceos_*.deb "$ROOT"/build/voiceos-models_*.deb)
(( ${#DEBS[@]} == 2 )) || { echo "run 'make package' first (need voiceos and voiceos-models .deb)" >&2; exit 1; }

rm -rf "$OUT"; mkdir -p "$OUT"
cp -a "$ROOT/distro/live-build/." "$OUT/"
cp "${DEBS[@]}" "$OUT/config/packages.chroot/"

# Boot menus: start from live-build's templates, add a safe-mode entry.
LBB=/usr/share/live/build/bootloaders
for b in grub-pc isolinux; do
  [[ -d "$LBB/$b" ]] && cp -a "$LBB/$b" "$OUT/config/bootloaders/"
done
if [[ -f "$OUT/config/bootloaders/grub-pc/config.cfg" ]]; then
  cat >> "$OUT/config/bootloaders/grub-pc/config.cfg" <<'GRUB'

menuentry "VoiceOS (safe mode: voice activation disabled)" {
  linux @KERNEL_LIVE@ @APPEND_LIVE@ voiceos.safe_mode=1
  initrd @INITRD_LIVE@
}
GRUB
fi
if [[ -f "$OUT/config/bootloaders/isolinux/live.cfg.in" ]]; then
  cat >> "$OUT/config/bootloaders/isolinux/live.cfg.in" <<'SYSL'

label voiceos-safe
	menu label VoiceOS (safe mode: voice activation disabled)
	linux @LINUX@
	initrd @INITRD@
	append @APPEND_LIVE@ voiceos.safe_mode=1
SYSL
fi

cd "$OUT"
lb config --mirror-bootstrap "$MIRROR" --mirror-chroot "$MIRROR" --mirror-binary "$MIRROR"
lb build 2>&1 | tee build.log
ISO=$(ls -1 "$OUT"/*.iso | head -1)
sha256sum "$ISO" | tee "$ISO.sha256"
# Software bill of materials for the image.
"$ROOT/scripts/sbom.sh" "$OUT/chroot" > "$OUT/voiceos-image-sbom.tsv" || true
echo "ISO: $ISO"
