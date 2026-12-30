#!/usr/bin/env bash
# Rebuild libsi_adapter.so from private/gpl-work/si-tree using Docker QNX 6.5 toolchain.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

[ -d "$GPL_WORKDIR/si-tree" ] || bash "$REPO_ROOT/local-mu1101/assemble-gpl.sh"
cd "$GPL_WORKDIR/si-tree"
bash wireless/si/build_si_adapter.sh --stage2
ls -lh build/si-wireless-stage2/libsi_adapter.so
shasum -a 256 build/si-wireless-stage2/libsi_adapter.so
