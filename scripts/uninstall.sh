#!/usr/bin/env bash
# Removes a `make install-local` installation (prefix ~/.local) and the user
# units. Does not delete profiles or the workspace unless --purge is given.
set -euo pipefail
PREFIX="${PREFIX:-$HOME/.local}"
systemctl --user disable --now voiceos.target voiced.service voice-dispatch.service voice-recovery.service 2>/dev/null || true
for b in voiced voice-dispatch voice-recovery voicectl voice-lab voice-trace voice-bench voice-transcribe; do rm -f "$PREFIX/bin/$b"; done
rm -rf "$PREFIX/lib/voiceos" "$PREFIX/share/voiceos" "$PREFIX/share/doc/voiceos" "$HOME/.config/voiceos"
for u in voiceos.target voiced.service voice-dispatch.service voice-recovery.service voice-lab@.service; do rm -f "$HOME/.config/systemd/user/$u"; done
systemctl --user daemon-reload 2>/dev/null || true
if [[ "${1:-}" == "--purge" ]]; then
  rm -rf "${XDG_STATE_HOME:-$HOME/.local/state}/voiceos"
  echo "removed state (speaker profile, logs). Workspace ~/VoiceOSWorkspace kept."
fi
echo "VoiceOS removed from $PREFIX"
