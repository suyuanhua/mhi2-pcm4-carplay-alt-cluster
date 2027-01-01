#!/usr/bin/env bash
# Rebuild libcarplay_hook.so from private/gpl-work/hook-tree using Docker QNX 6.5 toolchain.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

[ -d "$GPL_WORKDIR/hook-tree" ] || bash "$REPO_ROOT/local-mu1101/assemble-gpl.sh"
STAMP="${CARPLAY_BUILD_STAMP:-$(date +%Y-%m-%d)_mu1101}"
cd "$GPL_WORKDIR/hook-tree"
QNX_TOOLCHAIN_VARIANT=8.5 "$PYTHON3" hook/wireless/build_pairing.py
HOOK_AUDIO=0 CARPLAY_BUILD_STAMP="$STAMP" QNX_TOOLCHAIN_VARIANT=8.5 bash scripts/build_hook_wireless.sh
ls -lh build/wireless/libcarplay_hook.so
shasum -a 256 build/wireless/libcarplay_hook.so
