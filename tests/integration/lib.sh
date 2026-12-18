# shellcheck shell=bash disable=SC2034  # variables are used by the sourcing scripts
# Shared helpers for integration tests. Tests run against an isolated
# environment: temporary XDG_RUNTIME_DIR / XDG_STATE_HOME / HOME, a private
# workspace, and only the VoiceOS processes they start themselves.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD="${VOICEOS_BUILD:-$ROOT/build}"
BIN_D="$BUILD/src/daemon"; BIN_X="$BUILD/src/dispatcher"; BIN_T="$BUILD/tools"
DATA="${VOICEOS_TEST_DATA:-$HOME/data}"

setup_env() {
  T="$(mktemp -d /tmp/voiceos-it.XXXXXX)"
  export HOME_ORIG="$HOME" HOME="$T/home" XDG_RUNTIME_DIR="$T/run" XDG_STATE_HOME="$T/state"
  mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$XDG_STATE_HOME"; chmod 700 "$XDG_RUNTIME_DIR"
  CFG="$T/config"; cp -r "$ROOT/config" "$CFG"
  sed -i "s|^model_root = .*|model_root = \"$ROOT/models\"|; s|^dev_mode = false|dev_mode = true|; s|^require_logind_session = true|require_logind_session = false|" "$CFG/voiceos.toml"
  sed -i "s|^root = .*|root = \"$T/workspace\"|" "$CFG/policy.toml"
  sed -i "s|^backend = \"alsa\"|backend = \"wav\"|" "$CFG/audio.toml"
  PIDS=()
  trap teardown EXIT
}
set_cfg() { # file key value
  sed -i "s|^$2 = .*|$2 = $3|" "$CFG/$1"
}
start_dispatcher() {
  "$BIN_X/voice-dispatch" --config "$CFG" >"$T/dispatch.log" 2>&1 &
  PIDS+=($!); DISPATCH_PID=$!
  for _ in $(seq 100); do [[ -S "$XDG_RUNTIME_DIR/voiceos/dispatch.sock" ]] && return 0; sleep 0.05; done
  echo "dispatcher did not start"; cat "$T/dispatch.log"; return 1
}
teardown() {
  for p in "${PIDS[@]:-}"; do [[ -n "$p" ]] && kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  [[ "${KEEP:-0}" == 1 ]] && echo "kept $T" || rm -rf "$T"
}
pass() { echo "PASS: $*"; }
fail() { echo "FAIL: $*"; exit 1; }
jq_py() { python3 -I -c "import json,sys; d=json.load(open(sys.argv[1])); print(eval(sys.argv[2]))" "$@"; }
