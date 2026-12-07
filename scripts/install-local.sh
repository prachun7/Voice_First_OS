#!/usr/bin/env bash
# Installs VoiceOS for the current user only (no root, no system changes):
# binaries in ~/.local/bin, config in ~/.config/voiceos, user units in
# ~/.config/systemd/user. The units are NOT enabled automatically.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX="${PREFIX:-$HOME/.local}"
cmake --install "$ROOT/build" --prefix "$PREFIX" --component runtime >/dev/null
cmake --install "$ROOT/build" --prefix "$PREFIX" --component models >/dev/null
mkdir -p "$HOME/.config/voiceos" "$HOME/.config/systemd/user"
cp -r "$ROOT/config/." "$HOME/.config/voiceos/"
sed -i "s|^model_root = .*|model_root = \"$PREFIX/share/voiceos/models\"|" "$HOME/.config/voiceos/voiceos.toml"
for u in "$ROOT"/systemd/*; do
  sed -e "s|/usr/bin/|$PREFIX/bin/|g" -e "s|/etc/voiceos|$HOME/.config/voiceos|g" -e "s|/usr/share/voiceos|$PREFIX/share/voiceos|g" \
    "$u" > "$HOME/.config/systemd/user/$(basename "$u")"
done
# Local installs find the bundled libraries via LD_LIBRARY_PATH in the units.
for u in voiced voice-dispatch voice-recovery; do
  sed -i "/^\[Service\]/a Environment=LD_LIBRARY_PATH=$PREFIX/lib/voiceos" "$HOME/.config/systemd/user/$u.service"
done
mkdir -p "$HOME/VoiceOSWorkspace"; chmod 700 "$HOME/VoiceOSWorkspace"
systemctl --user daemon-reload 2>/dev/null || true
echo "Installed to $PREFIX. Start with: systemctl --user start voiceos.target"
echo "Enable at login with:   systemctl --user enable voiceos.target"
