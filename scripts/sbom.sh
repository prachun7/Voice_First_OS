#!/usr/bin/env bash
# Prints a software bill of materials: Debian packages (from a root fs) plus
# VoiceOS-bundled runtime libraries and models from models/manifest.json.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TARGET="${1:-/}"
echo -e "kind\tname\tversion\tlicense_or_source\tsha256"
if [[ -f "$TARGET/var/lib/dpkg/status" ]]; then
  dpkg-query --admindir="$TARGET/var/lib/dpkg" -W -f='deb\t${Package}\t${Version}\t${Homepage}\t-\n'
fi
python3 -I - "$ROOT/models/manifest.json" <<'PY'
import json, sys
m = json.load(open(sys.argv[1]))
for r in m["runtime"]:
    print(f"runtime\t{r['name']}\t{r['version']}\t{r['license']}\t{r['sha256']}")
for e in m["models"]:
    print(f"model\t{e['name']}\t{e['version']}\t{e['license']}\t{e['sha256']}")
for t in m.get("tts", []):
    print(f"tts\t{t['name']}\t{t['version']}\t{t['license']}\t-")
PY
