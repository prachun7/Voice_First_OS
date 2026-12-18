#!/usr/bin/env bash
# Fetch pinned runtime libraries and models listed in models/manifest.json.
# Every archive is verified against its SHA-256 before it is unpacked, and every
# per-file checksum is verified after unpacking. Nothing is fetched at boot time.
#
# Usage: scripts/fetch-models.sh [--cache DIR] [--offline]
#   --cache DIR   look for already-downloaded artifacts in DIR first
#   --offline     never touch the network; fail if an artifact is missing
#   --all         also fetch optional models (20M ASR, Piper TTS voices)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MANIFEST="$ROOT/models/manifest.json"
CACHE="${VOICEOS_CACHE:-$ROOT/.cache/downloads}"
OFFLINE=0
ALL=0
SHERPA_TAG="v2.0.3"
SHERPA_HEADER_URL="https://raw.githubusercontent.com/k2-fsa/sherpa-onnx/${SHERPA_TAG}/sherpa-onnx/c-api/c-api.h"
SHERPA_HEADER_SHA256="$(cat "$ROOT/third_party/c-api.h.sha256" 2>/dev/null || true)"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --cache) CACHE="$2"; shift 2 ;;
    --offline) OFFLINE=1; shift ;;
    --all) ALL=1; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
mkdir -p "$CACHE"

command -v python3 >/dev/null || { echo "python3 required" >&2; exit 1; }

fetch() { # url sha256 -> path in cache
  local url="$1" sha="$2" name; name="$(basename "$url")"
  local out="$CACHE/$name"
  if [[ -f "$out" ]] && echo "$sha  $out" | sha256sum -c --status; then
    echo "[cache] $name" >&2; echo "$out"; return
  fi
  if [[ $OFFLINE -eq 1 ]]; then echo "missing (offline): $name" >&2; return 1; fi
  echo "[fetch] $url" >&2
  curl -fSL --retry 3 -o "$out.part" "$url"
  mv "$out.part" "$out"
  if ! echo "$sha  $out" | sha256sum -c --status; then
    echo "CHECKSUM MISMATCH for $name — refusing to use it" >&2
    rm -f "$out"; return 1
  fi
  echo "$out"
}

# Emit "url sha dest kind" lines from the manifest.
mapfile -t ITEMS < <(python3 -I - "$MANIFEST" "$ALL" <<'EOF'
import json, sys
m = json.load(open(sys.argv[1])); everything = sys.argv[2] == "1"
for r in m["runtime"]:
    print(r["source_url"], r["sha256"], r["dest"], "runtime")
for e in m["models"]:
    if e.get("required", True) or everything:
        print(e["source_url"], e["sha256"], e["dest"], "model")
EOF
)

for line in "${ITEMS[@]}"; do
  read -r url sha dest _kind <<<"$line"
  path="$(fetch "$url" "$sha")"
  target="$ROOT/$dest"
  case "$path" in
    *.tar.bz2)
      parent="$(dirname "$target")"; mkdir -p "$parent"
      tmp="$(mktemp -d "$parent/.extract.XXXXXX")"
      # Refuse archives containing absolute paths or '..' components.
      if tar tjf "$path" | grep -Eq '(^/|(^|/)\.\.(/|$))'; then
        echo "unsafe paths in $path" >&2; rm -rf "$tmp"; exit 1
      fi
      tar xjf "$path" -C "$tmp" --no-same-owner --no-same-permissions
      top="$(ls "$tmp")"
      rm -rf "$target"; mv "$tmp/$top" "$target"; rmdir "$tmp"
      ;;
    *)
      mkdir -p "$(dirname "$target")"; install -m 0644 "$path" "$target" ;;
  esac
  echo "[ok] $dest"
done

# sherpa-onnx C API header: the prebuilt lib archive ships no headers.
HDR_DIR="$ROOT/third_party/sherpa-onnx/include/sherpa-onnx/c-api"
mkdir -p "$HDR_DIR"
if [[ ! -f "$HDR_DIR/c-api.h" ]]; then
  if [[ -f "$CACHE/c-api.h" ]]; then cp "$CACHE/c-api.h" "$HDR_DIR/c-api.h"
  elif [[ $OFFLINE -eq 0 ]]; then curl -fSL -o "$HDR_DIR/c-api.h" "$SHERPA_HEADER_URL"
  else echo "missing c-api.h (offline)" >&2; exit 1; fi
fi
if [[ -n "$SHERPA_HEADER_SHA256" ]]; then
  echo "$SHERPA_HEADER_SHA256  $HDR_DIR/c-api.h" | sha256sum -c --status \
    || { echo "c-api.h checksum mismatch" >&2; exit 1; }
fi

# Per-file verification of unpacked models.
python3 -I - "$MANIFEST" "$ROOT" "$ALL" <<'EOF'
import hashlib, json, os, sys
m = json.load(open(sys.argv[1])); root = sys.argv[2]; everything = sys.argv[3] == "1"; bad = 0
for e in m["models"]:
    if not (e.get("required", True) or everything):
        continue
    for f, sha in (e.get("files") or {}).items():
        p = os.path.join(root, e["dest"], f)
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h != sha:
            print("MISMATCH", p); bad += 1
print("per-file verification:", "FAILED" if bad else "OK")
sys.exit(1 if bad else 0)
EOF
