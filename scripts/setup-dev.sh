#!/usr/bin/env bash
# Installs build dependencies on Debian 13 / Ubuntu 24.04 and fetches pinned
# models. Asks before using sudo; changes nothing else on the host.
set -euo pipefail
PKGS=(build-essential cmake ninja-build pkg-config git curl python3 python3-numpy
      libasound2-dev libsystemd-dev libespeak-ng-dev espeak-ng nlohmann-json3-dev libtomlplusplus-dev
      libseccomp-dev libgtest-dev strace sox alsa-utils)
OPTIONAL=(live-build qemu-system-x86 ovmf trace-cmd rt-tests stress-ng linux-perf python3-matplotlib)
echo "Will install: ${PKGS[*]}"
echo "Optional (ISO/VM/benchmarks): ${OPTIONAL[*]}"
read -r -p "Proceed with 'sudo apt-get install' of the required packages? [y/N] " a
[[ "$a" == y* ]] && sudo apt-get install -y "${PKGS[@]}"
read -r -p "Also install the optional packages? [y/N] " a
[[ "$a" == y* ]] && sudo apt-get install -y "${OPTIONAL[@]}" || true
"$(dirname "$0")/fetch-models.sh"
